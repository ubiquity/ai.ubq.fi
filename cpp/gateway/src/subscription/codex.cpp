// Standardized Codex subscription adapter over the existing durable auth pool.
#include "uos/subscription/codex.hpp"

#include "uos/authority/native_codex_contracts.hpp"
#include "uos/provider/selection.hpp"
#include "uos/subscription/pool.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <utility>

namespace uos::subscription {
  namespace ca = ::uos::codex::auth;
  namespace cr = ::uos::codex::routing_state;

  namespace {
    using ::uos::types::CodexAuthPoolState;
    using ::uos::types::CodexAuthState;
    using cr::CodexAccountRoutingState;
    using cr::CodexActiveAccountSelection;
    using cr::CodexRoutingSlot;

    constexpr std::string_view MANUAL_ACTIVATION_DURABLE_REASON = "manual_activation";

    rt::KvGetOptions strongRead() { return rt::KvGetOptions{.consistency = rt::KvConsistencyLevel::strong}; }

    struct CodexIdentity {
      std::string account_hash;       // salted durable routing hash
      std::string credential_version; // salted credential lineage hash
    };

    rt::Task<std::string> hashText(std::string text) {
      rt::Promise<std::string> hashing(utils::sha256Hex(std::move(text)));
      co_return co_await hashing.wait();
    }

    rt::Task<std::string> routingAccountHash(std::string_view accountId) {
      co_return co_await hashText(std::string("uos_ai") + '\0' + "codex_routing_account" + '\0' + std::string(accountId));
    }

    rt::Task<std::string> credentialVersion(const CodexAuthState& auth) {
      co_return co_await hashText(auth.account_id + '\0' + auth.access_token + '\0' + auth.refresh_token);
    }

    rt::Task<CodexIdentity> identityFor(const CodexAuthState& auth) {
      rt::Promise<std::string> accountHash(routingAccountHash(auth.account_id));
      rt::Promise<std::string> version(credentialVersion(auth));
      auto both = rt::all(accountHash, version);
      const std::tuple<std::string, std::string> values = co_await both.wait();
      co_return CodexIdentity{.account_hash = std::get<0>(values), .credential_version = std::get<1>(values)};
    }

    bool sameDisabled(const CodexAuthState& auth, bool disabled) { return ca::codexAuthAccountDisabled(auth) == disabled; }

    std::optional<std::size_t> accountIndex(const CodexAuthPoolState& pool, const std::vector<std::string>& hashes, std::string_view accountIdOrHash) {
      if (accountIdOrHash.empty()) return std::nullopt;
      for (std::size_t index = 0; index < pool.accounts.size(); ++index) {
        if (pool.accounts[index].account_id == accountIdOrHash) return index;
        if (index < hashes.size() && hashes[index] == accountIdOrHash) return index;
      }
      return std::nullopt;
    }

    rt::Task<std::vector<std::string>> selectionHashes(const CodexAuthPoolState& pool) {
      std::vector<std::string> hashes;
      hashes.reserve(pool.accounts.size());
      for (const CodexAuthState& account : pool.accounts) {
        rt::Promise<std::string> hashing(provider::selection::codexSubscriptionHash(account.account_id));
        hashes.push_back(co_await hashing.wait());
      }
      co_return hashes;
    }

    rt::Task<CodexAuthPoolState> readPool(std::shared_ptr<rt::Kv> kv, const CodexSubscriptionEnv& env) {
      if (!kv) co_return env.fallback_pool.value_or(CodexAuthPoolState{.accounts = {}, .updated_at_ms = 0});
      auto reading = kv->get(ca::CODEX_AUTH_POOL_KV_KEY, strongRead());
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (entry.value.isNull() || entry.value.isUndefined()) co_return env.fallback_pool.value_or(CodexAuthPoolState{.accounts = {}, .updated_at_ms = 0});
      std::optional<CodexAuthPoolState> pool;
      try {
        pool = ca::parseCodexAuthPool(entry.value.toJson());
      } catch (const ca::CodexError&) {
        throw;
      } catch (...) {
        throw ca::CodexError("Codex auth pool is malformed; no account was changed.", "codex_auth_invalid", 503);
      }
      if (!pool) throw ca::CodexError("Codex auth pool is malformed; no account was changed.", "codex_auth_invalid", 503);
      co_return *pool;
    }

    CodexAuthPoolState parsePoolEntry(const rt::KvEntryMaybe<>& entry) {
      if (entry.value.isNull() || entry.value.isUndefined()) return CodexAuthPoolState{.accounts = {}, .updated_at_ms = 0};
      const std::optional<CodexAuthPoolState> pool = ca::parseCodexAuthPool(entry.value.toJson());
      if (!pool) throw ca::CodexError("Codex auth pool is malformed.", "codex_auth_invalid", 503);
      return *pool;
    }

    rt::Task<std::optional<CodexAccountRoutingState>> readRouting(std::shared_ptr<rt::Kv> kv) {
      if (!kv) co_return std::nullopt;
      auto reading = kv->get(cr::CODEX_ACCOUNT_ROUTING_KV_KEY, strongRead());
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (entry.value.isNull() || entry.value.isUndefined()) co_return std::nullopt;
      const std::optional<CodexAccountRoutingState> routing = cr::parseCodexAccountRoutingState(entry.value.toJson());
      if (!routing) throw ca::CodexError("Codex account routing state is malformed.", "codex_routing_invalid", 503);
      co_return routing;
    }

    rt::Task<std::optional<CodexActiveAccountSelection>> readActive(std::shared_ptr<rt::Kv> kv) {
      if (!kv) co_return std::nullopt;
      auto reading = kv->get(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY, strongRead());
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (entry.value.isNull() || entry.value.isUndefined()) co_return std::nullopt;
      const std::optional<CodexActiveAccountSelection> active = cr::parseCodexActiveAccountSelection(entry.value.toJson());
      if (!active) throw ca::CodexError("Codex active account state is malformed.", "codex_active_account_invalid", 503);
      co_return active;
    }

    const CodexRoutingSlot* routingSlotFor(const std::optional<CodexAccountRoutingState>& routing, std::string_view accountHash) {
      if (!routing) return nullptr;
      for (const CodexRoutingSlot& slot : routing->slots) {
        if (slot.account_id_hash == accountHash) return &slot;
      }
      return nullptr;
    }

    std::optional<double> exhaustedUntil(const CodexRoutingSlot* slot, double now_ms) {
      if (!slot) return std::nullopt;
      std::optional<double> earliest;
      const auto consider = [&earliest, now_ms](std::optional<double> until) {
        if (!until || *until <= now_ms) return;
        if (!earliest || *until < *earliest) earliest = until;
      };
      consider(slot->quota_blocked_until_ms);
      if (slot->quota_blocks_by_class) {
        for (const auto& [name, block] : *slot->quota_blocks_by_class) {
          (void)name;
          consider(block.blocked_until_ms);
        }
      }
      return earliest;
    }

    std::optional<std::size_t> nextEnabledIndex(const CodexAuthPoolState& pool, std::size_t start) {
      if (pool.accounts.empty()) return std::nullopt;
      for (std::size_t offset = 0; offset < pool.accounts.size(); ++offset) {
        const std::size_t index = (start + offset) % pool.accounts.size();
        if (!ca::codexAuthAccountDisabled(pool.accounts[index])) return index;
      }
      return std::nullopt;
    }

    rt::Task<bool> writeActive(std::shared_ptr<rt::Kv> kv, const CodexAuthPoolState& pool, std::size_t index, const std::string& poolVersionstamp,
                               double generation, std::optional<std::string> reason, double now_ms) {
      if (!kv || index >= pool.accounts.size() || poolVersionstamp.empty()) co_return false;
      rt::Promise<CodexIdentity> identifying(identityFor(pool.accounts[index]));
      const CodexIdentity identity = co_await identifying.wait();
      std::optional<CodexAccountRoutingState> routing = co_await readRouting(kv);
      const CodexRoutingSlot* slot = routingSlotFor(routing, identity.account_hash);
      auto readingActive = kv->get(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY, strongRead());
      const rt::KvEntryMaybe<> activeEntry = co_await std::move(readingActive);
      CodexActiveAccountSelection next;
      next.v = 1;
      next.account_id_hash = identity.account_hash;
      next.credential_version = identity.credential_version;
      next.pool_versionstamp = poolVersionstamp;
      next.slot = static_cast<double>(index);
      next.routing_generation = slot != nullptr ? slot->generation : 0;
      next.generation = generation;
      next.transition_reason = std::move(reason);
      next.updated_at_ms = now_ms;
      std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
      operation->check(activeEntry).set(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY, rt::KvValue(cr::toJson(next)));
      auto committing = operation->commit();
      const rt::KvCommitResult committed = co_await std::move(committing);
      co_return committed.ok;
    }

    rt::Task<bool> clearActive(std::shared_ptr<rt::Kv> kv) {
      if (!kv) co_return false;
      auto reading = kv->get(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY, strongRead());
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (entry.value.isNull() || entry.value.isUndefined()) co_return true;
      std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
      operation->check(entry).delete_(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY);
      auto committing = operation->commit();
      const rt::KvCommitResult committed = co_await std::move(committing);
      co_return committed.ok;
    }

    rt::Task<bool> reconcileActive(std::shared_ptr<rt::Kv> kv, const CodexAuthPoolState& pool, const std::string& poolVersionstamp,
                                   std::optional<std::string_view> removedHash, std::size_t preferredStart, double now_ms) {
      if (!kv) co_return false;
      const std::optional<CodexActiveAccountSelection> active = co_await readActive(kv);
      if (pool.accounts.empty()) {
        if (!active) co_return true;
        co_return co_await clearActive(kv);
      }
      if (!active) {
        const std::optional<std::size_t> first = nextEnabledIndex(pool, preferredStart);
        if (!first) co_return true;
        co_return co_await writeActive(kv, pool, *first, poolVersionstamp, 1, std::nullopt, now_ms);
      }
      if (removedHash && active->account_id_hash == *removedHash) {
        const std::optional<std::size_t> next = nextEnabledIndex(pool, preferredStart);
        if (!next) co_return co_await clearActive(kv);
        co_return co_await writeActive(kv, pool, *next, poolVersionstamp, active->generation + 1, std::string("account_removed_or_replaced"), now_ms);
      }
      co_return true;
    }

    struct PoolWrite {
      CodexAuthPoolState pool;
      std::string versionstamp;
      bool changed = false;
    };

    rt::Task<PoolWrite> mutatePool(std::shared_ptr<rt::Kv> kv, double now_ms,
                                   const std::function<std::optional<CodexAuthPoolState>(const CodexAuthPoolState&)>& transform) {
      if (!kv) throw ca::CodexError("Deno KV is unavailable; cannot mutate Codex auth.", "codex_auth_unavailable", 503);
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto reading = kv->get(ca::CODEX_AUTH_POOL_KV_KEY, strongRead());
        const rt::KvEntryMaybe<> entry = co_await std::move(reading);
        CodexAuthPoolState current = parsePoolEntry(entry);
        std::optional<CodexAuthPoolState> next = transform(current);
        if (!next) co_return PoolWrite{.pool = std::move(current), .versionstamp = entry.versionstamp.value_or(""), .changed = false};
        next->updated_at_ms = now_ms;
        std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
        operation->check(entry).set(ca::CODEX_AUTH_POOL_KV_KEY, rt::KvValue(json::value_from(*next)));
        auto committing = operation->commit();
        const rt::KvCommitResult committed = co_await std::move(committing);
        if (committed.ok) {
          ca::cacheCodexAuthPool(*next);
          co_return PoolWrite{.pool = std::move(*next), .versionstamp = committed.versionstamp, .changed = true};
        }
      }
      throw ca::CodexError("Codex auth pool changed concurrently; retry the account mutation.", "codex_auth_pool_conflict", 409);
    }

    rt::Task<bool> pruneSelection(std::shared_ptr<rt::Kv> kv, const CodexAuthPoolState& pool) {
      const std::vector<std::string> hashes = co_await selectionHashes(pool);
      const std::optional<provider::selection::ProviderSelection> selection = co_await provider::selection::loadProviderSelection(kv);
      if (!selection) co_return true;
      const std::vector<std::string> pruned = provider::selection::pruneStaleSubscriptionSelectionIds(selection->provider_ids, "codex", hashes);
      if (pruned == selection->provider_ids) co_return true;
      const std::optional<provider::selection::ProviderSelection> stored = co_await provider::selection::storeProviderSelection(kv, pruned);
      if (!stored) throw ca::CodexError("Codex subscription was removed, but its provider selection could not be pruned.", "codex_selection_prune_failed", 503);
      co_return true;
    }

    rt::Task<std::vector<AccountView>> listImpl(std::shared_ptr<rt::Kv> kv, const CodexSubscriptionEnv& env, double now_ms) {
      const CodexAuthPoolState pool = co_await readPool(kv, env);
      const std::optional<CodexAccountRoutingState> routing = co_await readRouting(kv);
      const std::optional<CodexActiveAccountSelection> active = co_await readActive(kv);

      CodexAdapter adapter;
      SubscriptionRoster<CodexAuthState> roster;
      roster.provider = SubscriptionProvider::codex;
      roster.updated_at_ms = now_ms;
      roster.generation = 0;
      if (active) roster.active_generation = static_cast<std::uint64_t>(std::max(0.0, active->generation));
      if (active && active->transition_reason) roster.active_transition_reason = *active->transition_reason;

      for (std::size_t index = 0; index < pool.accounts.size(); ++index) {
        const CodexAuthState& auth = pool.accounts[index];
        rt::Promise<CodexIdentity> identifying(identityFor(auth));
        const CodexIdentity identity = co_await identifying.wait();
        rt::Promise<std::string> selecting(provider::selection::codexSubscriptionHash(auth.account_id));
        const std::string selectionHash = co_await selecting.wait();

        const CodexRoutingSlot* slot = routingSlotFor(routing, identity.account_hash);
        const bool disabled = ca::codexAuthAccountDisabled(auth);
        const std::optional<double> expiry = ca::getJwtExpMs(auth.access_token);
        const bool expired = expiry.has_value() && *expiry <= now_ms;
        const bool invalid = slot != nullptr && slot->invalid_credential_version == identity.credential_version;
        const std::optional<double> exhausted = exhaustedUntil(slot, now_ms);
        AccountStatus status;
        if (invalid) status = AccountStatus{.state = SubscriptionState::invalid, .reason = "credential_invalid"};
        else if (expired) status = AccountStatus{.state = SubscriptionState::expired, .retry_at_ms = expiry, .reason = "expired"};
        else if (exhausted) status = AccountStatus{.state = SubscriptionState::exhausted, .retry_at_ms = exhausted, .reason = "quota_exhausted"};
        else status = AccountStatus{.state = SubscriptionState::standby};
        adapter.statuses.emplace(selectionHash, std::move(status));
        adapter.expiries.emplace(selectionHash, expiry);
        adapter.sources.emplace(selectionHash, "auth_pool");

        SubscriptionAccount<CodexAuthState> account;
        account.account_id = auth.account_id;
        account.account_hash = selectionHash;
        account.label = "Codex account " + rt::numberToString(static_cast<double>(index) + 1);
        account.credential_version = identity.credential_version;
        account.credential = auth;
        account.revision = 0;
        account.disabled = disabled;
        account.updated_at_ms = auth.updated_at_ms;
        roster.accounts.push_back(std::move(account));

        if (active && active->account_id_hash == identity.account_hash) roster.active_account_hash = selectionHash;
      }

      SubscriptionPool<CodexAdapter> viewPool(SubscriptionProvider::codex, std::move(adapter));
      viewPool.replaceRoster(std::move(roster), now_ms);
      co_return viewPool.views(now_ms);
    }

    rt::Task<bool> removeImpl(std::shared_ptr<rt::Kv> kv, std::string_view accountIdOrHash, double now_ms) {
      if (!kv) co_return false;
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto reading = kv->get(ca::CODEX_AUTH_POOL_KV_KEY, strongRead());
        const rt::KvEntryMaybe<> entry = co_await std::move(reading);
        CodexAuthPoolState pool = parsePoolEntry(entry);
        const std::vector<std::string> hashes = co_await selectionHashes(pool);
        const std::optional<std::size_t> index = accountIndex(pool, hashes, accountIdOrHash);
        if (!index) co_return false;
        rt::Promise<CodexIdentity> identifying(identityFor(pool.accounts[*index]));
        const CodexIdentity removedIdentity = co_await identifying.wait();
        const std::size_t removedIndex = *index;
        CodexAuthPoolState next = pool;
        next.accounts.erase(next.accounts.begin() + static_cast<std::ptrdiff_t>(removedIndex));
        next.updated_at_ms = now_ms;
        std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
        operation->check(entry).set(ca::CODEX_AUTH_POOL_KV_KEY, rt::KvValue(json::value_from(next)));
        auto committing = operation->commit();
        const rt::KvCommitResult committed = co_await std::move(committing);
        if (!committed.ok) continue;
        ca::cacheCodexAuthPool(next);
        rt::Promise<bool> reconciling(reconcileActive(kv, next, committed.versionstamp, removedIdentity.account_hash, removedIndex, now_ms));
        if (!(co_await reconciling.wait())) throw ca::CodexError("Codex account was removed, but the active account could not be updated.", "codex_active_update_failed", 503);
        rt::Promise<bool> pruning(pruneSelection(kv, next));
        (void)co_await pruning.wait();
        co_return true;
      }
      throw ca::CodexError("Codex auth pool changed concurrently; retry the removal.", "codex_auth_pool_conflict", 409);
    }

    rt::Task<bool> setDisabledImpl(std::shared_ptr<rt::Kv> kv, std::string_view accountIdOrHash, bool disabled, double now_ms) {
      if (!kv) co_return false;
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto reading = kv->get(ca::CODEX_AUTH_POOL_KV_KEY, strongRead());
        const rt::KvEntryMaybe<> entry = co_await std::move(reading);
        CodexAuthPoolState pool = parsePoolEntry(entry);
        const std::vector<std::string> hashes = co_await selectionHashes(pool);
        const std::optional<std::size_t> index = accountIndex(pool, hashes, accountIdOrHash);
        if (!index) co_return false;
        if (sameDisabled(pool.accounts[*index], disabled)) co_return false;
        rt::Promise<CodexIdentity> identifying(identityFor(pool.accounts[*index]));
        const CodexIdentity changedIdentity = co_await identifying.wait();
        const std::size_t changedIndex = *index;
        CodexAuthPoolState next = pool;
        next.accounts[changedIndex].disabled = disabled ? std::optional<bool>(true) : std::nullopt;
        next.updated_at_ms = now_ms;
        std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
        operation->check(entry).set(ca::CODEX_AUTH_POOL_KV_KEY, rt::KvValue(json::value_from(next)));
        auto committing = operation->commit();
        const rt::KvCommitResult committed = co_await std::move(committing);
        if (!committed.ok) continue;
        ca::cacheCodexAuthPool(next);
        if (disabled) {
          rt::Promise<bool> reconciling(reconcileActive(kv, next, committed.versionstamp, changedIdentity.account_hash, changedIndex, now_ms));
          if (!(co_await reconciling.wait()))
            throw ca::CodexError("Codex account was disabled, but the active account could not be updated.", "codex_active_update_failed", 503);
        } else {
          const std::optional<CodexActiveAccountSelection> active = co_await readActive(kv);
          if (!active) {
            const std::optional<std::size_t> first = nextEnabledIndex(next, 0);
            if (first) {
              rt::Promise<bool> activating(writeActive(kv, next, *first, committed.versionstamp, 1, std::nullopt, now_ms));
              (void)co_await activating.wait();
            }
          }
        }
        co_return true;
      }
      throw ca::CodexError("Codex auth pool changed concurrently; retry the disabled update.", "codex_auth_pool_conflict", 409);
    }

    rt::Task<bool> activateImpl(std::shared_ptr<rt::Kv> kv, std::string_view accountIdOrHash, double now_ms) {
      if (!kv) co_return false;
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto readingPool = kv->get(ca::CODEX_AUTH_POOL_KV_KEY, strongRead());
        const rt::KvEntryMaybe<> poolEntry = co_await std::move(readingPool);
        CodexAuthPoolState pool = parsePoolEntry(poolEntry);
        const std::vector<std::string> hashes = co_await selectionHashes(pool);
        const std::optional<std::size_t> index = accountIndex(pool, hashes, accountIdOrHash);
        if (!index || ca::codexAuthAccountDisabled(pool.accounts[*index])) co_return false;
        const std::optional<CodexActiveAccountSelection> current = co_await readActive(kv);
        rt::Promise<CodexIdentity> identifying(identityFor(pool.accounts[*index]));
        const CodexIdentity identity = co_await identifying.wait();
        const std::optional<CodexAccountRoutingState> routing = co_await readRouting(kv);
        const CodexRoutingSlot* slot = routingSlotFor(routing, identity.account_hash);
        CodexActiveAccountSelection next;
        next.v = 1;
        next.account_id_hash = identity.account_hash;
        next.credential_version = identity.credential_version;
        next.pool_versionstamp = poolEntry.versionstamp.value_or("");
        next.slot = static_cast<double>(*index);
        next.routing_generation = slot != nullptr ? slot->generation : 0;
        next.generation = current ? current->generation + 1 : 1;
        next.transition_reason = std::string(MANUAL_ACTIVATION_DURABLE_REASON);
        next.updated_at_ms = now_ms;
        auto readingActive = kv->get(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY, strongRead());
        const rt::KvEntryMaybe<> activeEntry = co_await std::move(readingActive);
        std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
        operation->check(poolEntry).check(activeEntry).set(cr::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY,
                                                       rt::KvValue(cr::toJson(next)));
        auto committing = operation->commit();
        const rt::KvCommitResult committed = co_await std::move(committing);
        if (committed.ok) co_return true;
      }
      throw ca::CodexError("Codex active account changed concurrently; retry the activation.", "codex_auth_pool_conflict", 409);
    }
  }

  AccountStatus CodexAdapter::accountStatus(const Account& account, std::string_view, double now_ms) const {
    if (const auto found = statuses.find(account.account_hash); found != statuses.end()) return found->second;
    if (account.disabled) return AccountStatus{.state = SubscriptionState::disabled, .reason = "disabled"};
    const std::optional<double> expiry = expiresAtMs(account, now_ms);
    if (expiry && *expiry <= now_ms) return AccountStatus{.state = SubscriptionState::expired, .retry_at_ms = expiry, .reason = "expired"};
    return AccountStatus{};
  }

  std::optional<double> CodexAdapter::expiresAtMs(const Account& account, double) const {
    if (const auto found = expiries.find(account.account_hash); found != expiries.end()) return found->second;
    return ca::getJwtExpMs(account.credential.access_token);
  }

  bool CodexAdapter::canRefresh(const Account& account) const { return !account.disabled && !account.credential.refresh_token.empty(); }

  std::optional<std::string> CodexAdapter::hint(const Account&) const { return std::string("Codex subscription"); }

  std::optional<std::string> CodexAdapter::source(const Account& account) const {
    if (const auto found = sources.find(account.account_hash); found != sources.end()) return found->second;
    return std::optional<std::string>("auth_pool");
  }

  rt::Task<std::vector<AccountView>> CodexSubscriptionService::list(CodexSubscriptionEnv env, double now_ms) const {
    co_return co_await listImpl(kv_, env, now_ms);
  }

  rt::Task<CodexAuthPoolState> CodexSubscriptionService::upsert(CodexAuthState auth, double now_ms) const {
    co_return co_await upsertCodexSubscription(kv_, std::move(auth), now_ms);
  }

  rt::Task<bool> CodexSubscriptionService::remove(std::string_view account_id_or_hash, double now_ms) const {
    co_return co_await removeImpl(kv_, account_id_or_hash, now_ms);
  }

  rt::Task<bool> CodexSubscriptionService::activate(std::string_view account_id_or_hash, double now_ms) const {
    co_return co_await activateImpl(kv_, account_id_or_hash, now_ms);
  }

  rt::Task<bool> CodexSubscriptionService::setDisabled(std::string_view account_id_or_hash, bool disabled, double now_ms) const {
    co_return co_await setDisabledImpl(kv_, account_id_or_hash, disabled, now_ms);
  }

  rt::Task<std::vector<AccountView>> listCodexSubscriptionViews(std::shared_ptr<rt::Kv> kv, CodexSubscriptionEnv env, double now_ms) {
    co_return co_await listImpl(std::move(kv), env, now_ms);
  }

  rt::Task<CodexAuthPoolState> upsertCodexSubscription(std::shared_ptr<rt::Kv> kv, CodexAuthState auth_state, double now_ms) {
    const std::function<std::optional<CodexAuthPoolState>(const CodexAuthPoolState&)> transform = [&auth_state](const CodexAuthPoolState& pool) {
      std::optional<CodexAuthPoolState> next = ca::upsertCodexAuthAccount(pool, auth_state);
      if (!next) throw ca::CodexError("Codex auth pool account limit reached.", "codex_auth_pool_full", 409);
      return next;
    };
    rt::Promise<PoolWrite> writing(mutatePool(kv, now_ms, transform));
    PoolWrite written = co_await writing.wait();
    const std::optional<CodexActiveAccountSelection> active = co_await readActive(kv);
    if (!active && !written.pool.accounts.empty()) {
      const std::optional<std::size_t> first = nextEnabledIndex(written.pool, 0);
      if (first) {
        rt::Promise<bool> activating(writeActive(kv, written.pool, *first, written.versionstamp, 1, std::nullopt, now_ms));
        (void)co_await activating.wait();
      }
    }
    co_return written.pool;
  }

  rt::Task<bool> removeCodexSubscription(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, double now_ms) {
    co_return co_await removeImpl(std::move(kv), account_id_or_hash, now_ms);
  }

  rt::Task<bool> activateCodexSubscription(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, double now_ms) {
    co_return co_await activateImpl(std::move(kv), account_id_or_hash, now_ms);
  }

  rt::Task<bool> setCodexSubscriptionDisabled(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, bool disabled, double now_ms) {
    co_return co_await setDisabledImpl(std::move(kv), account_id_or_hash, disabled, now_ms);
  }
}

namespace uos::codex::auth {
  rt::Task<bool> removeCodexAuthAccount(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash) {
    co_return co_await ::uos::subscription::removeCodexSubscription(std::move(kv), account_id_or_hash, rt::dateNow());
  }

  rt::Task<bool> activateCodexAuthAccount(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash) {
    co_return co_await ::uos::subscription::activateCodexSubscription(std::move(kv), account_id_or_hash, rt::dateNow());
  }

  rt::Task<bool> setCodexAccountDisabled(std::shared_ptr<rt::Kv> kv, std::string_view account_id_or_hash, bool disabled) {
    co_return co_await ::uos::subscription::setCodexSubscriptionDisabled(std::move(kv), account_id_or_hash, disabled, rt::dateNow());
  }
}

#include "uos/admin/subscriptions.hpp"

#include "uos/admin/claude_code.hpp"
#include "uos/admin/codex.hpp"
#include "uos/codex/auth_refresh.hpp"
#include "uos/codex/routing_state.hpp"
#include "uos/http.hpp"
#include "uos/kv.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/provider/selection.hpp"
#include "uos/request.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/error.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/string.hpp"
#include "uos/subscription/claude_code.hpp"
#include "uos/subscription/codex.hpp"
#include "uos/subscription/gemini.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uos::admin::subscriptions {
  namespace {
    namespace sub = subscription;
    namespace claude_accounts = provider::claude_code_accounts;
    namespace gem = subscription::gemini;
    namespace sel = provider::selection;

    constexpr std::size_t PROVIDER_ACCOUNT_LIMIT = 64;
    const rt::KvGetOptions STRONG_READ{.consistency = rt::KvConsistencyLevel::strong};

    rt::Headers noStore() { return rt::Headers{{"Cache-Control", "no-store"}}; }

    rt::Response failure(double status, std::string_view error) {
      return http::json(status, json::object{{"error", std::string(error)}}, noStore());
    }

    rt::Response replay(double status, rt::Headers headers, std::string body) {
      headers.set("cache-control", "no-store");
      rt::ResponseInit init;
      init.status = status;
      init.headers = std::move(headers);
      return rt::Response(std::move(body), std::move(init));
    }

    rt::Task<std::shared_ptr<rt::Kv>> databaseForRequest() {
      auto opening = kv::getKv();
      co_return co_await opening.wait();
    }

    std::optional<std::string> activeHash(const std::vector<sub::AccountView>& views) {
      for (const sub::AccountView& view : views) {
        if (view.active) return view.account_hash;
      }
      return std::nullopt;
    }

    const sub::AccountView* findView(const std::vector<sub::AccountView>& views, std::string_view account_id) {
      for (const sub::AccountView& view : views) {
        if (view.account_id == account_id || view.account_hash == account_id || view.selection_id == account_id) return &view;
      }
      return nullptr;
    }

    std::string providerLabel(sub::SubscriptionProvider provider) { return std::string(sub::providerId(provider)); }

    rt::Task<std::uint64_t> codexGeneration(std::shared_ptr<rt::Kv> database) {
      auto reading = database->get(::uos::codex::routing_state::CODEX_ACTIVE_ACCOUNT_SELECTION_KV_KEY, STRONG_READ);
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (entry.value.isNull() || entry.value.isUndefined()) co_return 0;
      const std::optional<::uos::codex::routing_state::CodexActiveAccountSelection> active =
        ::uos::codex::routing_state::parseCodexActiveAccountSelection(entry.value.toJson());
      if (!active || active->generation <= 0) co_return 0;
      co_return static_cast<std::uint64_t>(active->generation);
    }

    rt::Task<std::uint64_t> claudeGeneration(std::shared_ptr<rt::Kv> database) {
      auto reading = database->get(claude_accounts::CLAUDE_CODE_ACCOUNTS_KEY, STRONG_READ);
      const rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (entry.value.isNull() || entry.value.isUndefined()) co_return 0;
      const std::optional<claude_accounts::ClaudeCodeAccountStore> store = claude_accounts::parseClaudeCodeAccountStore(entry.value);
      co_return store ? store->active_generation : 0;
    }

    rt::Task<ProviderState> loadProviderState(std::shared_ptr<rt::Kv> database, sub::SubscriptionProvider provider, double now_ms) {
      ProviderState state;
      state.provider = provider;
      switch (provider) {
        case sub::SubscriptionProvider::codex: {
          state.accounts = co_await sub::listCodexSubscriptionViews(database, sub::CodexSubscriptionEnv{}, now_ms);
          state.generation = co_await codexGeneration(database);
          break;
        }
        case sub::SubscriptionProvider::claude_code: {
          state.accounts = co_await sub::claude_code::listClaudeSubscriptionViews(database, now_ms);
          state.generation = co_await claudeGeneration(database);
          break;
        }
        case sub::SubscriptionProvider::gemini: {
          state.accounts = co_await gem::listGeminiSubscriptionViews(database, gem::geminiSubscriptionEnvironment(), now_ms);
          const gem::GeminiSubscriptionRoster roster =
            co_await gem::loadGeminiSubscriptionRoster(database, gem::geminiSubscriptionEnvironment(), now_ms);
          state.generation = roster.active_generation;
          break;
        }
      }
      state.active_account_hash = activeHash(state.accounts);
      co_return state;
    }

    rt::Task<std::vector<ProviderState>> reloadStates(std::shared_ptr<rt::Kv> database, double now_ms) {
      std::vector<ProviderState> states;
      states.reserve(sub::SUBSCRIPTION_PROVIDER_IDS.size());
      for (const std::string_view id : sub::SUBSCRIPTION_PROVIDER_IDS) {
        const auto provider = sub::parseSubscriptionProvider(id);
        if (!provider) continue;
        states.push_back(co_await loadProviderState(database, *provider, now_ms));
      }
      co_return states;
    }

    rt::Task<std::vector<std::string>> pruneSelection(std::shared_ptr<rt::Kv> database,
                                                      const std::optional<sel::ProviderSelection>& selection,
                                                      const std::vector<ProviderState>& states) {
      if (!selection) co_return std::vector<std::string>{};
      const std::vector<std::string>& stored_ids = selection->provider_ids;
      std::vector<std::string> ids = stored_ids;
      for (const ProviderState& state : states) {
        std::vector<std::string> live;
        live.reserve(state.accounts.size());
        for (const sub::AccountView& account : state.accounts) live.push_back(account.account_hash);
        ids = sel::pruneStaleSubscriptionSelectionIds(ids, sub::providerId(state.provider), live);
      }
      if (ids == stored_ids) co_return std::vector<std::string>{};
      if (ids.empty()) {
        // Removal adapters prune their own provider ids before this handler resumes.
        // Restore the pre-delete list if that side effect already emptied the store;
        // an empty selection means "all providers", so pruning to empty must never
        // widen routing. The returned ids let the UI offer an explicit removal.
        const std::optional<sel::ProviderSelection> current = co_await sel::loadProviderSelection(database);
        if (!current || current->provider_ids.empty()) {
          const std::optional<sel::ProviderSelection> restored = co_await sel::storeProviderSelection(database, stored_ids);
          if (!restored) throw rt::JsError("Provider selection could not be preserved.");
        }
        co_return stored_ids;
      }
      const std::optional<sel::ProviderSelection> stored = co_await sel::storeProviderSelection(database, std::move(ids));
      if (!stored) throw rt::JsError("Provider selection could not be pruned.");
      co_return std::vector<std::string>{};
    }

    json::object providerJson(const ProviderState& state) {
      json::array accounts;
      accounts.reserve(state.accounts.size());
      for (const sub::AccountView& account : state.accounts) accounts.push_back(account.toJson());
      return json::object{
        {"accounts", std::move(accounts)},
        {"active_account_hash", state.active_account_hash ? json::value(*state.active_account_hash) : json::value(nullptr)},
        {"generation", rt::makeNumber(static_cast<double>(state.generation))},
      };
    }

    json::value successWithProvider(const sub::AccountView& account, const ProviderState& state) {
      return json::object{{"ok", true}, {"account", account.toJson()}, {"provider", providerJson(state)}};
    }

    json::value successAdd(const sub::AccountView& account, std::size_t account_count) {
      return json::object{{"ok", true}, {"account", account.toJson()}, {"account_count", rt::makeNumber(static_cast<double>(account_count))}};
    }

    struct ParsedResponse {
      int status = 0;
      rt::Headers headers;
      std::string text;
      json::value body = nullptr;
    };

    rt::Task<ParsedResponse> consumeResponse(rt::Response response) {
      ParsedResponse parsed;
      parsed.status = response.status();
      parsed.headers = response.headers();
      parsed.text = co_await response.text();
      if (!parsed.text.empty()) {
        try {
          parsed.body = rt::jsonParse(parsed.text);
        } catch (...) {
        }
      }
      co_return parsed;
    }

    std::optional<std::string> stringValue(const json::value* value) {
      if (!value || !value->is_string()) return std::nullopt;
      return std::string(value->as_string());
    }

    std::optional<std::string> responseErrorCode(const ParsedResponse& response) {
      if (!response.body.is_object()) return std::nullopt;
      const auto* error = rt::getObject(response.body, "error");
      if (error) return stringValue(rt::get(*error, "code"));
      return stringValue(rt::get(response.body, "code"));
    }

    std::optional<std::string> responseMessage(const ParsedResponse& response) {
      if (!response.body.is_object()) return std::nullopt;
      if (const auto* error = rt::getObject(response.body, "error")) {
        if (const auto message = stringValue(rt::get(*error, "message"))) return message;
      }
      return stringValue(rt::get(response.body, "message"));
    }

    std::optional<std::string> responseAccountId(const ParsedResponse& response) {
      if (!response.body.is_object()) return std::nullopt;
      return stringValue(rt::get(response.body, "account_id"));
    }

    rt::Task<rt::Response> addCodex(rt::Request req, std::shared_ptr<rt::Kv> database, double now_ms) {
      auto response = co_await admin::codex::handleAdminCodexAuth(std::move(req));
      const ParsedResponse parsed = co_await consumeResponse(std::move(response));
      if (parsed.status != 200) {
        if (parsed.status == 409 && responseErrorCode(parsed) == std::optional<std::string>("codex_auth_pool_full"))
          co_return failure(409, "subscription_pool_full");
        co_return replay(parsed.status, std::move(parsed.headers), std::move(parsed.text));
      }
      const std::optional<std::string> account_id = responseAccountId(parsed);
      if (!account_id) co_return failure(500, "account_view_unavailable");
      const ProviderState state = co_await loadProviderState(database, sub::SubscriptionProvider::codex, now_ms);
      const sub::AccountView* view = findView(state.accounts, *account_id);
      if (!view) co_return failure(500, "account_view_unavailable");
      co_return http::json(200, successAdd(*view, state.accounts.size()), noStore());
    }

    rt::Task<rt::Response> addClaude(rt::Request req, std::shared_ptr<rt::Kv> database, double now_ms) {
      const ProviderState before = co_await loadProviderState(database, sub::SubscriptionProvider::claude_code, now_ms);
      if (before.accounts.size() >= PROVIDER_ACCOUNT_LIMIT) co_return failure(409, "subscription_pool_full");
      const json::value body = co_await request::readJsonBody(req);
      if (!utils::isRecord(body)) co_return failure(400, "invalid_request_body");
      json::object forwarded = body.as_object();
      forwarded["create_new"] = true;
      forwarded["activate"] = false;
      forwarded.erase("account_id");
      rt::RequestInit init;
      init.method = "POST";
      init.headers = req.headers();
      init.body = rt::BodyInit(rt::jsonStringify(json::value(std::move(forwarded))));
      init.signal = req.signal();
      auto response = co_await admin::claude_code::handleAdminClaudeCodeAuthSet(rt::Request(req.url(), std::move(init)));
      const ParsedResponse parsed = co_await consumeResponse(std::move(response));
      if (parsed.status != 200) {
        const std::optional<std::string> message = responseMessage(parsed);
        if (parsed.status == 409 && message && rt::includes(*message, "storage limit reached")) co_return failure(409, "subscription_pool_full");
        co_return replay(parsed.status, std::move(parsed.headers), std::move(parsed.text));
      }
      const std::optional<std::string> account_id = responseAccountId(parsed);
      if (!account_id) co_return failure(500, "account_view_unavailable");
      const ProviderState state = co_await loadProviderState(database, sub::SubscriptionProvider::claude_code, now_ms);
      const sub::AccountView* view = findView(state.accounts, *account_id);
      if (!view) co_return failure(500, "account_view_unavailable");
      co_return http::json(200, successAdd(*view, state.accounts.size()), noStore());
    }

    rt::Task<rt::Response> addGemini(rt::Request req, std::shared_ptr<rt::Kv> database, double now_ms) {
      const json::value body = co_await request::readJsonBody(req);
      if (!utils::isRecord(body)) co_return failure(400, "invalid_request_body");
      json::object input = body.as_object();
      if (!rt::hasOwn(input, "account_id") && !rt::hasOwn(input, "email") && !rt::hasOwn(input, "label"))
        input["account_id"] = "gemini-" + rt::crypto::randomUUID();
      const std::optional<gem::GeminiSubscriptionInput> parsed = gem::parseGeminiSubscriptionInput(json::value(input));
      if (!parsed) co_return failure(400, "invalid_credential");
      const ProviderState before = co_await loadProviderState(database, sub::SubscriptionProvider::gemini, now_ms);
      const bool existing = std::any_of(before.accounts.begin(), before.accounts.end(),
                                        [&parsed](const sub::AccountView& account) { return account.account_id == parsed->account_id; });
      if (!existing && before.accounts.size() >= PROVIDER_ACCOUNT_LIMIT) co_return failure(409, "subscription_pool_full");
      const std::optional<sub::AccountView> view =
        co_await gem::upsertGeminiSubscription(database, gem::geminiSubscriptionEnvironment(), *parsed, now_ms);
      if (!view) co_return failure(400, "invalid_credential");
      (void)co_await provider::gemini::geminiSubscriptionReady();
      const ProviderState state = co_await loadProviderState(database, sub::SubscriptionProvider::gemini, now_ms);
      const sub::AccountView* updated = findView(state.accounts, view->account_id);
      if (!updated) co_return failure(500, "account_view_unavailable");
      co_return http::json(200, successAdd(*updated, state.accounts.size()), noStore());
    }
  }

  rt::Task<std::vector<ProviderState>> loadProviderStates(std::shared_ptr<rt::Kv> database, double now_ms) {
    co_return co_await reloadStates(std::move(database), now_ms);
  }

  rt::Task<std::vector<ProviderState>> loadProviderStates(std::shared_ptr<rt::Kv> database) {
    co_return co_await loadProviderStates(std::move(database), rt::dateNow());
  }

  json::array selectionRows(const ProviderState& state) {
    json::array rows;
    rows.reserve(state.accounts.size());
    for (std::size_t index = 0; index < state.accounts.size(); ++index) {
      const sub::AccountView& account = state.accounts[index];
      json::object row{{"id", account.selection_id}, {"label", account.label}, {"state", std::string(sub::toStateString(account.state))},
                       {"active", account.active}};
      if (state.provider == sub::SubscriptionProvider::codex) row["slot"] = rt::makeNumber(static_cast<double>(index) + 1);
      rows.push_back(std::move(row));
    }
    return rows;
  }

  rt::Task<rt::Response> handleAdminSubscriptions() {
    try {
      auto database = co_await databaseForRequest();
      if (!database) co_return failure(503, "subscription_store_unavailable");
      const double now = rt::dateNow();
      const std::vector<ProviderState> states = co_await loadProviderStates(database, now);
      json::object providers;
      for (const ProviderState& state : states) providers[providerLabel(state.provider)] = providerJson(state);
      co_return http::json(200, json::object{{"providers", std::move(providers)}, {"generated_at_ms", rt::makeNumber(now)}}, noStore());
    } catch (...) {
      co_return failure(503, "subscription_store_unavailable");
    }
  }

  rt::Task<rt::Response> handleAdminSubscriptionsAdd(rt::Request req, std::string provider_id) {
    const std::optional<sub::SubscriptionProvider> provider = sub::parseSubscriptionProvider(provider_id);
    if (!provider) co_return failure(404, "unknown_provider");
    try {
      auto database = co_await databaseForRequest();
      if (!database) co_return failure(503, "subscription_store_unavailable");
      const double now = rt::dateNow();
      switch (*provider) {
        case sub::SubscriptionProvider::codex: co_return co_await addCodex(std::move(req), database, now);
        case sub::SubscriptionProvider::claude_code: co_return co_await addClaude(std::move(req), database, now);
        case sub::SubscriptionProvider::gemini: co_return co_await addGemini(std::move(req), database, now);
      }
    } catch (const ::uos::codex::auth::CodexError& error) {
      co_return failure(error.status, error.code);
    } catch (...) {
      co_return failure(503, "subscription_store_unavailable");
    }
    co_return failure(404, "unknown_provider");
  }

  rt::Task<rt::Response> handleAdminSubscriptionsDelete(std::string provider_id, std::string account_id) {
    const std::optional<sub::SubscriptionProvider> provider = sub::parseSubscriptionProvider(provider_id);
    if (!provider) co_return failure(404, "unknown_provider");
    try {
      auto database = co_await databaseForRequest();
      if (!database) co_return failure(503, "subscription_store_unavailable");
      const double now = rt::dateNow();
      const ProviderState before = co_await loadProviderState(database, *provider, now);
      const sub::AccountView* target = findView(before.accounts, account_id);
      if (!target) co_return failure(404, "unknown_account");
      const std::optional<sel::ProviderSelection> selectionBefore = co_await sel::loadProviderSelection(database);
      bool removed = false;
      switch (*provider) {
        case sub::SubscriptionProvider::codex:
          removed = co_await sub::removeCodexSubscription(database, target->account_id, now);
          break;
        case sub::SubscriptionProvider::claude_code:
          removed = co_await sub::claude_code::removeClaudeSubscription(database, target->account_id);
          break;
        case sub::SubscriptionProvider::gemini:
          removed = co_await gem::removeGeminiSubscription(database, gem::geminiSubscriptionEnvironment(), target->account_id, now);
          break;
      }
      if (!removed) co_return failure(404, "unknown_account");
      if (*provider == sub::SubscriptionProvider::gemini) (void)co_await provider::gemini::geminiSubscriptionReady();
      const std::vector<ProviderState> states = co_await reloadStates(database, now);
      const std::vector<std::string> staleSelectionIds = co_await pruneSelection(database, selectionBefore, states);
      const auto updated = std::find_if(states.begin(), states.end(), [provider](const ProviderState& state) { return state.provider == *provider; });
      const std::size_t count = updated == states.end() ? 0 : updated->accounts.size();
      co_return http::json(200, json::object{{"ok", true},
                                            {"removed", std::string(account_id)},
                                            {"account_count", rt::makeNumber(static_cast<double>(count))},
                                            {"stale_selection_ids", json::value_from(staleSelectionIds)}},
                           noStore());
    } catch (const ::uos::codex::auth::CodexError& error) {
      co_return failure(error.status, error.code);
    } catch (...) {
      co_return failure(503, "subscription_store_unavailable");
    }
  }

  rt::Task<rt::Response> handleAdminSubscriptionsActivate(std::string provider_id, std::string account_id) {
    const std::optional<sub::SubscriptionProvider> provider = sub::parseSubscriptionProvider(provider_id);
    if (!provider) co_return failure(404, "unknown_provider");
    try {
      auto database = co_await databaseForRequest();
      if (!database) co_return failure(503, "subscription_store_unavailable");
      const double now = rt::dateNow();
      const ProviderState before = co_await loadProviderState(database, *provider, now);
      const sub::AccountView* target = findView(before.accounts, account_id);
      if (!target) co_return failure(404, "unknown_account");
      if (target->disabled) co_return failure(409, "account_disabled");
      bool activated = false;
      switch (*provider) {
        case sub::SubscriptionProvider::codex: activated = co_await sub::activateCodexSubscription(database, target->account_id, now); break;
        case sub::SubscriptionProvider::claude_code: activated = co_await sub::claude_code::activateClaudeSubscription(database, target->account_id); break;
        case sub::SubscriptionProvider::gemini:
          activated = co_await gem::activateGeminiSubscription(database, gem::geminiSubscriptionEnvironment(), target->account_id, now);
          break;
      }
      if (!activated) co_return failure(409, "account_activation_failed");
      if (*provider == sub::SubscriptionProvider::gemini) (void)co_await provider::gemini::geminiSubscriptionReady();
      const ProviderState state = co_await loadProviderState(database, *provider, now);
      const sub::AccountView* account = findView(state.accounts, target->account_id);
      if (!account) co_return failure(404, "unknown_account");
      co_return http::json(200, successWithProvider(*account, state), noStore());
    } catch (const ::uos::codex::auth::CodexError& error) {
      co_return failure(error.status, error.code);
    } catch (...) {
      co_return failure(503, "subscription_store_unavailable");
    }
  }

  rt::Task<rt::Response> handleAdminSubscriptionsEnabled(rt::Request req, std::string provider_id, std::string account_id) {
    const std::optional<sub::SubscriptionProvider> provider = sub::parseSubscriptionProvider(provider_id);
    if (!provider) co_return failure(404, "unknown_provider");
    try {
      auto database = co_await databaseForRequest();
      if (!database) co_return failure(503, "subscription_store_unavailable");
      const double now = rt::dateNow();
      const ProviderState before = co_await loadProviderState(database, *provider, now);
      const sub::AccountView* target = findView(before.accounts, account_id);
      if (!target) co_return failure(404, "unknown_account");
      const json::value body = co_await request::readJsonBody(req);
      if (!utils::isRecord(body)) co_return failure(400, "invalid_request_body");
      const auto* disabled = rt::get(body, "disabled");
      if (!disabled || !disabled->is_bool()) co_return failure(400, "invalid_request_body");
      const bool nextDisabled = disabled->as_bool();
      if (target->disabled != nextDisabled) {
        bool changed = false;
        switch (*provider) {
          case sub::SubscriptionProvider::codex:
            changed = co_await sub::setCodexSubscriptionDisabled(database, target->account_id, nextDisabled, now);
            break;
          case sub::SubscriptionProvider::claude_code:
            changed = co_await sub::claude_code::setClaudeSubscriptionDisabled(database, target->account_id, nextDisabled);
            break;
          case sub::SubscriptionProvider::gemini:
            changed = co_await gem::setGeminiSubscriptionDisabled(database, gem::geminiSubscriptionEnvironment(), target->account_id, nextDisabled, now);
            break;
        }
        if (!changed) co_return failure(409, "account_state_changed");
      }
      if (*provider == sub::SubscriptionProvider::gemini) (void)co_await provider::gemini::geminiSubscriptionReady();
      const ProviderState state = co_await loadProviderState(database, *provider, now);
      const sub::AccountView* account = findView(state.accounts, target->account_id);
      if (!account) co_return failure(404, "unknown_account");
      co_return http::json(200, successWithProvider(*account, state), noStore());
    } catch (const ::uos::codex::auth::CodexError& error) {
      co_return failure(error.status, error.code);
    } catch (...) {
      co_return failure(503, "subscription_store_unavailable");
    }
  }

  rt::Task<rt::Response> handleAdminSubscriptionsRefresh(rt::Request req, std::string provider_id, std::string account_id) {
    static_cast<void>(req);
    const std::optional<sub::SubscriptionProvider> provider = sub::parseSubscriptionProvider(provider_id);
    if (!provider) co_return failure(404, "unknown_provider");
    try {
      auto database = co_await databaseForRequest();
      if (!database) co_return failure(503, "subscription_store_unavailable");
      const double now = rt::dateNow();
      const ProviderState state = co_await loadProviderState(database, *provider, now);
      const sub::AccountView* target = findView(state.accounts, account_id);
      if (!target) co_return failure(404, "unknown_account");
      if (!target->can_refresh) co_return failure(409, "account_not_refreshable");
      bool refreshed = false;
      switch (*provider) {
        case sub::SubscriptionProvider::codex: {
          auto current = ::uos::codex::auth_refresh::getCurrentAccountEntry(target->account_id, true);
          const auto entry = co_await std::move(current);
          auto refreshing = ::uos::codex::auth_refresh::refreshAuthCoordinated(entry);
          const ::uos::types::CodexAuthState next = co_await std::move(refreshing);
          refreshed = !::uos::codex::auth_refresh::sameCodexCredentials(entry.auth, next);
          break;
        }
        case sub::SubscriptionProvider::claude_code:
          co_return failure(409, "account_not_refreshable");
        case sub::SubscriptionProvider::gemini: {
          const rt::AbortSignal deadline = rt::AbortSignal::timeout(15'000);
          refreshed = co_await provider::gemini::refreshGeminiSubscriptionAccount(target->account_hash, deadline);
          break;
        }
      }
      (void)co_await provider::gemini::geminiSubscriptionReady();
      co_return http::json(200, json::object{{"ok", true}, {"refreshed", refreshed}}, noStore());
    } catch (const ::uos::codex::auth::CodexError& error) {
      co_return failure(error.status, error.code);
    } catch (...) {
      co_return failure(503, "account_refresh_failed");
    }
  }
}

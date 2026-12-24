#include "uos/cache/prompt_cache_warning.hpp"

#include "uos/optional_telemetry_queue.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/console.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/weak.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <utility>
#include <vector>

namespace uos::cache::prompt_cache_warning {
  namespace {
    constexpr std::size_t SHARD_COUNT = 64;
    constexpr std::size_t SESSIONS_PER_SHARD = 64;
    constexpr std::size_t MAX_SESSIONS = SHARD_COUNT * SESSIONS_PER_SHARD;
    constexpr std::size_t MAX_VISIBLE_WARNINGS = 32;
    constexpr int MAX_CONFLICT_ATTEMPTS = 16;
    constexpr double SESSION_TTL_MS = 7 * 24 * 60 * 60 * 1000;
    constexpr double NOTIFICATION_TIMEOUT_MS = 3000;
    const rt::KvKey SECRET_KEY{"uos_ai", "prompt_cache_warning", "v1", "identity"};
    const rt::KvKey SESSIONS_PREFIX{"uos_ai", "prompt_cache_warning", "v1", "sessions"};

    struct RequestSession {
      std::string principal;
      std::optional<std::string> session;
    };

    struct Observation {
      double atMs;
      double input;
      double cached;
      std::optional<double> written;
      std::string cohort;
      std::string provider;
      std::string model;
    };

    struct Session {
      double misses = 0;
      double warningAtMs = 0;
      double lastMissAtMs = 0;
      std::string provider{};
      std::string model{};
      std::optional<double> written{};
      std::optional<double> missInput{};
      double missCached = 0;
      double observedAtMs = 0;
      double previousInput = 0;
      double previousPrefix = 0;
      std::string cohort{};
    };

    struct State {
      std::shared_ptr<rt::Kv> kv;
      rt::crypto::CryptoKey identityKey;
      rt::WeakMap<rt::Request, RequestSession> requests{};
      std::array<std::optional<rt::Promise<void>>, SHARD_COUNT> writes{};
      bool accepting = true;
      std::optional<optional_telemetry_queue::OptionalTelemetryQueue<bool>> notifications{};
    };
    std::shared_ptr<State> state;

    std::string scopedHash(const rt::crypto::CryptoKey& key, std::string_view scope, std::string_view value) {
      std::string material(scope);
      material.push_back('\0');
      material.append(value);
      return utils::encodeHex(rt::crypto::subtle::sign("HMAC", key, rt::crypto::bytesOf(material)));
    }

    rt::Task<rt::crypto::CryptoKey> loadIdentityKey(const std::shared_ptr<rt::Kv>& kv) {
      for (int attempt = 0; attempt < MAX_CONFLICT_ATTEMPTS; ++attempt) {
        const auto entry = co_await kv->get(SECRET_KEY);
        if (entry.versionstamp) {
          if (!entry.value.isBytes() || entry.value.asBytes().size() != 32) throw rt::JsError("Invalid cache warning key");
          co_return rt::crypto::subtle::importKey("raw", entry.value.asBytes(), {.name = "HMAC", .hash = "SHA-256"}, false, {"sign"});
        }
        const auto bytes = rt::crypto::randomBytes(32);
        auto atomic = kv->atomic();
        atomic->check(entry).set(SECRET_KEY, rt::KvValue(bytes));
        const auto saved = co_await atomic->commit();
        if (saved.ok) co_return rt::crypto::subtle::importKey("raw", bytes, {.name = "HMAC", .hash = "SHA-256"}, false, {"sign"});
      }
      throw rt::JsError("Cache warning key transaction did not settle");
    }

    std::size_t shardOf(std::string_view digest) {
      const auto hex = [](char c) { return static_cast<std::size_t>(c <= '9' ? c - '0' : c - 'a' + 10); };
      return (16 * hex(digest[0]) + hex(digest[1])) % SHARD_COUNT;
    }

    rt::KvKey sessionPrefix(std::size_t shard) {
      rt::KvKey prefix = SESSIONS_PREFIX;
      prefix.emplace_back(static_cast<double>(shard));
      return prefix;
    }

    bool tokenCount(double value) {
      return rt::Number::isSafeInteger(value) && value >= 0;
    }

    std::optional<double> readCount(const rt::KvValue& value) {
      return value.isNumber() && tokenCount(value.asNumber()) ? std::optional(value.asNumber()) : std::nullopt;
    }

    std::optional<Session> readSession(const rt::KvValue& row, double now) {
      if (!row.isObject()) return std::nullopt;
      const auto count = readCount(row["misses"]);
      const auto warning = readCount(row["warning_at_ms"]);
      const auto last = readCount(row["last_miss_at_ms"]);
      const auto& provider = row["provider"];
      const auto& model = row["model"];
      const auto& cohort = row["cohort"];
      const auto observed = readCount(row["observed_at_ms"]);
      const auto input = readCount(row["previous_input"]);
      const auto prefix = readCount(row["previous_prefix"]);
      if (!count || !warning || !last || *warning > *last || (*count == 0) != (*last == 0) ||
          (*count < 2) != (*warning == 0) || !provider.isString() || provider.asString().size() > 64 ||
          !model.isString() || model.asString().size() > 256) return std::nullopt;

      // Older rows contain an episode but have no comparison baseline.
      Session session{.observedAtMs = *last};
      if (observed && *observed >= *last && input && *input > 0 && prefix && *prefix <= *input &&
          cohort.isString() && cohort.asString().size() == 64) {
        session.observedAtMs = *observed;
        session.previousInput = *input;
        session.previousPrefix = *prefix;
        session.cohort = cohort.asString();
      }
      if (session.observedAtMs <= 0 || now - session.observedAtMs >= SESSION_TTL_MS) return std::nullopt;
      if (*count > 0 && now - *last < SESSION_TTL_MS) {
        session.misses = *count;
        session.warningAtMs = *warning;
        session.lastMissAtMs = *last;
        session.provider = provider.asString();
        session.model = model.asString();
        session.written = readCount(row["written"]);
        session.missInput = readCount(row["miss_input"]);
        session.missCached = readCount(row["miss_cached"]).value_or(0);
      }
      return session;
    }

    rt::KvValue storedSession(const Session& session) {
      return rt::KvValue::object({
        {"misses", session.misses},
        {"warning_at_ms", session.warningAtMs},
        {"last_miss_at_ms", session.lastMissAtMs},
        {"provider", session.provider},
        {"model", session.model},
        {"written", session.written ? rt::KvValue(*session.written) : rt::KvValue(nullptr)},
        {"miss_input", session.missInput ? rt::KvValue(*session.missInput) : rt::KvValue(nullptr)},
        {"miss_cached", session.missCached},
        {"observed_at_ms", session.observedAtMs},
        {"previous_input", session.previousInput},
        {"previous_prefix", session.previousPrefix},
        {"cohort", session.cohort},
      });
    }

    // Only new admissions need the shard revision. Updating a retained session writes one small row.
    rt::Task<bool> addSession(const std::shared_ptr<rt::Kv>& kv, std::size_t shard, const rt::KvEntryMaybe<>& entry,
                              const Session& session, double now) {
      const rt::KvKey revisionKey{"uos_ai", "prompt_cache_warning", "v1", "shard_revision", static_cast<double>(shard)};
      const auto revision = co_await kv->get(revisionKey);
      auto listing = kv->list({.prefix = sessionPrefix(shard)}, {.limit = static_cast<double>(SESSIONS_PER_SHARD + 1)});
      const auto rows = co_await rt::kvListToArray(*listing);
      if (rows.size() > SESSIONS_PER_SHARD) throw rt::JsError("Cache warning shard exceeds its bound");
      auto atomic = kv->atomic();
      atomic->check(revision, entry).set(revisionKey, rt::KvValue(true));
      if (rows.size() == SESSIONS_PER_SHARD) {
        const rt::KvEntry<>* oldest = nullptr;
        double oldestAt = 0;
        for (const auto& candidate : rows) {
          const auto parsed = readSession(candidate.value, now);
          const double at = parsed ? parsed->observedAtMs : 0;
          if (!oldest || at < oldestAt) { oldest = &candidate; oldestAt = at; }
        }
        atomic->check(*oldest).delete_(oldest->key);
      }
      atomic->set(entry.key, storedSession(session), {.expireIn = SESSION_TTL_MS});
      const auto saved = co_await atomic->commit();
      co_return saved.ok;
    }

    std::optional<std::string> validSession(std::optional<std::string_view> value) {
      static const rt::Regex pattern("^[A-Za-z0-9_-]{1,128}$");
      if (!value || !pattern.test(*value)) return std::nullopt;
      return std::string(*value);
    }

    std::optional<std::string> sessionIdentity(const rt::Request& request, const json::object& body) {
      const auto metadata = request.headers().get("x-codex-turn-metadata");
      if (metadata && metadata->size() <= 8192) {
        try {
          const auto parsed = rt::jsonParse(*metadata);
          if (auto session = validSession(rt::getString(parsed, "session_id"))) return session;
        } catch (const rt::JsError&) {}
      }
      // Codex versions have used both session-id and session_id. Thread and turn IDs can differ from the session.
      for (const auto name : {"session-id", "session_id", "x-session-id"}) {
        if (const auto value = request.headers().get(name)) {
          if (auto session = validSession(*value)) return session;
        }
      }
      // The stock Codex client uses its UUID conversation ID as the prompt cache key.
      // Other callers use arbitrary cache cohort keys, which carry no session guarantee.
      static const rt::Regex uuid("^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$", "i");
      const auto key = rt::getString(body, "prompt_cache_key");
      if (key && uuid.test(*key)) return rt::toLowerCase(*key);
      return std::nullopt;
    }

    rt::Task<bool> publish(std::string url, rt::Fetch fetch) {
      try {
        rt::RequestInit init;
        init.method = "POST";
        init.redirect = "manual";
        init.headers = rt::Headers{{"Title", "Gateway cache warning"}, {"Priority", "high"}, {"Content-Type", "text/plain"}};
        init.body = std::string("Repeated cache misses detected. Check gateway admin.");
        init.signal = rt::AbortSignal::timeout(NOTIFICATION_TIMEOUT_MS);
        auto sending = fetch(std::move(url), std::move(init));
        const auto response = co_await std::move(sending);
        if (const auto body = response.body()) rt::spawn(body->cancel(), rt::ignoreRejection);
        if (response.ok()) co_return true;
      } catch (...) {}
      rt::console::warn("[ai.ubq.fi] Cache warning notification failed.");
      co_return false;
    }

    rt::Task<void> enable(std::optional<std::string> topic, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv) {
      if (state || !kv) co_return;
      try {
        auto key = co_await loadIdentityKey(kv);
        state = std::make_shared<State>(State{.kv = std::move(kv), .identityKey = std::move(key)});
      } catch (...) {
        rt::console::warn("[ai.ubq.fi] Cache warning storage unavailable.");
        co_return;
      }
      if (!topic || topic->empty() || !fetch) co_return;
      static const rt::Regex topicPattern("^[A-Za-z0-9_-]{1,64}$");
      if (!topicPattern.test(*topic)) {
        rt::console::warn("[ai.ubq.fi] Invalid cache warning notification topic.");
        co_return;
      }
      optional_telemetry_queue::OptionalTelemetryQueueOptions<bool> options;
      options.bounds.maxEntries = 32;
      options.write = [url = "https://ntfy.sh/" + *topic, fetch = std::move(fetch)](bool) {
        return rt::Promise<bool>(publish(url, fetch));
      };
      state->notifications = optional_telemetry_queue::createOptionalTelemetryQueue(std::move(options));
    }

    rt::Task<void> persistCompleted(std::shared_ptr<State> owner, std::size_t shard, std::string digest, Observation observation) {
      try {
        auto key = sessionPrefix(shard);
        key.emplace_back(std::move(digest));
        for (int attempt = 0; attempt < MAX_CONFLICT_ATTEMPTS; ++attempt) {
          const double now = rt::dateNow();
          const auto entry = co_await owner->kv->get(key);
          Session next = readSession(entry.value, now).value_or(Session{});
          const bool comparable = next.cohort == observation.cohort && observation.input >= next.previousInput;
          // A delivered zero-cache response is a confirmed miss on the session, including the first cold request and after a context shrink.
          // Near-total nonzero misses still need the same cohort and a non-shrinking context baseline.
          const bool miss = observation.cached == 0 || (comparable && observation.cached < next.previousPrefix / 2);
          const bool raise = miss && next.misses == 1;
          if (miss) {
            next.misses = std::min(next.misses + 1, rt::Number::MAX_SAFE_INTEGER);
            next.lastMissAtMs = std::max(next.lastMissAtMs, observation.atMs);
            if (raise) next.warningAtMs = next.lastMissAtMs;
            next.provider = observation.provider;
            next.model = observation.model;
            next.written = observation.written;
            next.missInput = observation.input;
            next.missCached = observation.cached;
          } else if (next.misses >= 2 && observation.cached > 0 && (comparable || next.cohort.empty())) {
            // A hit clears a raised warning. A single miss remains counted until expiry.
            next = Session{.observedAtMs = next.observedAtMs};
          }
          next.observedAtMs = std::max({next.observedAtMs, next.lastMissAtMs, observation.atMs});
          next.previousInput = observation.input;
          next.previousPrefix = std::min(observation.input, observation.cached + observation.written.value_or(0));
          next.cohort = observation.cohort;
          if (!entry.versionstamp) {
            if (co_await addSession(owner->kv, shard, entry, next, now)) co_return;
            continue;
          }
          auto atomic = owner->kv->atomic();
          atomic->check(entry).set(key, storedSession(next), {.expireIn = SESSION_TTL_MS});
          if (!(co_await atomic->commit()).ok) continue;
          // The winning persisted transition owns the sole notification attempt, even when two workers serve the session.
          if (raise && owner->notifications && owner->notifications->enqueue(true) != "enqueued")
            rt::console::warn("[ai.ubq.fi] Cache warning notification was dropped.");
          co_return;
        }
      } catch (...) {}
      rt::console::warn("[ai.ubq.fi] Cache warning observation could not be persisted.");
    }

    rt::Task<void> drainWarnings(std::shared_ptr<State> owner) {
      std::vector<rt::Promise<void>> pending;
      for (const auto& write : owner->writes) if (write) pending.push_back(*write);
      co_await rt::allSettled(std::move(pending)).wait();
      if (owner->notifications) co_await owner->notifications->close().wait();
    }

    bool validUsage(const Usage& usage) {
      if ((usage.telemetryStatus != "reported" && usage.telemetryStatus != "partial") ||
          !usage.inputTokens || !usage.cachedInputTokens) return false;
      const auto input = *usage.inputTokens;
      const auto cached = *usage.cachedInputTokens;
      return rt::Number::isSafeInteger(input) && rt::Number::isSafeInteger(cached) && input > 0 && cached >= 0 && cached <= input;
    }
  }

  rt::Task<void> enableForMacService(std::optional<std::string> topic, std::shared_ptr<rt::Kv> kv) {
    return enable(std::move(topic), rt::defaultFetch(), std::move(kv));
  }

  rt::Promise<void> closeNotifications() {
    if (!state) return rt::Promise<void>::resolve();
    state->accepting = false;
    return rt::Promise<void>(drainWarnings(state));
  }

  void bindPrincipal(const rt::Request& request, std::string_view principal, const std::optional<std::string>& bearer) noexcept {
    if (!state || !state->accepting || principal.empty()) return;
    try {
      auto scope = scopedHash(state->identityKey, "principal", principal);
      if (principal.starts_with("auth-method:")) {
        // The idempotency policy groups some allowlists by auth method. Isolate each bearer here.
        if (!bearer || bearer->empty()) return;
        scope = scopedHash(state->identityKey, scope, *bearer);
      }
      state->requests.set(request, RequestSession{std::move(scope), std::nullopt});
    } catch (...) {}
  }

  void bindSession(const rt::Request& request, const json::object& body) noexcept {
    if (!state) return;
    auto* bound = state->requests.find(request);
    if (!bound || bound->session) return;
    try {
      if (const auto session = sessionIdentity(request, body)) bound->session = scopedHash(state->identityKey, bound->principal, *session);
    } catch (...) {}
  }

  rt::Promise<void> recordCompleted(const rt::Request& request, const Usage& usage) {
    const auto owner = state;
    if (!owner || !owner->accepting) return rt::Promise<void>::resolve();
    auto bound = owner->requests.get(request);
    // A request identity can contribute at most one terminal, including after recovery.
    if (!bound || !owner->requests.delete_(request) || !bound->session || !validUsage(usage)) return rt::Promise<void>::resolve();
    const auto shard = shardOf(*bound->session);
    const auto observedAt = rt::Math::trunc(rt::dateNow());
    if (!rt::Number::isSafeInteger(observedAt) || observedAt <= 0) return rt::Promise<void>::resolve();
    // Persist only a keyed digest of the serving cohort in the comparison baseline.
    std::string cohortScope(usage.provider);
    cohortScope.push_back('\0');
    cohortScope.append(usage.model);
    Observation observation{
      .atMs = observedAt,
      .input = *usage.inputTokens,
      .cached = *usage.cachedInputTokens,
      .written = usage.cacheWriteInputTokens && tokenCount(*usage.cacheWriteInputTokens) ? usage.cacheWriteInputTokens : std::nullopt,
      .cohort = scopedHash(owner->identityKey, cohortScope, usage.accountCohortId),
      .provider = std::string(usage.provider.size() <= 64 ? usage.provider : "unknown"),
      .model = std::string(usage.model.size() <= 256 ? usage.model : "unknown"),
    };
    // Serialize local writers in this shard. CAS arbitrates overlapping Mac service generations.
    auto& tail = owner->writes[shard];
    const auto previous = tail.value_or(rt::Promise<void>::resolve());
    auto next = previous.then([owner, shard, digest = std::move(*bound->session), observation = std::move(observation)] {
      return rt::Promise<void>(persistCompleted(owner, shard, digest, observation));
    }).catch_(rt::ignoreRejection);
    tail = next;
    (void)next.finally_([weak = std::weak_ptr<State>(owner), shard, next] {
      if (auto live = weak.lock(); live && live->writes[shard] == next) live->writes[shard].reset();
    });
    return next;
  }

  rt::Task<std::optional<json::object>> snapshot() {
    const auto owner = state;
    if (!owner) co_return std::nullopt;
    try {
      static const rt::Regex digestPattern("^[a-f0-9]{64}$");
      const double now = rt::dateNow();
      auto listing = owner->kv->list({.prefix = SESSIONS_PREFIX}, {.limit = static_cast<double>(MAX_SESSIONS)});
      std::vector<std::pair<std::string, Session>> active;
      while (const auto entry = co_await listing->next()) {
        if (entry->key.size() != SESSIONS_PREFIX.size() + 2 || !entry->key.back().isString()) continue;
        const auto& digest = entry->key.back().string();
        const auto& shard = entry->key[SESSIONS_PREFIX.size()];
        if (!digestPattern.test(digest) || !shard.isNumber() || shard.number() != static_cast<double>(shardOf(digest))) continue;
        auto session = readSession(entry->value, now);
        if (session && session->misses >= 2) active.emplace_back(digest.substr(0, 32), std::move(*session));
      }
      const auto visible = std::min(active.size(), MAX_VISIBLE_WARNINGS);
      std::partial_sort(active.begin(), active.begin() + static_cast<std::ptrdiff_t>(visible), active.end(),
        [](const auto& left, const auto& right) { return left.second.lastMissAtMs > right.second.lastMissAtMs; });
      json::array warnings;
      for (std::size_t i = 0; i < visible; ++i) {
        const auto& [reference, session] = active[i];
        warnings.emplace_back(json::object{
          {"session_ref", reference},
          {"provider", session.provider},
          {"model", session.model},
          {"miss_requests", rt::makeNumber(session.misses)},
          {"input_tokens", session.missInput ? rt::makeNumber(*session.missInput) : json::value(nullptr)},
          {"cached_input_tokens", rt::makeNumber(session.missCached)},
          {"cache_write_input_tokens", session.written ? rt::makeNumber(*session.written) : json::value(nullptr)},
          {"warning_at_ms", rt::makeNumber(session.warningAtMs)},
          {"last_miss_at_ms", rt::makeNumber(session.lastMissAtMs)},
        });
      }
      co_return json::object{{"active_count", active.size()}, {"warnings", std::move(warnings)}};
    } catch (...) {
      co_return std::nullopt;
    }
  }

  rt::Task<void> enableForTest(std::optional<std::string> topic, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv) {
    return enable(std::move(topic), std::move(fetch), std::move(kv));
  }
  rt::Promise<void> flushNotificationsForTest() {
    return state && state->notifications ? state->notifications->flush() : rt::Promise<void>::resolve();
  }
  void resetForTest() { state.reset(); }
}

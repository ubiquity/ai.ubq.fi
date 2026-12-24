#include "uos/cache/prompt_cache_warning.hpp"

#include "uos/optional_telemetry_queue.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/console.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/text_codec.hpp"
#include "uos/rt/weak.hpp"
#include "uos/utils.hpp"

#include <list>
#include <memory>
#include <unordered_map>
#include <utility>

namespace uos::cache::prompt_cache_warning {
  namespace {
    constexpr std::size_t MAX_SESSIONS = 4096;
    constexpr std::size_t MAX_VISIBLE_WARNINGS = 32;
    constexpr double NOTIFICATION_TIMEOUT_MS = 3000;

    struct RequestSession {
      std::string principal;
      std::optional<std::string> session;
    };

    struct Session {
      std::string key;
      std::size_t misses = 0;
      double warningAtMs = 0;
      double lastMissAtMs = 0;
      std::string provider;
      std::string model;
      std::optional<double> written;
    };

    struct State {
      std::string salt = rt::crypto::randomUUID();
      rt::WeakMap<rt::Request, RequestSession> requests;
      // A bounded least-recently-used list, ordered by the most recent miss.
      std::list<Session> sessions;
      std::unordered_map<std::string, std::list<Session>::iterator> byKey;
      std::optional<optional_telemetry_queue::OptionalTelemetryQueue<bool>> notifications;
    };
    std::unique_ptr<State> state;

    std::string scopedHash(std::string_view scope, std::string_view value) {
      std::string material(scope);
      material.push_back('\0');
      material.append(value);
      return utils::encodeHex(rt::crypto::subtle::digest("SHA-256", rt::encodeUtf8(material)));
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

    void enable(const std::optional<std::string>& topic, rt::Fetch fetch) {
      if (state) return;
      state = std::make_unique<State>();
      if (!topic || topic->empty() || !fetch) return;
      static const rt::Regex topicPattern("^[A-Za-z0-9_-]{1,64}$");
      if (!topicPattern.test(*topic)) {
        rt::console::warn("[ai.ubq.fi] Invalid cache warning notification topic.");
        return;
      }
      optional_telemetry_queue::OptionalTelemetryQueueOptions<bool> options;
      options.bounds.maxEntries = 32;
      options.write = [url = "https://ntfy.sh/" + *topic, fetch = std::move(fetch)](bool) {
        return rt::Promise<bool>(publish(url, fetch));
      };
      state->notifications = optional_telemetry_queue::createOptionalTelemetryQueue(std::move(options));
    }

    bool validUsage(const Usage& usage) {
      if ((usage.telemetryStatus != "reported" && usage.telemetryStatus != "partial") ||
          !usage.inputTokens || !usage.cachedInputTokens) return false;
      const auto input = *usage.inputTokens;
      const auto cached = *usage.cachedInputTokens;
      return rt::Number::isSafeInteger(input) && rt::Number::isSafeInteger(cached) && input > 0 && cached >= 0 && cached <= input;
    }
  }

  void enableForMacService(const std::optional<std::string>& topic) {
    enable(topic, rt::defaultFetch());
  }

  rt::Promise<void> closeNotifications() {
    return state && state->notifications ? state->notifications->close() : rt::Promise<void>::resolve();
  }

  void bindPrincipal(const rt::Request& request, std::string_view principal, const std::optional<std::string>& bearer) noexcept {
    if (!state || principal.empty()) return;
    try {
      auto scope = scopedHash(state->salt, principal);
      if (principal.starts_with("auth-method:")) {
        // The idempotency policy groups some allowlists by auth method. Isolate each bearer here.
        if (!bearer || bearer->empty()) return;
        scope = scopedHash(scope, *bearer);
      }
      state->requests.set(request, RequestSession{std::move(scope), std::nullopt});
    } catch (...) {}
  }

  void bindSession(const rt::Request& request, const json::object& body) noexcept {
    if (!state) return;
    auto* bound = state->requests.find(request);
    if (!bound || bound->session) return;
    try {
      if (const auto session = sessionIdentity(request, body)) bound->session = scopedHash(bound->principal, *session);
    } catch (...) {}
  }

  void recordCompleted(const rt::Request& request, const Usage& usage) noexcept {
    if (!state) return;
    try {
      auto bound = state->requests.get(request);
      // A request identity can contribute at most one terminal, including after a recovery.
      if (!bound || !state->requests.delete_(request) || !bound->session || !validUsage(usage)) return;
      const auto& key = *bound->session;
      auto found = state->byKey.find(key);
      if (*usage.cachedInputTokens > 0) {
        // Only a read after the warning clears the episode. Earlier hits do not erase the first miss.
        if (found != state->byKey.end() && found->second->misses >= 2) {
          state->sessions.erase(found->second);
          state->byKey.erase(found);
        }
        return;
      }
      if (found == state->byKey.end()) {
        if (state->sessions.size() == MAX_SESSIONS) {
          state->byKey.erase(state->sessions.back().key);
          state->sessions.pop_back();
        }
        const auto first = state->sessions.insert(state->sessions.begin(), Session{.key = key, .provider = {}, .model = {}, .written = {}});
        try { found = state->byKey.emplace(key, first).first; }
        catch (...) { state->sessions.erase(first); throw; }
      } else {
        state->sessions.splice(state->sessions.begin(), state->sessions, found->second);
      }
      auto& session = *found->second;
      session.provider = usage.provider.size() <= 64 ? usage.provider : "unknown";
      session.model = usage.model.size() <= 256 ? usage.model : "unknown";
      session.written = usage.cacheWriteInputTokens;
      session.lastMissAtMs = rt::dateNow();
      if (++session.misses != 2) return;
      session.warningAtMs = session.lastMissAtMs;
      if (state->notifications && state->notifications->enqueue(true) != "enqueued")
        rt::console::warn("[ai.ubq.fi] Cache warning notification was dropped.");
    } catch (...) {}
  }

  std::optional<json::object> snapshot() {
    if (!state) return std::nullopt;
    json::array warnings;
    std::size_t active = 0;
    for (const auto& session : state->sessions) {
      if (session.misses < 2) continue;
      ++active;
      if (warnings.size() == MAX_VISIBLE_WARNINGS) continue;
      warnings.emplace_back(json::object{
        {"session_ref", std::string_view(session.key).substr(0, 32)},
        {"provider", session.provider},
        {"model", session.model},
        {"zero_cache_requests", session.misses},
        {"cached_input_tokens", 0},
        {"cache_write_input_tokens", session.written ? rt::makeNumber(*session.written) : json::value(nullptr)},
        {"warning_at_ms", rt::makeNumber(session.warningAtMs)},
        {"last_miss_at_ms", rt::makeNumber(session.lastMissAtMs)},
      });
    }
    return json::object{{"active_count", active}, {"warnings", std::move(warnings)}};
  }

  void enableForTest(const std::optional<std::string>& topic, rt::Fetch fetch) { enable(topic, std::move(fetch)); }
  rt::Promise<void> flushNotificationsForTest() {
    return state && state->notifications ? state->notifications->flush() : rt::Promise<void>::resolve();
  }
  void resetForTest() { state.reset(); }
}

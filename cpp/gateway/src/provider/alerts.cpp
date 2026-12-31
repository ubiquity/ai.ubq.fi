#include "uos/provider/alerts.hpp"

#include "uos/optional_telemetry_queue.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/console.hpp"
#include "uos/rt/error.hpp"
#include "uos/rt/headers.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"
#include "uos/rt/string.hpp"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uos::provider::alerts {
  namespace {
    constexpr std::size_t PROVIDER_COUNT = 2;
    constexpr std::array<std::string_view, PROVIDER_COUNT> PROVIDERS = {"chatgpt_codex", "claude_code"};
    // A sustained outage needs at least five consecutive failed requests spanning at least two
    // minutes with no success. Five failures inside two minutes do not alert yet; the next
    // failure after the span elapses does.
    constexpr double MIN_SUSTAINED_FAILURES = 5;
    constexpr double MIN_OUTAGE_SPAN_MS = 2 * 60'000;
    constexpr double REMINDER_INTERVAL_MS = 24 * 60 * 60'000;
    // An offline host stop suppressing transient failures once the last offline transport
    // observation is this old, so a genuine provider outage after reconnection still alerts.
    constexpr double OFFLINE_HOLD_MS = 5 * 60'000;
    // A push that could not be delivered is retried by the next failure after this gap.
    constexpr double SEND_RETRY_MS = 60'000;
    // An unconfirmed login failure is confirmed by another one at least CONFIRM_SPAN_MS later, which
    // is longer than one native refresh call. A push can only be delivered from an online Mac, and
    // an undelivered one changes nothing, so an offline Mac cannot raise the alert.
    constexpr double CONFIRM_SPAN_MS = 60'000;
    constexpr double SUSPECT_TTL_MS = 30 * 60'000;
    constexpr int MAX_CONFLICT_ATTEMPTS = 8;
    constexpr double NOTIFICATION_TIMEOUT_MS = 3000;
    const rt::KvKey STATE_PREFIX{"uos_ai", "provider_alerts", "v1"};

    struct Row {
      bool outage = false;
      bool auth = false;
      double alertedAtMs = 0;
      double lastSentAtMs = 0;
      double failures = 0;
      double firstFailureAtMs = 0;
      // The account behind a sign-in alert, kept after a sibling account serves so it is not re-announced.
      std::string account{};
      // The first unconfirmed login failure of the current run.
      double suspectedAtMs = 0;
      // The last delivered sign-in push for `account`; other alerts never move it.
      double signInAtMs = 0;
      friend bool operator==(const Row&, const Row&) = default;
    };

    struct Push {
      std::string title;
      std::string body;
      std::size_t index = 0;
      // Zero for a recovery push, which is not retried.
      double sentAtMs = 0;
      bool signIn = false;
    };

    struct State {
      std::shared_ptr<rt::Kv> kv;
      std::array<std::optional<rt::Promise<void>>, PROVIDER_COUNT> tails{};
      std::optional<optional_telemetry_queue::OptionalTelemetryQueue<Push>> notifications{};
      bool accepting = true;
      bool offline = false;
      double offlineAtMs = 0;
    };
    std::shared_ptr<State> state;

    rt::KvKey stateKey(std::size_t index) {
      rt::KvKey key = STATE_PREFIX;
      key.emplace_back(std::string(PROVIDERS[index]));
      return key;
    }

    std::optional<std::size_t> providerIndex(std::string_view provider) {
      for (std::size_t i = 0; i < PROVIDER_COUNT; ++i)
        if (PROVIDERS[i] == provider) return i;
      return std::nullopt;
    }

    double countOr(const rt::KvValue& value, double fallback = -1) {
      if (!value.isNumber()) return fallback;
      const double number = value.asNumber();
      return rt::Number::isSafeInteger(number) && number >= 0 ? number : fallback;
    }

    Row readRow(const rt::KvValue& value) {
      Row row;
      if (!value.isObject()) return row;
      const double alerted = countOr(value["alerted_at_ms"]);
      const double lastSent = countOr(value["last_sent_at_ms"]);
      const double failures = countOr(value["failures"]);
      const double firstFailure = countOr(value["first_failure_at_ms"]);
      if (alerted < 0 || lastSent < 0 || failures < 0 || firstFailure < 0) return Row{};
      const auto& outage = value["outage"];
      const auto& auth = value["auth"];
      const auto& account = value["account"];
      if (account.isString() && account.asString().size() <= 256) row.account = account.asString();
      row.alertedAtMs = alerted;
      row.lastSentAtMs = lastSent;
      row.suspectedAtMs = std::max(0.0, countOr(value["suspected_at_ms"]));
      row.signInAtMs = std::max(0.0, countOr(value["sign_in_at_ms"]));
      if (outage.isBool() && outage.asBool()) {
        row.outage = true;
        row.auth = auth.isBool() && auth.asBool();
        return row;
      }
      row.failures = std::min(failures, MIN_SUSTAINED_FAILURES);
      row.firstFailureAtMs = firstFailure;
      return row;
    }

    rt::KvValue writeRow(const Row& row) {
      return rt::KvValue::object({
        {"outage", row.outage},
        {"auth", row.auth},
        {"alerted_at_ms", row.alertedAtMs},
        {"last_sent_at_ms", row.lastSentAtMs},
        {"failures", row.failures},
        {"first_failure_at_ms", row.firstFailureAtMs},
        {"account", row.account},
        {"suspected_at_ms", row.suspectedAtMs},
        {"sign_in_at_ms", row.signInAtMs},
      });
    }

    enum class PushKind { none, action, transient, recovery };

    struct Transition {
      Row row;
      bool write = false;
      PushKind push = PushKind::none;
    };

    // `alertedAtMs` is set only by a delivered push, so zero on an outage means it still has to be sent.
    Transition decide(const Row& current, Kind kind, const std::string& account, double now) {
      Transition out{.row = current};
      if (kind == Kind::success) {
        // A sibling account serving keeps the broken account remembered and under suspicion.
        const bool sibling = !current.account.empty() && !account.empty() && current.account != account;
        const bool forget = !current.account.empty() && !sibling;
        if (!current.outage && current.failures == 0 && current.suspectedAtMs == 0 && !forget) return out;
        out.row = Row{};
        // An undelivered push may still be in flight; keeping its time lets delivery see this success.
        if (current.alertedAtMs <= 0) out.row.lastSentAtMs = current.lastSentAtMs;
        if (sibling) {
          out.row.lastSentAtMs = current.lastSentAtMs;
          out.row.account = current.account;
          out.row.alertedAtMs = current.alertedAtMs;
          out.row.suspectedAtMs = current.suspectedAtMs;
          out.row.signInAtMs = current.signInAtMs;
        }
        out.write = !(out.row == current);
        // No working-again push for an outage the owner was never told about.
        if (current.outage && current.alertedAtMs > 0) out.push = PushKind::recovery;
        return out;
      }
      bool action = kind == Kind::auth;
      bool suspicion = false;
      if (kind == Kind::unconfirmed) {
        const double since = current.suspectedAtMs;
        const bool live = since > 0 && now - since <= SUSPECT_TTL_MS;
        action = live && now - since >= CONFIRM_SPAN_MS;
        if (!live) {
          out.row.suspectedAtMs = now;
          if (current.account.empty()) out.row.account = account;
          suspicion = true;
        }
      }
      // Unproven evidence never sends or repeats a sign-in push that has not been delivered.
      const bool unproven = kind == Kind::unconfirmed && !action;
      // The same account already had a delivered sign-in push within the reminder interval.
      const bool cooling = !account.empty() && current.account == account && current.signInAtMs > 0 &&
                           now - current.signInAtMs < REMINDER_INTERVAL_MS;
      const bool signIn = action && !cooling;
      if (current.outage) {
        const bool escalate = signIn && !current.auth;
        const double delivered = current.auth ? current.signInAtMs : current.alertedAtMs;
        const double wait = delivered > 0 ? REMINDER_INTERVAL_MS : SEND_RETRY_MS;
        // Only fresh sign-in evidence may send a sign-in push that was never delivered.
        const bool held = !signIn && current.auth && current.signInAtMs <= 0;
        if (!held && (escalate || now - current.lastSentAtMs >= wait)) {
          out.row.auth = current.auth || signIn;
          if (escalate) {
            out.row.account = account;
            out.row.signInAtMs = 0;
          }
          out.row.lastSentAtMs = now;
          out.write = true;
          out.push = out.row.auth ? PushKind::action : PushKind::transient;
        }
        out.write = out.write || suspicion;
        return out;
      }
      // A single unchanged refresh is neither a sign-in alert nor a sustained failure.
      if (unproven) {
        out.write = suspicion;
        return out;
      }
      if (action) {
        if (cooling) return out;
        out.row = Row{.outage = true, .auth = true, .lastSentAtMs = now, .account = account, .suspectedAtMs = current.suspectedAtMs};
        out.write = true;
        out.push = PushKind::action;
        return out;
      }
      const bool first = current.failures <= 0 || current.firstFailureAtMs <= 0;
      const double failures = first ? 1 : std::min(current.failures + 1, MIN_SUSTAINED_FAILURES);
      const double since = first ? now : current.firstFailureAtMs;
      if (failures >= MIN_SUSTAINED_FAILURES && now - since >= MIN_OUTAGE_SPAN_MS) {
        out.row = Row{.outage = true, .lastSentAtMs = now, .account = current.account, .suspectedAtMs = out.row.suspectedAtMs,
                      .signInAtMs = current.signInAtMs};
        out.write = true;
        out.push = PushKind::transient;
        return out;
      }
      out.row.failures = failures;
      out.row.firstFailureAtMs = since;
      out.write = failures != current.failures || since != current.firstFailureAtMs;
      return out;
    }

    Push makePush(std::size_t index, PushKind kind, double now) {
      constexpr std::array<std::string_view, PROVIDER_COUNT> NAMES = {"ChatGPT", "Claude"};
      const std::string name(NAMES[index]);
      if (kind == PushKind::recovery) return Push{"Gateway provider recovery", name + " is working again.", index, 0};
      if (kind == PushKind::transient) return Push{"Gateway provider alert", name + " requests are failing. Check the gateway admin.", index, now};
      // Name what actually renews each credential: the gateway admin cannot sign in to either provider.
      const std::string_view renew = index == 0 ? "Run codex login on your Mac." : "Save a new Claude token or API key in gateway admin.";
      return Push{"Gateway provider alert", name + " sign-in required. " + std::string(renew), index, now, true};
    }

    // One high-priority push. Never throws, and a failure never logs the topic or payload.
    rt::Task<bool> publish(std::string url, rt::Fetch fetch, std::string title, std::string body) {
      try {
        rt::RequestInit init;
        init.method = "POST";
        init.redirect = "manual";
        init.headers = rt::Headers{{"Title", title}, {"Priority", "high"}, {"Content-Type", "text/plain"}};
        init.body = std::move(body);
        init.signal = rt::AbortSignal::timeout(NOTIFICATION_TIMEOUT_MS);
        auto sending = fetch(std::move(url), std::move(init));
        const auto response = co_await std::move(sending);
        if (const auto stream = response.body()) rt::spawn(stream->cancel(), rt::ignoreRejection);
        if (response.ok()) co_return true;
      } catch (...) {}
      rt::console::warn("[ai.ubq.fi] Provider alert notification failed.");
      co_return false;
    }

    // Sends one push. Only a delivered one marks the outage as alerted.
    rt::Task<bool> deliver(std::string url, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv, Push push) {
      const bool sent = co_await publish(url, fetch, std::move(push.title), std::move(push.body));
      if (push.sentAtMs <= 0) co_return sent;
      bool overtaken = false;
      try {
        const rt::KvKey key = stateKey(push.index);
        for (int attempt = 0; attempt < MAX_CONFLICT_ATTEMPTS; ++attempt) {
          const auto entry = co_await kv->get(key);
          Row row = readRow(entry.value);
          if (row.lastSentAtMs != push.sentAtMs) break;
          if (sent) {
            overtaken = !row.outage && row.alertedAtMs <= 0;
            // A success during delivery cleared the outage; only a sibling's memory needs the mark.
            if (overtaken && row.account.empty()) break;
            row.alertedAtMs = push.sentAtMs;
            if (push.signIn) row.signInAtMs = push.sentAtMs;
          } else if (row.outage && row.alertedAtMs > 0) {
            // A reminder or escalation of a delivered outage is retried by a later failure.
            row.lastSentAtMs = push.sentAtMs - REMINDER_INTERVAL_MS + SEND_RETRY_MS;
          } else {
            break;
          }
          auto atomic = kv->atomic();
          atomic->check(entry).set(key, writeRow(row));
          if ((co_await atomic->commit()).ok) break;
        }
      } catch (...) {}
      if (overtaken) {
        Push recovery = makePush(push.index, PushKind::recovery, 0);
        (void)co_await publish(url, fetch, std::move(recovery.title), std::move(recovery.body));
      }
      co_return sent;
    }

    rt::Task<void> apply(std::shared_ptr<State> owner, std::size_t index, Kind kind, std::string account) {
      try {
        const double now = rt::Math::trunc(rt::dateNow());
        if (!(now > 0)) co_return;
        const bool needsNetwork = kind == Kind::transient || kind == Kind::unconfirmed;
        if (needsNetwork && owner->offline && now - owner->offlineAtMs <= OFFLINE_HOLD_MS) co_return;
        const rt::KvKey key = stateKey(index);
        for (int attempt = 0; attempt < MAX_CONFLICT_ATTEMPTS; ++attempt) {
          const auto entry = co_await owner->kv->get(key);
          const Transition transition = decide(readRow(entry.value), kind, account, now);
          if (!transition.write) co_return;
          auto atomic = owner->kv->atomic();
          atomic->check(entry).set(key, writeRow(transition.row));
          if (!(co_await atomic->commit()).ok) continue;
          if (transition.push != PushKind::none && owner->notifications) {
            if (owner->notifications->enqueue(makePush(index, transition.push, now)) != "enqueued")
              rt::console::warn("[ai.ubq.fi] Provider alert notification was dropped.");
          }
          co_return;
        }
      } catch (...) {}
      rt::console::warn("[ai.ubq.fi] Provider alert state could not be persisted.");
    }

    rt::Task<void> drain(std::shared_ptr<State> owner) {
      std::vector<rt::Promise<void>> pending;
      for (const auto& tail : owner->tails) if (tail) pending.push_back(*tail);
      co_await rt::allSettled(std::move(pending)).wait();
      if (owner->notifications) co_await owner->notifications->close().wait();
    }

    rt::Task<void> enable(std::optional<std::string> topic, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv) {
      if (state || !kv) co_return;
      auto created = std::make_shared<State>();
      created->kv = std::move(kv);
      // The owner's private topic, shared with the prompt-cache warning. An invalid one never publishes.
      static const rt::Regex topicPattern("^[A-Za-z0-9_-]{1,64}$");
      const bool usable = topic && topicPattern.test(*topic);
      if (topic && !topic->empty() && !usable) rt::console::warn("[ai.ubq.fi] Invalid notification topic.");
      if (usable && fetch) {
        optional_telemetry_queue::OptionalTelemetryQueueOptions<Push> options;
        options.bounds.maxEntries = 32;
        options.measure = [](const Push& push) { return static_cast<double>(push.title.size() + push.body.size()); };
        options.write = [url = "https://ntfy.sh/" + *topic, fetch = std::move(fetch), kv = created->kv](Push push) {
          return rt::Promise<bool>(deliver(url, fetch, kv, std::move(push)));
        };
        created->notifications = optional_telemetry_queue::createOptionalTelemetryQueue(std::move(options));
      }
      state = std::move(created);
    }
  }

  bool isOfflineTransportText(std::string_view text) {
    const std::string lower = rt::toLowerCase(text);
    for (const std::string_view needle : {"enotfound", "getaddrinfo", "eai_again", "eai_nodata", "enetunreach", "ehostunreach",
                                           "network is unreachable", "network is down", "network is offline"})
      if (rt::includes(lower, needle)) return true;
    return false;
  }

  Kind classifyHealthEvent(std::string_view provider, std::string_view event, std::optional<double> status) {
    // Refresh events carry no error code; the refresh paths classify those failures themselves.
    if (event == "refresh_success" || event == "refresh_failed") return Kind::ignored;
    const bool claude = provider == "claude_code";
    if (!claude && provider != "codex") return Kind::ignored;
    // Claude records success when headers arrive, so its success comes from the completed request instead.
    if (event == "success") return claude ? Kind::ignored : Kind::success;
    // An upstream request timeout can arrive as a merely "reachable" route.
    if (status == 408) return Kind::transient;
    // A first Codex 401 is repaired by a token refresh, so only the refresh outcome confirms it.
    if (status == 401) return claude ? Kind::auth : Kind::ignored;
    if (event != "upstream_error") return Kind::ignored;
    // Codex transport failures are counted where the dispatcher raises them.
    if (!status) return claude ? Kind::transient : Kind::ignored;
    if (claude && status == 403) return Kind::transient;
    // A 2xx here is a stream that failed after its headers; only the request log knows why.
    if (*status >= 500) return Kind::transient;
    return Kind::ignored;
  }

  Kind classifyStreamOutcome(const StreamOutcome& outcome) {
    const bool claude = outcome.provider == "claude_code";
    if (!claude && outcome.provider != "chatgpt_codex") return Kind::ignored;
    if (outcome.status < 200 || outcome.status >= 300 || outcome.interrupted) return Kind::ignored;
    if (outcome.deliveredSuccess) return claude ? Kind::success : Kind::ignored;
    if (outcome.terminalType != "response.failed" && outcome.terminalType != "error" && outcome.terminalType != "eof" &&
        outcome.terminalType != "deadline")
      return Kind::ignored;
    // A named error or an upstream HTTP status was already observed where the gateway raised it.
    if (outcome.callerError || !outcome.errorCode.empty() || outcome.failureKind.starts_with("upstream_http_") ||
        outcome.failureKind == "cancellation" || outcome.failureKind == "aggregate_context_overflow")
      return Kind::ignored;
    return Kind::transient;
  }

  void observeHealth(std::string_view provider, std::string_view account, std::string_view event, std::optional<double> status) {
    const auto owner = state;
    // A refresh event's status is synthesized by the gateway, so it says nothing about the network.
    if (!owner || event == "refresh_success" || event == "refresh_failed") return;
    // An HTTP response from a watched provider proves the host is online.
    if (status && (provider == "codex" || provider == "claude_code")) {
      owner->offline = false;
      owner->offlineAtMs = 0;
    }
    const Kind kind = classifyHealthEvent(provider, event, status);
    if (kind == Kind::ignored) return;
    // A Claude health identity is account:cohort:generation; alerts and the request log share the cohort.
    if (provider == "claude_code") {
      const auto last = account.rfind(':');
      const auto middle = last == std::string_view::npos || last == 0 ? std::string_view::npos : account.rfind(':', last - 1);
      if (middle != std::string_view::npos) account = account.substr(middle + 1, last - middle - 1);
    }
    (void)record(provider == "codex" ? std::string_view("chatgpt_codex") : provider, kind, account);
  }

  Kind classifyCodexRefreshFailure(std::string_view errorCode, double status, std::string_view message, std::string_view causeText) {
    // A refused stale replacement is a rotation race, not a login the user must repair.
    if (rt::includes(rt::toLowerCase(message), "stale native codex credential")) return Kind::ignored;
    std::string combined(message);
    combined.push_back(' ');
    combined.append(causeText);
    if (isOfflineTransportText(combined)) return Kind::offline;
    if (errorCode == "refresh_token_reused" || errorCode == "codex_auth_invalid" || errorCode == "codex_auth_owner_conflict" ||
        errorCode == "codex_auth_missing")
      return Kind::auth;
    if (errorCode == "codex_auth_refresh_failed") {
      // The native Codex owner reports only that nothing changed, whether it was refused or never connected.
      if (rt::includes(rt::toLowerCase(message), "did not advance") ||
          rt::includes(rt::toLowerCase(message), "did not persist a new credential generation"))
        return Kind::unconfirmed;
      const std::string lower = rt::toLowerCase(message);
      // The auth server answered with something other than a refused grant (for example a 5xx).
      if (rt::includes(lower, "refresh failed (status ")) return Kind::transient;
      // Coordination and response-shape faults are not proof of a credential the user must replace.
      for (const std::string_view transient : {"could not persist", "missing access_token", "ownership requires",
                                                "ownership changed concurrently"})
        if (rt::includes(lower, transient)) return Kind::transient;
      return Kind::auth;
    }
    if (errorCode == "codex_auth_refresh_unreachable" || errorCode == "codex_auth_owner_unavailable") return Kind::transient;
    if (status == 401) return Kind::auth;
    if (status >= 500 || status == 408) return Kind::transient;
    return Kind::ignored;
  }

  rt::Task<void> enableForMacService(std::optional<std::string> topic, std::shared_ptr<rt::Kv> kv) {
    return enable(std::move(topic), rt::defaultFetch(), std::move(kv));
  }

  rt::Promise<void> closeNotifications() {
    const auto owner = state;
    if (!owner) return rt::Promise<void>::resolve();
    owner->accepting = false;
    return rt::Promise<void>(drain(owner));
  }

  void noteTransportText(std::string_view text) {
    const auto owner = state;
    if (!owner || !isOfflineTransportText(text)) return;
    owner->offline = true;
    owner->offlineAtMs = rt::dateNow();
  }

  void noteTransportFailure(const rt::Reason& error) {
    if (!state || !error) return;
    std::string text;
    rt::Reason current = error;
    for (int depth = 0; depth < 8 && current; ++depth) {
      if (const std::optional<std::string> message = rt::errorMessage(current)) {
        text.append(*message);
        text.push_back(' ');
      }
      const std::optional<rt::Reason> cause = rt::errorCause(current);
      if (!cause || !*cause) break;
      current = *cause;
    }
    noteTransportText(text);
  }

  rt::Promise<void> record(std::string_view provider, Kind kind, std::string_view account) {
    const auto owner = state;
    if (!owner || !owner->accepting || !owner->kv) return rt::Promise<void>::resolve();
    const std::optional<std::size_t> index = providerIndex(provider);
    if (!index) return rt::Promise<void>::resolve();
    if (kind == Kind::offline) {
      owner->offline = true;
      owner->offlineAtMs = rt::dateNow();
      return rt::Promise<void>::resolve();
    }
    if (kind == Kind::ignored) return rt::Promise<void>::resolve();
    if (kind == Kind::success) {
      owner->offline = false;
      owner->offlineAtMs = 0;
    }
    auto& tail = owner->tails[*index];
    const auto previous = tail.value_or(rt::Promise<void>::resolve());
    auto next = previous.then([owner, index = *index, kind, account = std::string(account)] {
      return rt::Promise<void>(apply(owner, index, kind, account));
    }).catch_(rt::ignoreRejection);
    tail = next;
    (void)next.finally_([weak = std::weak_ptr<State>(owner), index = *index, next] {
      if (auto live = weak.lock(); live && live->tails[index] == next) live->tails[index].reset();
    });
    return next;
  }

  rt::Task<void> enableForTest(std::optional<std::string> topic, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv) {
    return enable(std::move(topic), std::move(fetch), std::move(kv));
  }

  rt::Promise<void> flushNotificationsForTest() {
    return state && state->notifications ? state->notifications->flush() : rt::Promise<void>::resolve();
  }

  void resetForTest() { state.reset(); }
}

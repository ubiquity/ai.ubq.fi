#pragma once
// Outage alerts for the two subscription routes, chatgpt_codex and claude_code. Pushes go to
// the owner's private UOS_GATEWAY_CACHE_NTFY_TOPIC topic.
#include "uos/rt/fetch.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/prelude.hpp"

#include <memory>
#include <optional>
#include <string_view>

namespace uos::provider::alerts {
  // `auth` needs the user and alerts at once; `transient` must be sustained. `unconfirmed` is a
  // native refresh that changed nothing, which an offline Mac and an expired login both produce.
  enum class Kind { success, auth, transient, offline, ignored, unconfirmed };

  // Classifies one provider-health event of a real upstream request. `provider` is the health id.
  Kind classifyHealthEvent(std::string_view provider, std::string_view event, std::optional<double> status);

  // What the request log knows about a stream on a subscription route once it has settled.
  struct StreamOutcome {
    std::string_view provider{};
    double status = 0;
    std::string_view terminalType{};
    std::string_view failureKind{};
    std::string_view errorCode{};
    bool callerError = false;
    bool interrupted = false;
    bool deliveredSuccess = false;
  };

  // Classifies what the health record cannot see: a stream that fails after a 2xx, and Claude success.
  Kind classifyStreamOutcome(const StreamOutcome& outcome);

  // The single observation point for upstream request results. Never blocks the caller.
  void observeHealth(std::string_view provider, std::string_view account, std::string_view event, std::optional<double> status);

  // Classifies a Codex credential refresh failure. `message` and `causeText` are inspected only for
  // classification; they are never stored or sent.
  Kind classifyCodexRefreshFailure(std::string_view errorCode, double status, std::string_view message, std::string_view causeText);

  // True when transport text looks like the whole host is offline (DNS or no network route).
  bool isOfflineTransportText(std::string_view text);

  rt::Task<void> enableForMacService(std::optional<std::string> topic, std::shared_ptr<rt::Kv> kv);
  rt::Promise<void> closeNotifications();

  // Observes a raw transport failure to detect an offline host. Never stores or sends the text.
  void noteTransportFailure(const rt::Reason& error);
  void noteTransportText(std::string_view text);

  // Records one observation for chatgpt_codex or claude_code. The returned promise settles after durable bookkeeping and any queued
  // notification attempt. Callers must not await it on the request path.
  // `account` only distinguishes accounts inside one provider; it is stored in KV and never sent.
  rt::Promise<void> record(std::string_view provider, Kind kind, std::string_view account = {});

  // The fixture supplies its own transport so this path cannot publish publicly.
  rt::Task<void> enableForTest(std::optional<std::string> topic, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv);
  rt::Promise<void> flushNotificationsForTest();
  void resetForTest();
}

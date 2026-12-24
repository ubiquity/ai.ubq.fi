#pragma once

#include "uos/rt/fetch.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/prelude.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace uos::cache::prompt_cache_warning {
  rt::Task<void> enableForMacService(std::optional<std::string> topic, std::shared_ptr<rt::Kv> kv);
  rt::Promise<void> closeNotifications();

  void bindPrincipal(const rt::Request& request, std::string_view principal, const std::optional<std::string>& bearer) noexcept;
  void bindSession(const rt::Request& request, const json::object& body) noexcept;

  struct Usage {
    std::string_view provider;
    std::string_view model;
    std::string_view telemetryStatus;
    std::optional<double> inputTokens;
    std::optional<double> cachedInputTokens;
    std::optional<double> cacheWriteInputTokens;
    std::string_view accountCohortId{};
  };
  // Request delivery has settled before this call. The terminal task drains the durable write.
  rt::Promise<void> recordCompleted(const rt::Request& request, const Usage& usage);
  rt::Task<std::optional<json::object>> snapshot();

  // The fixture supplies its own transport so this path cannot publish publicly.
  rt::Task<void> enableForTest(std::optional<std::string> topic, rt::Fetch fetch, std::shared_ptr<rt::Kv> kv);
  rt::Promise<void> flushNotificationsForTest();
  void resetForTest();
}

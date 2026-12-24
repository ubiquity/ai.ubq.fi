#pragma once

#include "uos/rt/fetch.hpp"
#include "uos/rt/prelude.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace uos::cache::prompt_cache_warning {
  void enableForMacService(const std::optional<std::string>& topic);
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
  };
  void recordCompleted(const rt::Request& request, const Usage& usage) noexcept;
  std::optional<json::object> snapshot();

  // The fixture supplies its own transport so this path cannot publish publicly.
  void enableForTest(const std::optional<std::string>& topic, rt::Fetch fetch);
  rt::Promise<void> flushNotificationsForTest();
  void resetForTest();
}

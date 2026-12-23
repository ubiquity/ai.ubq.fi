#pragma once
// Port of src/paid-fallback/claude-code-route.ts.
#include "uos/openai_telemetry.hpp"
#include "uos/provider/claude_code_fwd.hpp"
#include "uos/rt/abort.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/prelude.hpp"

#include <optional>
#include <string>

namespace uos::paid_fallback::claude_code_route {
  struct SubscriptionOptions {
    std::string model;
    std::optional<rt::AbortSignal> signal{};
    const openai_telemetry::UsageContext* usageContext = nullptr;
    provider::claude_code::ClaudeCodeEnvLookup env{};
    provider::claude_code::ClaudeCodeFetch fetcher{};
    // Present only when the caller omitted an effort.
    std::optional<std::string> defaultReasoningEffort{};
  };
  struct SubscriptionAttempt {
    openai_telemetry::RoutedResponsesUpstream routed;
    bool mayContinueToPaid = false;
  };
  /** Retain the Claude outcome until the caller has admitted an exact-model paid continuation. */
  rt::Task<std::optional<SubscriptionAttempt>> attemptClaudeCodeSubscription(json::object body, SubscriptionOptions options);
}

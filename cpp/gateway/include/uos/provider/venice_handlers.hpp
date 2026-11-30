#pragma once

#include "uos/openai_telemetry.hpp"

#include <string>

namespace uos::provider::venice {
  enum class Endpoint { chatCompletions, responses };

  rt::Task<rt::Response> handleTextRequest(rt::Request request, json::object body, std::string model,
                                         Endpoint endpoint, bool enabled, const openai_telemetry::UsageContext* context);
}

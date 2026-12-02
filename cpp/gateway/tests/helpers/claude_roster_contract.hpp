#pragma once
// Additive Claude roster contract fields shared by the frozen TypeScript vectors.
// The vectors predate active_generation/active_transition_reason; DECISIONS.md
// 2026-11-30 multi-subscription pools makes those fields part of the roster.
// These helpers patch only those fields so unrelated recorded values stay byte-identical.
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace uos::tests::helpers::claude_roster_contract {
  namespace json = uos::json;
  namespace rt = uos::rt;

  inline void apply(json::value& expected, std::optional<double> activeGeneration, std::optional<std::string_view> transitionReason) {
    if (expected.is_object()) {
      json::object& object = expected.as_object();
      const bool roster = rt::get(object, "v") != nullptr && rt::get(object, "accounts") != nullptr && rt::get(object, "active_reason") != nullptr;
      if (roster) {
        if (activeGeneration && rt::get(object, "active_generation") == nullptr) object["active_generation"] = rt::makeNumber(*activeGeneration);
        if (transitionReason && !transitionReason->empty() && rt::get(object, "active_transition_reason") == nullptr)
          object["active_transition_reason"] = std::string(*transitionReason);
      }
      for (const auto& key : rt::objectKeys(object))
        if (json::value* child = rt::get(object, key)) apply(*child, activeGeneration, transitionReason);
    } else if (expected.is_array()) {
      for (json::value& child : expected.as_array()) apply(child, activeGeneration, transitionReason);
    }
  }
}

#pragma once

#include "uos/models/codex_models_fetch.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/request_policy.hpp"
#include "uos/synthetic/orchestrator.hpp"

namespace uos::synthetic::orchestrator {
  inline double liveCodexContextWindow(const json::object& record) {
    for (const auto* key : {"max_context_window", "max_context_window_tokens", "context_window", "context_window_tokens"}) {
      if (const auto value = rt::getNumber(record, key); value && rt::Number::isSafeInteger(*value) && *value > 0) return *value;
    }
    return 0;
  }

  inline double liveClaudeContextWindow(const provider::claude_code_models::ClaudeCodeModel& model) {
    const auto window = model.context_window_tokens.value_or(0);
    return rt::Number::isSafeInteger(window) && window > 0 ? window : 0;
  }

  inline std::vector<std::string> newestStableModelIds(const std::vector<std::string>& ids, std::string_view provider) {
    std::map<std::string, std::pair<std::string, std::vector<std::string>>> families;
    for (const auto& id : ids) {
      const auto parsed = models::family_latest::parseStableFamilyId(id);
      if (!parsed || parsed->provider != provider) continue;
      auto [entry, inserted] = families.try_emplace(parsed->key, id, parsed->version);
      if (inserted) continue;
      const int compared = models::family_latest::compareVersions(parsed->version, entry->second.second);
      if (compared > 0 || (compared == 0 && id < entry->second.first)) entry->second = {id, parsed->version};
    }
    std::vector<std::string> newest;
    newest.reserve(families.size());
    for (const auto& entry : families) newest.push_back(entry.second.first);
    return newest;
  }

  inline void addCatalogModel(CatalogContract& contract, double window, const std::vector<std::string>& efforts) {
    contract.context_window = std::max(contract.context_window, std::min(window, ADVERTISED_CONTEXT_WINDOW_CAP));
    for (const auto& effort : efforts) {
      const auto normalized = rt::toLowerCase(rt::trim(effort));
      if (reasoningLevelRank(normalized) >= 0 &&
          std::find(contract.reasoning_levels.begin(), contract.reasoning_levels.end(), normalized) == contract.reasoning_levels.end())
        contract.reasoning_levels.push_back(normalized);
    }
  }

  inline void finishCatalogContract(CatalogContract& contract) {
    if (contract.context_window <= 0) contract.context_window = ADVERTISED_CONTEXT_WINDOW_CAP;
    if (contract.reasoning_levels.empty()) for (const auto level : REASONING_LEVELS) contract.reasoning_levels.emplace_back(level);
    std::sort(contract.reasoning_levels.begin(), contract.reasoning_levels.end(), [](const auto& left, const auto& right) {
      return reasoningLevelRank(left) < reasoningLevelRank(right);
    });
    contract.default_reasoning_level = defaultReasoningLevelFor(contract.reasoning_levels);
  }

  // Catalog reads already have the Claude snapshot. Read the raw Codex
  // snapshot without fetching or inheriting client-catalog enrichment.
  inline rt::Task<void> resolveAdvertisedCatalogContract(
      const std::optional<provider::selection::ProviderSelection>& selection,
      const std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot>& claude) {
    CatalogContract contract{.context_window = 0};
    bool has_models = false;
    if (provider::selection::isProviderEnabled("codex", selection)) {
      std::optional<json::object> codex;
      try { codex = co_await models::codex_models_fetch::loadFullCodexModelsSnapshot(); } catch (...) {}
      if (codex) {
        const auto newest = newestStableModelIds(models::family_latest::snapshotModelIds(*codex), "codex");
        if (const auto* rows = rt::getArray(*codex, "models")) for (const auto& row : *rows) {
          if (!row.is_object() || models::family_latest::isHiddenCodexRecord(row.as_object())) continue;
          const auto id = models::family_latest::modelIdFromRecord(row.as_object());
          if (std::find(newest.begin(), newest.end(), id) == newest.end()) continue;
          addCatalogModel(contract, liveCodexContextWindow(row.as_object()), request_policy::getCodexModelReasoning(row.as_object()).levels);
          has_models = true;
        }
      }
    }
    if (claude && provider::selection::isProviderEnabled("claude_code", selection)) {
      std::vector<std::string> ids;
      for (const auto& model : claude->models) ids.push_back(model.id);
      const auto newest = newestStableModelIds(ids, "claude_code");
      for (const auto& model : claude->models) {
        if (std::find(newest.begin(), newest.end(), model.id) == newest.end()) continue;
        addCatalogModel(contract, liveClaudeContextWindow(model), provider::claude_code_models::claudeCodeReasoningLevels(model));
        has_models = true;
      }
    }
    if (has_models) {
      finishCatalogContract(contract);
      rememberCatalogContract(contract);
    } else {
      co_await restoreCatalogContract();
    }
  }
}

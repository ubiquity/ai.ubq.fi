#include "uos/models/family_latest.hpp"

#include "uos/kv.hpp"
#include "uos/models/codex_models_fetch.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/synthetic/orchestrator.hpp"

namespace uos::models::family_latest {
  rt::Task<CatalogIds> loadEnabledProviderCatalogIds(
      const std::optional<provider::selection::ProviderSelection>& selection) {
    CatalogIds result;
    if (provider::selection::isProviderEnabled("codex", selection)) {
      std::optional<models::codex_models::CodexModelsSnapshot> full;
      try { full = co_await models::codex_models_fetch::loadFullCodexModelsSnapshot(); } catch (...) {}
      const auto hidden = full ? hiddenCodexModelIds(*full) : std::vector<std::string>{};
      std::optional<models::codex_models::CodexModelsSnapshot> snapshot;
      try { snapshot = co_await models::codex_models_fetch::loadCodexModelsSnapshot(); } catch (...) {}
      if (snapshot) result.codex = snapshotModelIds(*snapshot);
      excludeModelIds(result.codex, hidden);
      if (result.codex.empty() && full) result.codex = snapshotModelIds(*full);
    }
    if (provider::selection::isProviderEnabled("claude_code", selection)) {
      try {
        auto snapshot = co_await provider::claude_code_models::fetchClaudeCodeModels();
        if (snapshot) for (const auto& model : snapshot->models) result.claudeCode.push_back(model.id);
      } catch (...) {}
    }
    co_return result;
  }

  rt::Task<std::optional<ResolvedAlias>> resolveAlias(std::string_view requestedModel, std::string_view conversationKey) {
    const auto definition = aliasDefinition(requestedModel);
    if (!definition) co_return std::nullopt;
    std::optional<provider::selection::ProviderSelection> selection;
    try { selection = co_await provider::selection::loadProviderSelectionCached(); } catch (...) { co_return std::nullopt; }
    if (!isProviderEligible(definition->provider, selection)) co_return std::nullopt;
    std::shared_ptr<rt::Kv> kv;
    try { auto kvPromise = kv::getKv(); kv = co_await kvPromise.wait(); } catch (...) { co_return std::nullopt; }
    if (!kv) co_return std::nullopt;
    std::optional<codex_models_whitelist::CodexModelsWhitelist> whitelist;
    try { whitelist = co_await codex_models_whitelist::loadCodexModelsWhitelist(kv); } catch (...) { co_return std::nullopt; }
    if (!whitelist || whitelist->model_ids.empty()) co_return std::nullopt;
    const auto catalogs = co_await loadEnabledProviderCatalogIds(selection);
    const auto& models = definition->provider == "codex" ? catalogs.codex : catalogs.claudeCode;
    if (!conversationKey.empty()) {
      const auto pinned = ::uos::synthetic::orchestrator::conversationPin(
          conversationPinKey(definition->id, conversationKey), rt::dateNow());
      if (pinned && isEligiblePinnedModel(definition->provider, definition->family, *pinned, models, whitelist))
        co_return ResolvedAlias{*definition, *pinned};
    }
    auto model = latestStableApproved(definition->family, models, whitelist);
    if (!model) co_return std::nullopt;
    co_return ResolvedAlias{*definition, std::move(*model)};
  }
}

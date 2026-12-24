#include "uos/models/family_latest.hpp"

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
    std::optional<rt::Promise<std::optional<std::string>>> pinPromise;
    if (!conversationKey.empty()) {
      std::string pinKey = conversationPinKey(definition->id, conversationKey);
      pinPromise.emplace(::uos::synthetic::orchestrator::resolveConversationPin(std::move(pinKey), rt::dateNow()));
    }
    const auto catalogs = co_await loadEnabledProviderCatalogIds(selection);
    const auto& models = definition->provider == "codex" ? catalogs.codex : catalogs.claudeCode;
    if (pinPromise) {
      const auto pinned = co_await pinPromise->wait();
      if (pinned && isEligiblePinnedModel(definition->provider, definition->family, *pinned, models))
        co_return ResolvedAlias{*definition, *pinned};
    }
    auto model = latestStable(definition->family, models);
    if (!model) co_return std::nullopt;
    co_return ResolvedAlias{*definition, std::move(*model)};
  }
}

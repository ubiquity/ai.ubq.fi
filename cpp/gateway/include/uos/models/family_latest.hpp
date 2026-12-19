#pragma once
#include "uos/models/codex_models_whitelist.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/string.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uos::models::family_latest {
  enum class Family { claude_opus, claude_fable, gpt_astra, gpt_sol };

  struct AliasDefinition {
    std::string_view id;
    Family family;
    std::string_view provider;
  };

  inline constexpr std::array<AliasDefinition, 4> ALIASES{{
    {"ubiquity/opus-latest", Family::claude_opus, "claude_code"},
    {"ubiquity/fable-latest", Family::claude_fable, "claude_code"},
    {"ubiquity/astra-latest", Family::gpt_astra, "codex"},
    {"ubiquity/sol-latest", Family::gpt_sol, "codex"},
  }};

  inline std::optional<AliasDefinition> aliasDefinition(std::string_view model) {
    const auto normalized = rt::toLowerCase(rt::trim(model));
    for (const auto& value : ALIASES) if (normalized == value.id) return value;
    return std::nullopt;
  }

  inline bool isAlias(std::string_view model) { return aliasDefinition(model).has_value(); }

  inline std::string_view providerForFamily(Family family) {
    if (family == Family::claude_opus || family == Family::claude_fable) return "claude_code";
    return "codex";
  }

  inline std::optional<std::vector<std::string>> parseNumericVersion(std::string_view text) {
    if (text.empty()) return std::nullopt;
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= text.size()) {
      const auto separator = text.find_first_of(".-", start);
      const auto end = separator == std::string_view::npos ? text.size() : separator;
      const auto part = text.substr(start, end - start);
      if (part.empty()) return std::nullopt;
      for (const char value : part) if (value < '0' || value > '9') return std::nullopt;
      const auto firstNonZero = part.find_first_not_of('0');
      parts.emplace_back(firstNonZero == std::string_view::npos ? std::string("0") : std::string(part.substr(firstNonZero)));
      if (separator == std::string_view::npos) break;
      start = separator + 1;
    }
    while (parts.size() > 1 && parts.back() == "0") parts.pop_back();
    return parts;
  }

  inline int compareVersionParts(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) return left.size() < right.size() ? -1 : 1;
    if (left == right) return 0;
    return left < right ? -1 : 1;
  }

  inline int compareVersions(const std::vector<std::string>& left, const std::vector<std::string>& right) {
    const auto count = std::min(left.size(), right.size());
    for (std::size_t index = 0; index < count; ++index) {
      const int compared = compareVersionParts(left[index], right[index]);
      if (compared != 0) return compared;
    }
    if (left.size() == right.size()) return 0;
    return left.size() < right.size() ? -1 : 1;
  }

  struct VersionMatch {
    Family family;
    std::string provider;
    std::vector<std::string> version;
    std::string model;
  };

  // Only an exact numeric family id is eligible. Trailing tags such as
  // `-preview`, `-beta`, `-pro` or other families never cross-match.
  inline std::optional<VersionMatch> matchStableFamily(std::string_view provider, std::string_view modelId) {
    const std::string model = rt::trim(modelId);
    if (provider == "claude_code") {
      static constexpr std::array<std::pair<std::string_view, Family>, 2> FAMILIES{{
        {"claude-opus-", Family::claude_opus},
        {"claude-fable-", Family::claude_fable},
      }};
      for (const auto& [prefix, family] : FAMILIES) {
        if (!model.starts_with(prefix)) continue;
        auto version = parseNumericVersion(std::string_view(model).substr(prefix.size()));
        if (!version) return std::nullopt;
        return VersionMatch{family, "claude_code", std::move(*version), model};
      }
      return std::nullopt;
    }
    if (provider == "codex") {
      if (!model.starts_with("gpt-")) return std::nullopt;
      static constexpr std::array<std::pair<std::string_view, Family>, 2> FAMILIES{{
        {"-astra", Family::gpt_astra},
        {"-sol", Family::gpt_sol},
      }};
      for (const auto& [suffix, family] : FAMILIES) {
        if (!model.ends_with(suffix) || model.size() <= 4 + suffix.size()) continue;
        auto version = parseNumericVersion(std::string_view(model).substr(4, model.size() - 4 - suffix.size()));
        if (!version) return std::nullopt;
        return VersionMatch{family, "codex", std::move(*version), model};
      }
      return std::nullopt;
    }
    return std::nullopt;
  }

  // Exact numeric version components for canonical model-id and slug matching.
  // Unlike parseNumericVersion, this preserves every component verbatim so two
  // different version strings can never share one ranking key.
  inline std::optional<std::vector<std::string>> exactNumericComponents(std::string_view text, bool allow_dots) {
    if (text.empty()) return std::nullopt;
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) {
      std::size_t end = start;
      while (end < text.size() && text[end] != '-' && !(allow_dots && text[end] == '.')) ++end;
      const auto part = text.substr(start, end - start);
      if (part.empty()) return std::nullopt;
      for (const char value : part) if (value < '0' || value > '9') return std::nullopt;
      parts.emplace_back(part);
      if (end >= text.size()) break;
      start = end + 1;
    }
    return parts;
  }

  // Canonical concrete gateway id for the four stable families and the exact
  // legacy Luna row. `allow_dots` accepts gateway model ids such as
  // `gpt-6.10-astra`; Artificial Analysis slugs only allow dash-separated
  // numeric components.
  inline std::optional<std::string> canonicalGatewayModelId(std::string_view modelId, bool allow_dots) {
    const std::string model = rt::trim(modelId);
    if (model == "gpt-6-luna") return model;
    if (model.starts_with("claude-opus-") || model.starts_with("claude-fable-")) {
      const std::string_view prefix = model.starts_with("claude-opus-") ? "claude-opus-" : "claude-fable-";
      auto components = exactNumericComponents(std::string_view(model).substr(prefix.size()), allow_dots);
      if (!components) return std::nullopt;
      return std::string(prefix) + rt::join(*components, "-");
    }
    if (model.starts_with("gpt-")) {
      std::string_view suffix;
      if (model.ends_with("-astra")) suffix = "-astra";
      else if (model.ends_with("-sol")) suffix = "-sol";
      else return std::nullopt;
      if (model.size() <= 4 + suffix.size()) return std::nullopt;
      auto components = exactNumericComponents(std::string_view(model).substr(4, model.size() - 4 - suffix.size()), allow_dots);
      if (!components) return std::nullopt;
      return std::string("gpt-") + rt::join(*components, ".") + std::string(suffix);
    }
    return std::nullopt;
  }

  // Artificial Analysis joins numeric version components with hyphens. Claude
  // gateway ids already use hyphens; GPT gateway ids place dots between numeric
  // components. Both directions preserve every component exactly, so scores
  // cannot leak between versions such as 6.1 and 6.10.
  inline std::optional<std::string> gatewayModelIdFromAaSlug(std::string_view aaSlug) {
    return canonicalGatewayModelId(aaSlug, false);
  }

  inline std::optional<std::string> aaSlugForGatewayModelId(std::string_view modelId) {
    const std::string model = rt::trim(modelId);
    if (model == "gpt-6-luna") return model;
    if (model.starts_with("claude-opus-") || model.starts_with("claude-fable-")) return canonicalGatewayModelId(model, true);
    if (model.starts_with("gpt-")) {
      std::string_view suffix;
      if (model.ends_with("-astra")) suffix = "-astra";
      else if (model.ends_with("-sol")) suffix = "-sol";
      else return std::nullopt;
      if (model.size() <= 4 + suffix.size()) return std::nullopt;
      auto components = exactNumericComponents(std::string_view(model).substr(4, model.size() - 4 - suffix.size()), true);
      if (!components) return std::nullopt;
      return std::string("gpt-") + rt::join(*components, "-") + std::string(suffix);
    }
    return std::nullopt;
  }

  inline std::optional<std::string> latestStable(Family family, const std::vector<std::string>& modelIds) {
    const auto provider = providerForFamily(family);
    std::optional<VersionMatch> best;
    for (const auto& model : modelIds) {
      auto parsed = matchStableFamily(provider, model);
      if (!parsed || parsed->family != family) continue;
      if (!best || compareVersions(parsed->version, best->version) > 0) best = std::move(parsed);
    }
    if (!best) return std::nullopt;
    return best->model;
  }

  // Dispatch approval is exact: the resolved stable version must be named in
  // the non-empty admin whitelist. The alias row is independently filtered by
  // catalog visibility below.
  inline bool isExactWhitelistApproved(
      const std::optional<models::codex_models_whitelist::CodexModelsWhitelist>& whitelist,
      std::string_view modelId) {
    if (!whitelist || whitelist->model_ids.empty()) return false;
    return std::find(whitelist->model_ids.begin(), whitelist->model_ids.end(), std::string(modelId)) !=
           whitelist->model_ids.end();
  }

  // Catalog and dispatch resolution must filter exact approval before numeric
  // ordering so a newer unapproved release cannot hide an older approved one.
  inline std::optional<std::string> latestStableApproved(
      Family family, const std::vector<std::string>& modelIds,
      const std::optional<models::codex_models_whitelist::CodexModelsWhitelist>& whitelist) {
    std::vector<std::string> approved;
    approved.reserve(modelIds.size());
    for (const auto& model : modelIds) {
      if (isExactWhitelistApproved(whitelist, model)) approved.push_back(model);
    }
    return latestStable(family, approved);
  }

  inline bool isAliasCatalogVisible(
      const std::optional<models::codex_models_whitelist::CodexModelsWhitelist>& whitelist,
      std::string_view aliasId, std::string_view resolvedModelId) {
    return isExactWhitelistApproved(whitelist, resolvedModelId) && isExactWhitelistApproved(whitelist, aliasId);
  }

  // Codex may normalize a hide+supported_in_api row so direct exact requests
  // keep working. Alias resolution must still exclude every hidden candidate.
  inline bool isHiddenCodexRecord(const json::object& row) {
    const auto visibility = rt::getString(row, "visibility");
    return visibility && rt::toLowerCase(rt::trim(*visibility)) == "hide";
  }

  inline bool isEligiblePinnedModel(
      std::string_view provider, Family family, std::string_view modelId,
      const std::vector<std::string>& visibleModelIds,
      const std::optional<models::codex_models_whitelist::CodexModelsWhitelist>& whitelist) {
    if (!isExactWhitelistApproved(whitelist, modelId)) return false;
    const auto parsed = matchStableFamily(provider, modelId);
    if (!parsed || parsed->family != family) return false;
    return std::find(visibleModelIds.begin(), visibleModelIds.end(), std::string(modelId)) != visibleModelIds.end();
  }

  inline std::string conversationPinKey(std::string_view aliasId, std::string_view conversationKey) {
    return std::string(aliasId) + "\x1f" + std::string(conversationKey);
  }

  inline bool isProviderEligible(std::string_view provider,
                                 const std::optional<provider::selection::ProviderSelection>& selection) {
    return provider::selection::isProviderEnabled("ubiquity", selection) &&
           provider::selection::isProviderEnabled(provider, selection);
  }

  inline std::string modelIdFromRecord(const json::object& row) {
    static constexpr std::array<std::string_view, 4> KEYS{"slug", "id", "model", "name"};
    for (const auto key : KEYS) {
      if (const auto value = rt::getString(row, key)) {
        const auto trimmed = rt::trim(*value);
        if (!trimmed.empty()) return trimmed;
      }
    }
    return {};
  }

  inline std::vector<std::string> snapshotModelIds(const json::object& snapshot) {
    std::vector<std::string> ids;
    const auto* rows = rt::getArray(snapshot, "models");
    if (!rows) return ids;
    for (const auto& row : *rows) {
      if (!row.is_object()) continue;
      if (isHiddenCodexRecord(row.as_object())) continue;
      auto id = modelIdFromRecord(row.as_object());
      if (!id.empty()) ids.push_back(std::move(id));
    }
    return ids;
  }

  inline std::vector<std::string> hiddenCodexModelIds(const json::object& snapshot) {
    std::vector<std::string> ids;
    const auto* rows = rt::getArray(snapshot, "models");
    if (!rows) return ids;
    for (const auto& row : *rows) {
      if (!row.is_object() || !isHiddenCodexRecord(row.as_object())) continue;
      auto id = modelIdFromRecord(row.as_object());
      if (!id.empty()) ids.push_back(std::move(id));
    }
    return ids;
  }

  inline void excludeModelIds(std::vector<std::string>& ids, const std::vector<std::string>& excluded) {
    if (excluded.empty()) return;
    ids.erase(std::remove_if(ids.begin(), ids.end(), [&](const std::string& id) {
      return std::find(excluded.begin(), excluded.end(), id) != excluded.end();
    }), ids.end());
  }

  inline json::object cloneRecordWithModelId(const json::object& row, std::string_view modelId) {
    json::object result = row;
    const std::string value(modelId);
    if (rt::hasOwn(result, "slug")) result["slug"] = value;
    if (rt::hasOwn(result, "id")) result["id"] = value;
    if (!rt::hasOwn(result, "slug") && !rt::hasOwn(result, "id")) {
      if (rt::hasOwn(result, "model")) result["model"] = value;
      else if (rt::hasOwn(result, "name")) result["name"] = value;
      else result["id"] = value;
    }
    return result;
  }

  struct CatalogIds {
    std::vector<std::string> codex;
    std::vector<std::string> claudeCode;
  };

  struct ResolvedAlias {
    AliasDefinition definition;
    std::string model;
  };

  rt::Task<CatalogIds> loadEnabledProviderCatalogIds(
      const std::optional<provider::selection::ProviderSelection>& selection);
  rt::Task<std::optional<ResolvedAlias>> resolveAlias(std::string_view model, std::string_view conversationKey = {});
}

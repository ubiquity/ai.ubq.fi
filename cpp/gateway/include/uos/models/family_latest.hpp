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

  inline bool isLowerAlpha(std::string_view text) {
    if (text.empty()) return false;
    for (const char value : text) if (value < 'a' || value > 'z') return false;
    return true;
  }

  // Anthropic dates stable snapshots with an eight-digit YYYYMMDD component
  // (`claude-opus-4-5-20251101`). Those are dated variants, not stable family
  // versions, so they never match a family id or an Artificial Analysis slug.
  inline bool isDateLikeVersionPart(std::string_view part) {
    if (part.size() != 8) return false;
    for (const char value : part) if (value < '0' || value > '9') return false;
    const auto number = [&](std::size_t offset, std::size_t length) {
      int result = 0;
      for (std::size_t index = 0; index < length; ++index) result = result * 10 + (part[offset + index] - '0');
      return result;
    };
    const int year = number(0, 4), month = number(4, 2), day = number(6, 2);
    return year >= 1900 && year <= 2999 && month >= 1 && month <= 12 && day >= 1 && day <= 31;
  }

  inline bool hasDateLikeVersionPart(const std::vector<std::string>& parts) {
    for (const auto& part : parts) if (isDateLikeVersionPart(part)) return true;
    return false;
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

  struct StableFamilyId {
    std::string provider;  // "claude_code" or "codex"
    std::string family;    // "opus", "fable", "sonnet", "astra", "sol", "terra", ...
    std::string key;       // "claude_code:opus" or "codex:astra"
    std::string model;     // trimmed concrete id
    std::vector<std::string> components;  // version components verbatim
    std::vector<std::string> version;     // numeric comparison form
  };

  // Strict subscription family id:
  //   claude_code: claude-<alpha family>-<numeric components with '-' or '.')
  //   codex:       gpt-<numeric components with '-' or '.'>-<alpha family>
  // Trailing tags (`-preview`, `-beta`, `-pro`, effort suffixes), non-numeric
  // versions and dated variants (`-20251101`) never match. Every numeric
  // component is preserved in `components` for exact ranking-key conversion.
  inline std::optional<StableFamilyId> parseStableFamilyId(std::string_view modelId, bool allow_dots = true) {
    const std::string model = rt::trim(modelId);
    if (model.starts_with("claude-")) {
      const std::string_view rest = std::string_view(model).substr(7);
      const auto separator = rest.find('-');
      if (separator == std::string_view::npos) return std::nullopt;
      const std::string_view family = rest.substr(0, separator);
      if (!isLowerAlpha(family)) return std::nullopt;
      const std::string_view versionText = rest.substr(separator + 1);
      auto components = exactNumericComponents(versionText, allow_dots);
      if (!components || components->empty() || hasDateLikeVersionPart(*components)) return std::nullopt;
      auto version = parseNumericVersion(versionText);
      if (!version) return std::nullopt;
      return StableFamilyId{"claude_code", std::string(family), "claude_code:" + std::string(family), model,
                            std::move(*components), std::move(*version)};
    }
    if (model.starts_with("gpt-")) {
      const std::string_view rest = std::string_view(model).substr(4);
      const auto separator = rest.rfind('-');
      if (separator == std::string_view::npos) return std::nullopt;
      const std::string_view family = rest.substr(separator + 1);
      if (!isLowerAlpha(family)) return std::nullopt;
      const std::string_view versionText = rest.substr(0, separator);
      auto components = exactNumericComponents(versionText, allow_dots);
      if (!components || components->empty() || hasDateLikeVersionPart(*components)) return std::nullopt;
      auto version = parseNumericVersion(versionText);
      if (!version) return std::nullopt;
      return StableFamilyId{"codex", std::string(family), "codex:" + std::string(family), model,
                            std::move(*components), std::move(*version)};
    }
    return std::nullopt;
  }

  // Only an exact numeric builtin-family id is eligible. Trailing tags such as
  // `-preview`, `-beta`, `-pro`, dated variants or other families never match.
  inline std::optional<VersionMatch> matchStableFamily(std::string_view provider, std::string_view modelId) {
    if (provider != "claude_code" && provider != "codex") return std::nullopt;
    const auto parsed = parseStableFamilyId(modelId, true);
    if (!parsed || parsed->provider != provider) return std::nullopt;
    std::optional<Family> family;
    if (parsed->key == "claude_code:opus") family = Family::claude_opus;
    else if (parsed->key == "claude_code:fable") family = Family::claude_fable;
    else if (parsed->key == "codex:astra") family = Family::gpt_astra;
    else if (parsed->key == "codex:sol") family = Family::gpt_sol;
    if (!family) return std::nullopt;
    return VersionMatch{*family, parsed->provider, parsed->version, parsed->model};
  }

  // Canonical concrete gateway id for every strict stable subscription family.
  // `allow_dots` accepts gateway model ids such as `gpt-6.10-astra`; Artificial
  // Analysis slugs only allow dash-separated numeric components.
  inline std::optional<std::string> canonicalGatewayModelId(std::string_view modelId, bool allow_dots) {
    const std::string model = rt::trim(modelId);
    const auto parsed = parseStableFamilyId(model, allow_dots);
    if (!parsed) return std::nullopt;
    if (parsed->provider == "claude_code") return "claude-" + parsed->family + "-" + rt::join(parsed->components, "-");
    return "gpt-" + rt::join(parsed->components, ".") + "-" + parsed->family;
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
    const auto parsed = parseStableFamilyId(model, true);
    if (!parsed) return std::nullopt;
    if (parsed->provider == "claude_code") return "claude-" + parsed->family + "-" + rt::join(parsed->components, "-");
    return "gpt-" + rt::join(parsed->components, "-") + "-" + parsed->family;
  }

  inline std::optional<std::string> latestStable(Family family, const std::vector<std::string>& modelIds) {
    const auto provider = providerForFamily(family);
    std::optional<VersionMatch> best;
    for (const auto& model : modelIds) {
      auto parsed = matchStableFamily(provider, model);
      if (!parsed || parsed->family != family) continue;
      const int compared = best ? compareVersions(parsed->version, best->version) : 1;
      if (!best || compared > 0 || (compared == 0 && parsed->model < best->model)) best = std::move(parsed);
    }
    if (!best) return std::nullopt;
    return best->model;
  }

  // Catalog visibility approval is exact: the alias row appears only when the
  // alias's own id is named in the non-empty admin whitelist. Synthetic
  // resolution no longer requires the resolved concrete version to be listed.
  inline bool isExactWhitelistApproved(
      const std::optional<models::codex_models_whitelist::CodexModelsWhitelist>& whitelist,
      std::string_view modelId) {
    if (!whitelist || whitelist->model_ids.empty()) return false;
    return std::find(whitelist->model_ids.begin(), whitelist->model_ids.end(), std::string(modelId)) !=
           whitelist->model_ids.end();
  }

  inline bool isAliasCatalogVisible(
      const std::optional<models::codex_models_whitelist::CodexModelsWhitelist>& whitelist,
      std::string_view aliasId) {
    return isExactWhitelistApproved(whitelist, aliasId);
  }

  // Codex may normalize a hide+supported_in_api row so direct exact requests
  // keep working. Alias resolution must still exclude every hidden candidate.
  inline bool isHiddenCodexRecord(const json::object& row) {
    const auto visibility = rt::getString(row, "visibility");
    return visibility && rt::toLowerCase(rt::trim(*visibility)) == "hide";
  }

  inline bool isEligiblePinnedModel(
      std::string_view provider, Family family, std::string_view modelId,
      const std::vector<std::string>& visibleModelIds) {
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

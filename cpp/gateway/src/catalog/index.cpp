#include "uos/catalog/index.hpp"
#include "uos/catalog/models.hpp"
#include "uos/catalog/store.hpp"
#include "uos/catalog/types.hpp"
#include "uos/codex/auth.hpp"
#include "uos/deepseek/waterfall.hpp"
#include "uos/synthetic/orchestrator_catalog.hpp"
#include "uos/synthetic/worker.hpp"
#include "uos/http.hpp"
#include "uos/kv.hpp"
#include "uos/models/codex_models_fetch.hpp"
#include "uos/models/codex_models_whitelist.hpp"
#include "uos/models/family_latest.hpp"
#include "uos/models/openrouter_models.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/provider/metered.hpp"
#include "uos/provider/openrouter.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus.hpp"
#include "uos/provider/venice.hpp"
#include "uos/request_policy.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/console.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/string.hpp"
#include "uos/utils.hpp"
#include <algorithm>
#include <cstdint>
#include <span>
#include <tuple>
#include <utility>

namespace uos::catalog::index {
namespace {
  namespace whitelist = ::uos::models::codex_models_whitelist;
  namespace selection = provider::selection;
  namespace fetch = ::uos::models::codex_models_fetch;
  namespace venice = provider::venice;
  using Selection = std::optional<selection::ProviderSelection>;
  using Claude = std::optional<provider::claude_code_models::ClaudeCodeModelsSnapshot>;
  using Venice = std::shared_ptr<const venice::ModelsSnapshot>;
  using Paid = std::tuple<std::optional<provider::metered::MeteredModelsSnapshot>, std::optional<provider::surplus::SurplusModelsSnapshot>>;
  using store::Catalog;
  std::string catalogBodyEtag(std::string_view body) {
    // Both the decoded stored body and the serializer supply UTF-8.
    const std::span bytes(reinterpret_cast<const std::uint8_t*>(body.data()), body.size());
    const auto digest = rt::crypto::subtle::digest("SHA-256", bytes);
    return "\"uos-catalog-" + utils::encodeHex(digest).substr(0, 32) + "\"";
  }
  rt::Task<Claude> enabledClaudeCatalog(Selection selected, bool cachedOnly = false) {
    if (!selection::isProviderEnabled("claude_code", selected)) co_return std::nullopt;
    if (cachedOnly) { auto task = provider::claude_code_models::cachedClaudeCodeModels(); co_return co_await std::move(task); }
    auto resultTask = provider::claude_code_models::fetchClaudeCodeModels(); auto result = co_await std::move(resultTask); co_return result;
  }
  rt::Task<Venice> enabledVeniceCatalog(bool enabled, bool cachedOnly = false) {
    if (!enabled || !venice::configured()) co_return nullptr;
    if (cachedOnly) co_return venice::cachedTextModels();
    co_return co_await venice::fetchTextModels();
  }
  rt::Task<Paid> enabledPaidCatalogSources(Selection selected, bool force = false, bool cachedOnly = false) {
    const bool openlux = selection::isProviderEnabled("openlux", selected), surplus = selection::isProviderEnabled("surplus", selected);
    provider::metered::FetchMeteredModelsOptions mo; mo.force = force; mo.cachedOnly = !force;
    provider::surplus::FetchSurplusModelsOptions so; so.force = force; so.cachedOnly = !force;
    rt::Promise<std::optional<provider::metered::MeteredModelsSnapshot>> m = openlux ? rt::Promise(provider::metered::fetchMeteredModels(mo)) : rt::Promise<std::optional<provider::metered::MeteredModelsSnapshot>>::resolve(std::nullopt);
    rt::Promise<std::optional<provider::surplus::SurplusModelsSnapshot>> s = surplus ? rt::Promise(provider::surplus::fetchSurplusModels(so)) : rt::Promise<std::optional<provider::surplus::SurplusModelsSnapshot>>::resolve(std::nullopt);
    auto cached = co_await rt::all(m, s).wait();
    if (force || cachedOnly) co_return cached;
    auto cm = std::get<0>(cached); auto cs = std::get<1>(cached);
    auto m2 = openlux && !cm ? rt::Promise(provider::metered::fetchMeteredModels()) : rt::Promise<std::optional<provider::metered::MeteredModelsSnapshot>>::resolve(cm);
    auto s2 = surplus && !cs ? rt::Promise(provider::surplus::fetchSurplusModels()) : rt::Promise<std::optional<provider::surplus::SurplusModelsSnapshot>>::resolve(cs);
    auto resultTask = rt::all(m2, s2).wait(); auto result = co_await std::move(resultTask); co_return result;
  }
  void appendFamilyLatestCodexRows(json::array& rows, const Selection& selected,
                                   const std::optional<whitelist::CodexModelsWhitelist>& wl,
                                   const std::vector<std::string>& codexIds, const std::vector<std::string>& claudeIds) {
    if (!selection::isProviderEnabled("ubiquity", selected)) return;
    const auto contains = [&](std::string_view id) {
      return std::any_of(rows.begin(), rows.end(), [&](const auto& row) {
        return row.is_object() && std::string_view(::uos::models::family_latest::modelIdFromRecord(row.as_object())) == id;
      });
    };
    for (const auto& definition : ::uos::models::family_latest::ALIASES) {
      if (!selection::isProviderEnabled(definition.provider, selected)) continue;
      const auto& ids = definition.provider == "codex" ? codexIds : claudeIds;
      const auto target = ::uos::models::family_latest::latestStable(definition.family, ids);
      if (!target || !::uos::models::family_latest::isAliasCatalogVisible(wl, definition.id) || contains(definition.id)) continue;
      const auto exact = std::find_if(rows.begin(), rows.end(), [&](const auto& row) {
        return row.is_object() && !::uos::models::family_latest::isHiddenCodexRecord(row.as_object()) &&
               ::uos::models::family_latest::modelIdFromRecord(row.as_object()) == *target;
      });
      if (exact == rows.end() || !exact->is_object()) continue;
      rows.push_back(::uos::models::family_latest::cloneRecordWithModelId(exact->as_object(), definition.id));
    }
  }
  json::array paidModels(const Paid& paid) {
    json::array rows;
    if (const auto& m = std::get<0>(paid)) for (const auto& model : m->models) rows.push_back(json::value_from(model));
    if (const auto& s = std::get<1>(paid)) for (const auto& model : s->models) rows.push_back(json::value_from(model));
    auto unique = models::uniqueResponsesModels(rows);
    const auto first = std::remove_if(unique.begin(), unique.end(), [](const auto& row) {
      return venice::isVeniceModel(rt::getString(row, "id").value_or(""));
    });
    unique.erase(first, unique.end());
    return unique;
  }
  template <class Body>
  rt::Response bodyResponse(Body&& body, const rt::Request& req, rt::Headers headers, std::string etag) {
    headers.set("ETag", etag);
    rt::ResponseInit init; init.status = models::etagMatches(req.headers().get("If-None-Match"), etag) ? 304 : 200; init.headers = headers;
    return rt::Response(init.status == 304 ? rt::BodyInit(nullptr) : rt::BodyInit(std::forward<Body>(body)), init);
  }
  rt::Task<std::string> buildCatalogBody(Catalog catalog, bool cachedOnly) {
    if (!cachedOnly) ::uos::models::openrouter_models::warmOpenRouterModels();
    auto selected = co_await selection::loadProviderSelectionCached();
    if (!cachedOnly) { try { (void)co_await codex::auth::getAuthPoolEntry(); } catch (...) {} }
    bool gemini = false;
    if (selection::isProviderEnabled("gemini", selected)) {
      if (cachedOnly) gemini = provider::gemini::geminiSubscriptionConfigured();
      else { auto ready = provider::gemini::geminiSubscriptionReady(); gemini = co_await std::move(ready); }
    }
    const bool orchestrator = co_await synthetic::orchestrator::catalogEnabled(selected);
    const bool codex = selection::isProviderEnabled("codex", selected),
      deepseek = selection::isProviderEnabled("deepseek", selected), waterfall = deepseek::waterfall::deepSeekWaterfallCatalogEnabled(selected), lithos = selection::isProviderEnabled("lithos", selected),
      cerebras = selection::isProviderEnabled("cerebras", selected), openrouter = selection::isProviderEnabled("openrouter", selected) && provider::openrouter::readOpenRouterApiKey().has_value();
    auto kvp = kv::getKv(); auto database = co_await kvp.wait();
    auto wl = co_await whitelist::loadCodexModelsWhitelist(database);
    rt::Promise<Paid> paidTask(enabledPaidCatalogSources(selected, false, cachedOnly)); rt::Promise<Claude> claudeTask(enabledClaudeCatalog(selected, cachedOnly));
    rt::Promise<Venice> veniceTask(enabledVeniceCatalog(selection::isProviderEnabled(venice::PROVIDER_ID, selected), cachedOnly));
    auto catalogs = co_await rt::all(paidTask, claudeTask, veniceTask).wait();
    const auto& paid = std::get<0>(catalogs); const auto& claude = std::get<1>(catalogs);
    const auto& discovered = std::get<2>(catalogs);
    if (!cachedOnly) {
      const auto now = rt::dateNow();
      if (const auto& m = std::get<0>(paid); m && now - m->updated_at_ms >= provider::metered::METERED_MODELS_CACHE_TTL_MS) rt::spawn(provider::metered::fetchMeteredModels(), rt::ignoreRejection);
      if (const auto& s = std::get<1>(paid); s && now - s->updated_at_ms >= provider::surplus::SURPLUS_MODELS_CACHE_TTL_MS) rt::spawn(provider::surplus::fetchSurplusModels(), rt::ignoreRejection);
    }
    auto paidRows = paidModels(paid);
    if ((!wl || wl->model_ids.empty()) && paidRows.empty() && (!claude || claude->models.empty()) && !gemini && !deepseek && !waterfall && !orchestrator && !lithos && !cerebras && !openrouter &&
        codex && (!discovered || discovered->models.empty())) {
      const auto& storedRows = catalog->parsed.at("models").as_array();
      const bool reserved = std::any_of(storedRows.begin(), storedRows.end(), [](const auto& row) {
        const auto id = request_policy::modelIdFromSnapshotRecord(row.as_object());
        return id && venice::isVeniceModel(*id);
      });
      if (!reserved) co_return catalog->body;
    }
    json::value parsed(catalog->parsed);
    auto& rows = parsed.as_object().at("models").as_array();
    if (!codex) rows.clear();
    if (!paidRows.empty()) {
      auto seen = models::catalogModelIds(rows);
      auto full = co_await fetch::loadFullCodexModelsSnapshot();
      auto records = models::codexSnapshotRecords(full);
      for (const auto& model : paidRows) {
        const auto id = std::string(rt::getString(model, "id").value_or(""));
        if (seen.has(id)) continue;
        rows.push_back(models::meteredCodexModelRecord(model.as_object(), records.get(id))); seen.add(id);
      }
    }
    if (claude && !claude->models.empty()) rows = models::withClaudeCodeModels(std::move(rows), claude->models);
    if (gemini) rows = models::withGeminiModels(std::move(rows));
    if (deepseek) rows = models::withDeepSeekOfficialModels(std::move(rows));
    if (waterfall) rows = models::withDeepSeekWaterfallModel(std::move(rows));
    if (orchestrator) { co_await synthetic::orchestrator::resolveAdvertisedCatalogContract(selected, claude); rows = models::withOrchestratorModel(std::move(rows)); }
    if (synthetic::worker::catalogEnabled(selected, orchestrator, waterfall)) rows = models::withWorkerModel(std::move(rows), orchestrator, waterfall);
    if (lithos) rows = models::withLithosModels(std::move(rows));
    if (cerebras) rows = models::withCerebrasModels(std::move(rows));
    if (openrouter) rows = models::withOpenRouterModels(std::move(rows));
    rows = models::withVeniceModels(std::move(rows), discovered);
    std::vector<std::string> codexFamilyIds;
    if (codex) codexFamilyIds = ::uos::models::family_latest::snapshotModelIds(catalog->parsed);
    std::vector<std::string> claudeFamilyIds;
    if (claude) for (const auto& model : claude->models) claudeFamilyIds.push_back(model.id);
    appendFamilyLatestCodexRows(rows, selected, wl, codexFamilyIds, claudeFamilyIds);
    if (wl && !wl->model_ids.empty()) rows = whitelist::filterWhitelistedCatalogModels(rows, wl);
    co_return rt::jsonStringify(parsed);
  }
  rt::Task<rt::Response> catalogResponse(Catalog catalog, rt::Request req, std::string cacheState) {
    auto bodyTask = buildCatalogBody(catalog, /*cachedOnly=*/false);
    std::string body = co_await std::move(bodyTask);
    rt::Headers headers{{"Content-Type", catalog->metadata.content_type}, {"Cache-Control", "private, no-cache"}, {"x-uos-upstream", "chatgpt_codex"}, {"x-uos-cache", cacheState}};
    const auto etag = catalogBodyEtag(body);
    co_return bodyResponse(std::move(body), req, std::move(headers), etag);
  }
  rt::Task<std::optional<rt::Response>> meteredCatalogResponse(Selection selected) {
    ::uos::models::openrouter_models::warmOpenRouterModels();
    try { (void)co_await codex::auth::getAuthPoolEntry(); } catch (...) {}
    rt::Promise<Paid> paidTask(enabledPaidCatalogSources(selected, true)); rt::Promise<Claude> claudeTask(enabledClaudeCatalog(selected));
    rt::Promise<Venice> veniceTask(enabledVeniceCatalog(selection::isProviderEnabled(venice::PROVIDER_ID, selected)));
    auto catalogs = co_await rt::all(paidTask, claudeTask, veniceTask).wait();
    auto paid = paidModels(std::get<0>(catalogs)); const auto& claude = std::get<1>(catalogs);
    const auto& discovered = std::get<2>(catalogs);
    bool gemini = false;
    if (selection::isProviderEnabled("gemini", selected)) {
      auto ready = provider::gemini::geminiSubscriptionReady();
      gemini = co_await std::move(ready);
    }
    const bool orchestrator = co_await synthetic::orchestrator::catalogEnabled(selected);
    const bool deepseek = selection::isProviderEnabled("deepseek", selected),
      lithos = selection::isProviderEnabled("lithos", selected), cerebras = selection::isProviderEnabled("cerebras", selected), openrouter = selection::isProviderEnabled("openrouter", selected),
      waterfall = deepseek::waterfall::deepSeekWaterfallCatalogEnabled(selected);
    const std::vector<provider::claude_code_models::ClaudeCodeModel> empty;
    auto configured = models::claudeCodeCodexModels(claude ? claude->models : empty);
    if (waterfall) configured = models::withDeepSeekWaterfallModel(std::move(configured));
    if (orchestrator) { co_await synthetic::orchestrator::resolveAdvertisedCatalogContract(selected, claude); configured = models::withOrchestratorModel(std::move(configured)); }
    if (synthetic::worker::catalogEnabled(selected, orchestrator, waterfall)) configured = models::withWorkerModel(std::move(configured), orchestrator, waterfall);
    if (gemini) configured = models::withGeminiModels(std::move(configured));
    auto append = [&](const json::array& more) { for (const auto& row : more) configured.push_back(row); };
    if (deepseek) append(models::deepSeekOfficialCodexModels());
    if (lithos) append(models::lithosCodexModels());
    if (cerebras) append(models::cerebrasCodexModels());
    if (openrouter && provider::openrouter::readOpenRouterApiKey()) append(models::openRouterCodexModels());
    if (paid.empty() && configured.empty() && (!discovered || discovered->models.empty())) co_return std::nullopt;
    auto full = co_await fetch::loadFullCodexModelsSnapshot(); auto records = models::codexSnapshotRecords(full);
    auto rows = models::claudeCodeCodexModels(claude ? claude->models : empty);
    for (const auto& model : paid) rows.push_back(models::meteredCodexModelRecord(model.as_object(), records.get(rt::getString(model, "id").value_or(""))));
    if (deepseek) rows = models::withDeepSeekOfficialModels(std::move(rows));
    if (waterfall) rows = models::withDeepSeekWaterfallModel(std::move(rows));
    if (orchestrator) rows = models::withOrchestratorModel(std::move(rows));
    if (gemini) rows = models::withGeminiModels(std::move(rows));
    if (synthetic::worker::catalogEnabled(selected, orchestrator, waterfall)) rows = models::withWorkerModel(std::move(rows), orchestrator, waterfall);
    if (lithos) rows = models::withLithosModels(std::move(rows));
    if (cerebras) rows = models::withCerebrasModels(std::move(rows));
    if (openrouter) rows = models::withOpenRouterModels(std::move(rows));
    rows = models::withVeniceModels(std::move(rows), discovered);
    json::array unique; rt::OrderedSet<std::string> seen;
    for (const auto& row : rows) { const auto id = std::string(rt::getString(row, "slug").value_or("")); if (!seen.has(id)) { seen.add(id); unique.push_back(row); } }
    auto kvp = kv::getKv(); auto database = co_await kvp.wait();
    std::optional<whitelist::CodexModelsWhitelist> wl; if (database) wl = co_await whitelist::loadCodexModelsWhitelist(database);
    std::vector<std::string> claudeFamilyIds;
    if (claude) for (const auto& model : claude->models) claudeFamilyIds.push_back(model.id);
    appendFamilyLatestCodexRows(unique, selected, wl, {}, claudeFamilyIds);
    rt::ResponseInit init; init.status = 200; init.headers = rt::Headers{{"Content-Type", "application/json"}, {"Cache-Control", "private, no-cache"}, {"x-uos-upstream", "metered"}};
    json::object payload{{"models", whitelist::filterWhitelistedCatalogModels(unique, wl)}};
    co_return rt::Response(rt::jsonStringify(payload), init);
  }
  rt::Task<rt::Response> meteredCatalogOrError(std::string message) {
    auto selected = co_await selection::loadProviderSelectionCached(); auto responseTask = meteredCatalogResponse(selected); auto response = co_await std::move(responseTask);
    co_return response.value_or(http::openaiError(502, message, "codex_catalog_unavailable"));
  }
  rt::Task<void> recordCatalogDegradation(std::string version, CodexCatalogDependencies dependencies) {
    try { if (dependencies.recordSentinelDegradation) { auto task = dependencies.recordSentinelDegradation(dependencies.now ? dependencies.now() : rt::dateNow()); rt::Promise<bool> promise(std::move(task)); co_await promise.wait(); } else co_await rt::microtask(); }
    catch (...) { rt::console::error("[ai.ubq.fi] Sentinel catalog degradation record failed for " + version + ":", std::current_exception()); }
  }
  struct CodexCatalogRefreshContext {
    std::shared_ptr<rt::Kv> kv;
    rt::Request req{"http://localhost/"};
    std::string version;
    std::string authGeneration;
    Catalog cached;
    double nowMs;
    store::RefreshLeaseHeartbeat heartbeat;
    CodexCatalogDependencies dependencies;
    bool forceSnapshot = false;
    bool providerDegradationObserved = false;
    bool providerDegradationRecorded = false;
  };
  using Context = std::shared_ptr<CodexCatalogRefreshContext>;
  rt::Task<void> recordObservedProviderDegradation(Context c) {
    if (!c->providerDegradationObserved || c->providerDegradationRecorded) co_return;
    c->providerDegradationRecorded = true;
    auto task = recordCatalogDegradation(c->version, c->dependencies); co_await std::move(task);
  }
  rt::Task<rt::Response> rotatedCatalogResponse(std::shared_ptr<rt::Kv> database, rt::Request req, std::string version) {
    Catalog replacement; try { replacement = co_await store::loadCurrentGenerationCatalog(*database, version); } catch (...) {}
    if (replacement) { auto resultTask = catalogResponse(replacement, req, "rotated"); auto result = co_await std::move(resultTask); co_return result; }
    co_return http::openaiError(502, "Codex authentication changed during catalog refresh", "codex_catalog_unavailable");
  }
  rt::Task<rt::Response> staleOrRotatedOrUnavailable(Context c, std::string message) {
    bool current = false; if (c->cached) current = co_await store::authGenerationIsCurrent(*c->kv, c->authGeneration);
    if (c->cached && current) { auto resultTask = catalogResponse(c->cached, c->req, "stale"); auto result = co_await std::move(resultTask); co_return result; }
    Catalog replacement; try { replacement = co_await store::loadCurrentGenerationCatalog(*c->kv, c->version); } catch (...) {}
    if (replacement) { auto resultTask = catalogResponse(replacement, c->req, "rotated"); auto result = co_await std::move(resultTask); co_return result; }
    auto resultTask = meteredCatalogOrError(message); auto result = co_await std::move(resultTask); co_return result;
  }
  rt::Task<rt::Response> revalidateCachedCatalog(Context c, std::optional<std::string> sourceBody) {
    bool current = false; if (!c->heartbeat.lost()) current = co_await store::authGenerationIsCurrent(*c->kv, c->authGeneration);
    if (!current) { auto resultTask = rotatedCatalogResponse(c->kv, c->req, c->version); auto result = co_await std::move(resultTask); co_return result; }
    if (!sourceBody) { auto resultTask = staleOrRotatedOrUnavailable(c, "Codex catalog source body is unavailable for revalidation"); auto result = co_await std::move(resultTask); co_return result; }
    const auto& cached = c->cached;
    store::StoreCodexCatalogInput input{.clientVersion = c->version, .authGeneration = c->authGeneration, .body = std::move(*sourceBody), .etag = cached->metadata.etag, .contentType = cached->metadata.content_type, .fetchedAtMs = c->nowMs};
    auto pending = store::storeCodexCatalog(*c->kv, std::move(input)); auto stored = co_await std::move(pending);
    bool stillCurrent = false; if (stored) stillCurrent = co_await store::authGenerationIsCurrent(*c->kv, c->authGeneration);
    if (!stillCurrent) { auto resultTask = rotatedCatalogResponse(c->kv, c->req, c->version); auto result = co_await std::move(resultTask); co_return result; }
    if (c->forceSnapshot && cached) {
      try { auto updateTask = models::maybeUpdateNormalizedSnapshot(*c->kv, c->version, c->authGeneration, json::object(cached->parsed), c->nowMs, true); co_await std::move(updateTask); }
      catch (...) { rt::console::error("[ai.ubq.fi] Codex normalized snapshot force update failed for " + c->version + ":", std::current_exception()); }
    }
    auto refreshed = co_await store::loadCatalog(*c->kv, c->version, c->authGeneration, c->nowMs);
    auto resultTask = catalogResponse(refreshed ? refreshed : cached, c->req, "revalidated"); auto result = co_await std::move(resultTask); co_return result;
  }
  rt::Task<rt::Response> storeRefreshedCatalog(Context c, std::string body, json::object parsed, std::optional<std::string> contentType, std::optional<std::string> etag) {
    bool current = false; if (!c->heartbeat.lost()) current = co_await store::authGenerationIsCurrent(*c->kv, c->authGeneration);
    if (!current) { auto resultTask = rotatedCatalogResponse(c->kv, c->req, c->version); auto result = co_await std::move(resultTask); co_return result; }
    store::StoreCodexCatalogInput input{.clientVersion = c->version, .authGeneration = c->authGeneration, .body = std::move(body), .etag = etag, .contentType = contentType, .fetchedAtMs = c->nowMs};
    auto task = store::storeCodexCatalog(*c->kv, std::move(input)); auto stored = co_await std::move(task);
    if (!stored) { auto resultTask = staleOrRotatedOrUnavailable(c, "Codex model catalog could not be cached"); auto result = co_await std::move(resultTask); co_return result; }
    try { auto updateTask = models::maybeUpdateNormalizedSnapshot(*c->kv, c->version, c->authGeneration, std::move(parsed), c->nowMs, c->forceSnapshot); co_await std::move(updateTask); }
    catch (...) { rt::console::error("[ai.ubq.fi] Codex normalized snapshot update failed for " + c->version + ":", std::current_exception()); }
    current = co_await store::authGenerationIsCurrent(*c->kv, c->authGeneration);
    if (!current) { auto resultTask = rotatedCatalogResponse(c->kv, c->req, c->version); auto result = co_await std::move(resultTask); co_return result; }
    auto storedCatalog = co_await store::loadCatalog(*c->kv, c->version, c->authGeneration, c->nowMs);
    if (storedCatalog) { auto resultTask = catalogResponse(storedCatalog, c->req, "miss"); auto result = co_await std::move(resultTask); co_return result; }
    auto resultTask = meteredCatalogOrError("Codex model catalog could not be read after caching"); auto result = co_await std::move(resultTask); co_return result;
  }
  rt::Task<rt::Response> refreshCodexCatalog(Context c) {
    fetch::FetchCodexModelsOptions options; options.clientVersion = c->version;
    std::optional<std::string> sourceBody;
    if (c->cached) {
      try {
        auto reading = store::loadCatalogSource(*c->kv, c->cached);
        sourceBody = co_await std::move(reading);
      } catch (...) {
        rt::console::error("[ai.ubq.fi] Codex catalog source read failed for " + c->version + ":", std::current_exception());
      }
      if (sourceBody) options.ifNoneMatch = c->cached->metadata.etag;
    }
    options.onProviderTransportFailure = [c] { c->providerDegradationObserved = true; };
    auto task = fetch::fetchCodexModels(options); auto upstream = co_await std::move(task);
    if (upstream.status() >= 500 && upstream.status() <= 599) c->providerDegradationObserved = true;
    co_await recordObservedProviderDegradation(c);
    if (upstream.status() == 304 && c->cached) { auto resultTask = revalidateCachedCatalog(c, std::move(sourceBody)); auto result = co_await std::move(resultTask); co_return result; }
    sourceBody.reset();
    auto contentType = upstream.headers().get("Content-Type");
    std::string body; bool readFailed = false;
    try { body = co_await upstream.text(); } catch (...) { readFailed = true; rt::console::error("[ai.ubq.fi] Codex catalog response read failed for " + c->version + ":", std::current_exception()); }
    if (readFailed) { c->providerDegradationObserved = true; co_await recordObservedProviderDegradation(c); }
    auto parsed = contentType && rt::includes(rt::toLowerCase(*contentType), "application/json") ? store::parseCatalogBody(body) : std::nullopt;
    if (!upstream.ok() || !parsed) {
      rt::console::error("[ai.ubq.fi] Codex catalog refresh failed for " + c->version + ": upstream " + rt::numberToString(upstream.status()) + " " + rt::slice(body, 0, 240));
      auto resultTask = staleOrRotatedOrUnavailable(c, "Codex upstream did not return a valid model catalog"); auto result = co_await std::move(resultTask); co_return result;
    }
    auto resultTask = storeRefreshedCatalog(c, std::move(body), std::move(*parsed), contentType, upstream.headers().get("ETag")); auto result = co_await std::move(resultTask); co_return result;
  }
  rt::Task<rt::Response> recoverFailedCatalogRefresh(Context c) {
    bool current = false; try { current = co_await store::authGenerationIsCurrent(*c->kv, c->authGeneration); } catch (...) {}
    Catalog recovered;
    if (current) { recovered = c->cached; if (!recovered) try { recovered = co_await store::loadCatalog(*c->kv, c->version, c->authGeneration, rt::dateNow()); } catch (...) {} }
    else try { recovered = co_await store::loadCurrentGenerationCatalog(*c->kv, c->version); } catch (...) {}
    if (!recovered) { auto resultTask = meteredCatalogOrError("Codex upstream model catalog is unavailable"); auto result = co_await std::move(resultTask); co_return result; }
    auto label = !current ? std::string("rotated") : c->cached ? std::string("stale") : std::string("miss");
    auto resultTask = catalogResponse(recovered, c->req, label); auto result = co_await std::move(resultTask); co_return result;
  }
  rt::Task<rt::Response> refreshCodexCatalogWithLease(Context c, std::string leaseOwner) {
    c->heartbeat = store::startRefreshLeaseHeartbeat(*c->kv, c->version, leaseOwner);
    std::optional<rt::Response> response; rt::Reason failure;
    try { auto refreshTask = refreshCodexCatalog(c); response = co_await std::move(refreshTask); }
    catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog refresh failed for " + c->version + ":", std::current_exception()); failure = std::current_exception(); }
    if (failure) {
      try { co_await recordObservedProviderDegradation(c); auto recoveryTask = recoverFailedCatalogRefresh(c); response = co_await std::move(recoveryTask); failure = nullptr; } catch (...) { failure = std::current_exception(); }
    }
    co_await c->heartbeat.stop(); co_await store::releaseRefreshLease(*c->kv, c->version, leaseOwner);
    if (failure) std::rethrow_exception(failure);
    co_return *response;
  }
}
rt::Task<rt::Response> handleCodexCatalogModels(rt::Request req, std::string rawVersion) { return handleCodexCatalogModels(req, std::move(rawVersion), CodexCatalogDependencies{}); }
rt::Task<rt::Response> handleCodexCatalogModels(rt::Request req, std::string rawVersion, CodexCatalogDependencies dependencies) {
  const auto version = rt::trim(rawVersion);
  if (!::uos::models::codex_models::parseCodexClientVersion(version)) {
    http::OpenaiErrorOptions options; options.param = std::optional<std::string>("client_version");
    co_return http::openaiError(400, "client_version must be an exact X.Y.Z version", "invalid_client_version", options);
  }
  auto kvp = kv::getKv(); auto database = co_await kvp.wait();
  if (!database) { auto resultTask = meteredCatalogOrError("Codex model catalog cache is unavailable"); auto result = co_await std::move(resultTask); co_return result; }
  std::string generation; bool failed = false;
  try { generation = co_await store::getAuthGeneration(*database); } catch (...) { failed = true; rt::console::error("[ai.ubq.fi] Codex catalog generation initialization failed:", std::current_exception()); }
  if (failed) { auto resultTask = meteredCatalogOrError("Codex model catalog cache is unavailable"); auto result = co_await std::move(resultTask); co_return result; }
  const auto now = rt::dateNow(); Catalog cached;
  try { cached = co_await store::loadCatalog(*database, version, generation, now); } catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog cache read failed for " + version + ":", std::current_exception()); }
  const auto owner = rt::crypto::randomUUID(); bool acquired = false;
  try { acquired = co_await store::acquireRefreshLease(*database, version, owner, now); } catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog lease acquisition failed for " + version + ":", std::current_exception()); }
  if (!acquired) {
    if (cached) {
      constexpr double warmWaitMs = 2'000;
      const double waitStartedAt = rt::dateNow();
      while (rt::dateNow() - waitStartedAt < warmWaitMs) {
        co_await rt::sleep(50);
        Catalog current;
        try { current = co_await store::loadCatalog(*database, version, generation, rt::dateNow()); } catch (...) {}
        if (current && (current->metadata.fetched_at_ms > cached->metadata.fetched_at_ms || current->metadata.body_generation != cached->metadata.body_generation)) {
          auto resultTask = catalogResponse(current, req, "wait"); auto result = co_await std::move(resultTask); co_return result;
        }
      }
      auto resultTask = catalogResponse(cached, req, "stale"); auto result = co_await std::move(resultTask); co_return result;
    }
    Catalog waited; try { waited = co_await store::waitForColdCatalog(*database, version); } catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog cold-cache wait failed for " + version + ":", std::current_exception()); }
    if (waited) { auto resultTask = catalogResponse(waited, req, "wait"); auto result = co_await std::move(resultTask); co_return result; }
    auto resultTask = meteredCatalogOrError("Codex model catalog refresh is already in progress"); auto result = co_await std::move(resultTask); co_return result;
  }
  auto context = std::make_shared<CodexCatalogRefreshContext>(); context->kv = database; context->req = req; context->version = version; context->authGeneration = generation; context->cached = cached; context->nowMs = now; context->dependencies = dependencies;
  auto resultTask = refreshCodexCatalogWithLease(context, owner); auto result = co_await std::move(resultTask); co_return result;
}
rt::Task<CodexCatalogRefreshResult> refreshCodexCatalogNow(std::string rawVersion, bool forceSnapshot) {
  CodexCatalogRefreshResult result;
  result.client_version = rt::trim(rawVersion);
  if (!::uos::models::codex_models::parseCodexClientVersion(result.client_version)) {
    result.status = "invalid_version";
    co_return result;
  }
  auto kvp = kv::getKv(); auto database = co_await kvp.wait();
  if (!database) { result.status = "unavailable"; co_return result; }
  std::string generation; bool failed = false;
  try { generation = co_await store::getAuthGeneration(*database); }
  catch (...) { failed = true; rt::console::error("[ai.ubq.fi] Codex catalog generation initialization failed:", std::current_exception()); }
  if (failed) { result.status = "unavailable"; co_return result; }
  const auto now = rt::dateNow(); Catalog cached;
  try { cached = co_await store::loadCatalog(*database, result.client_version, generation, now); }
  catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog cache read failed for " + result.client_version + ":", std::current_exception()); }
  const auto owner = rt::crypto::randomUUID(); bool acquired = false;
  try { acquired = co_await store::acquireRefreshLease(*database, result.client_version, owner, now); }
  catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog lease acquisition failed for " + result.client_version + ":", std::current_exception()); }
  if (!acquired) {
    result.status = "busy";
    if (cached) {
      result.fetched_at_ms = cached->metadata.fetched_at_ms;
      if (const auto* rows = rt::getArray(cached->parsed, "models")) result.model_count = static_cast<double>(rows->size());
    }
    co_return result;
  }
  auto context = std::make_shared<CodexCatalogRefreshContext>();
  context->kv = database; context->version = result.client_version; context->authGeneration = generation; context->cached = cached; context->nowMs = now; context->forceSnapshot = forceSnapshot;
  std::optional<rt::Response> response;
  try { auto task = refreshCodexCatalogWithLease(context, owner); response = co_await std::move(task); }
  catch (...) { rt::console::error("[ai.ubq.fi] Forced Codex catalog refresh failed for " + result.client_version + ":", std::current_exception()); }
  Catalog refreshed;
  try { refreshed = co_await store::loadCatalog(*database, result.client_version, generation, rt::dateNow()); }
  catch (...) { rt::console::error("[ai.ubq.fi] Codex catalog cache read after refresh failed for " + result.client_version + ":", std::current_exception()); }
  if (refreshed) {
    result.fetched_at_ms = refreshed->metadata.fetched_at_ms;
    if (const auto* rows = rt::getArray(refreshed->parsed, "models")) result.model_count = static_cast<double>(rows->size());
    result.refreshed = !cached || refreshed->metadata.body_generation != cached->metadata.body_generation;
  }
  const std::string cacheState = response ? response->headers().get("x-uos-cache").value_or("") : "";
  if (cacheState == "stale") result.status = "stale";
  else if (cacheState == "rotated") result.status = "rotated";
  else if (!refreshed) result.status = "unavailable";
  else if (result.refreshed) result.status = "refreshed";
  else result.status = "unchanged";
  co_return result;
}
std::optional<std::string> clientVersionFromRequest(const rt::Request& req) {
  const auto userAgent = req.headers().get("user-agent");
  if (!userAgent || userAgent->empty()) return std::nullopt;
  const std::string trimmed = rt::trim(*userAgent);
  const std::size_t slash = trimmed.find('/');
  if (slash == std::string::npos || slash == 0 || slash + 1 >= trimmed.size()) return std::nullopt;
  const std::string originator = rt::toLowerCase(trimmed.substr(0, slash));
  if (originator.rfind("codex", 0) != 0) return std::nullopt;
  const std::size_t end = trimmed.find_first_of(" \t(", slash + 1);
  std::string version = trimmed.substr(slash + 1, end == std::string::npos ? std::string::npos : end - slash - 1);
  if (const std::size_t suffix = version.find_first_of("-+"); suffix != std::string::npos) version.resize(suffix);
  if (!::uos::models::codex_models::parseCodexClientVersion(version)) return std::nullopt;
  return version;
}
rt::Task<std::optional<std::string>> currentCodexCatalogEtag(std::string rawVersion) {
  const auto version = rt::trim(rawVersion);
  if (!::uos::models::codex_models::parseCodexClientVersion(version)) co_return std::nullopt;
  auto kvp = kv::getKv(); auto database = co_await kvp.wait();
  if (!database) co_return std::nullopt;
  std::string generation;
  try { generation = co_await store::getAuthGeneration(*database); } catch (...) { co_return std::nullopt; }
  Catalog cached;
  try { cached = co_await store::loadCatalog(*database, version, generation, rt::dateNow()); } catch (...) { co_return std::nullopt; }
  if (!cached) co_return std::nullopt;
  auto bodyTask = buildCatalogBody(cached, /*cachedOnly=*/true);
  std::string body = co_await std::move(bodyTask);
  co_return catalogBodyEtag(body);
}
rt::Task<void> attachCodexCatalogEtag(const rt::Request& req, rt::Response& response) {
  response.headers().delete_("x-models-etag");
  const std::optional<std::string> version = clientVersionFromRequest(req);
  if (!version) co_return;
  try {
    auto task = currentCodexCatalogEtag(*version);
    const std::optional<std::string> etag = co_await std::move(task);
    if (etag) response.headers().set("X-Models-Etag", *etag);
  } catch (...) {
  }
  co_return;
}
std::optional<std::string> getCatalogClientVersion(const rt::Request& req) {
  auto values = rt::URL(req.url()).searchParams().getAll("client_version");
  if (values.size() == 1) return values[0];
  if (values.empty()) return std::nullopt;
  return "";
}
}

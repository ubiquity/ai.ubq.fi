/**
 * The owner-only Claude subscription hop. Only current exact-model full-pool
 * proof can authorize paid continuation. Transient and configuration errors
 * remain the original subscription failure, not invented capacity exhaustion.
 */
#include "uos/paid_fallback/claude_code_route.hpp"
#include "uos/api_key_policy.hpp"
#include "uos/defaults.hpp"
#include "uos/http.hpp"
#include "uos/kv.hpp"
#include "uos/paid_fallback/health.hpp"
#include "uos/provider/claude_code.hpp"
#include "uos/provider/claude_code_access.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/claude_code_quota.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/surplus_claude_request.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/subscription/claude_code.hpp"
#include "uos/upstream_wire.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_set>
#include <vector>

namespace uos::paid_fallback::claude_code_route {
  namespace {
    namespace telemetry = openai_telemetry;
    namespace claude = provider::claude_code;
    namespace accounts = provider::claude_code_accounts;
    namespace models = provider::claude_code_models;
    namespace quota = provider::claude_code_quota;
    namespace access = provider::claude_code_access;
    namespace claude_subscription = subscription::claude_code;
    std::string healthEventByClassification(const std::string& kind) {
      if (kind == "ok") return "success";
      if (kind == "durable_exhaustion") return "quota_exhausted";
      if (kind == "auth_invalid") return "auth_invalid";
      // The transport worked; a rejected request leaves the route reachable.
      if (kind == "request_rejected") return "reachable";
      return "upstream_error";
    }
    telemetry::RoutedResponsesUpstream routedClaudeResponse(rt::Response response, bool gatewayResponse = false) {
      if (gatewayResponse) response.headers().set("x-uos-upstream", "claude_code");
      return {.response = response, .provider = "claude_code", .paidFallback = std::nullopt, .gatewayResponse = gatewayResponse, .fallbackReason = std::nullopt};
    }

    void setRetryAfter(rt::Headers& headers, std::optional<double> retryAtMs) {
      if (retryAtMs && !headers.get("Retry-After"))
        headers.set("Retry-After", rt::numberToString(std::max(1.0, std::ceil((*retryAtMs - rt::dateNow()) / 1000.0))));
    }

    telemetry::RoutedResponsesUpstream claudeQuotaUnavailable(std::optional<double> retryAtMs) {
      rt::Headers headers;
      setRetryAfter(headers, retryAtMs);
      return routedClaudeResponse(http::openaiError(429, "The Claude subscription has no capacity for this model.",
                                                    "claude_code_quota_exhausted",
                                                    {.type = "rate_limit_error", .headers = std::move(headers)}),
                                  true);
    }
    const json::value* requestedEffort(const json::object& body) {
      const auto* reasoning = rt::get(body, "reasoning");
      return utils::isRecord(reasoning) ? rt::get(*reasoning, "effort") : nullptr;
    }
    struct NativeCapabilities {
      bool supportsNativeDisabledThinking = false;
      std::vector<std::string> nativeReasoningEfforts;

      bool supportsEffort(std::string_view effort) const {
        if (effort == "none") return supportsNativeDisabledThinking;
        return std::find(nativeReasoningEfforts.begin(), nativeReasoningEfforts.end(), effort) != nativeReasoningEfforts.end();
      }
    };
    rt::Task<NativeCapabilities> nativeCapabilities(std::shared_ptr<rt::Kv> store, accounts::ClaudeCodeAccountBinding account,
      SubscriptionOptions options) {
      models::CatalogOptions catalogOptions;
      catalogOptions.kv = store;
      catalogOptions.env = options.env;
      catalogOptions.accountBinding = account;
      catalogOptions.expectedBinding = models::CatalogOptions::ExpectedBinding{
        {account.credential.kind, account.credential.secret}, account.workspace ? std::optional<std::string>(account.workspace->id) : std::nullopt};
      rt::Promise<std::optional<models::ClaudeCodeModelsSnapshot>> loading(models::fetchClaudeCodeModels(catalogOptions));
      const auto snapshot = co_await loading.wait();
      if (snapshot && snapshot->stale != true) for (const auto& model : snapshot->models) if (model.id == options.model)
        co_return NativeCapabilities{model.supports_disabled_thinking == true, model.supported_reasoning_levels.value_or(std::vector<std::string>{})};
      co_return NativeCapabilities{};
    }
    void applyNativeDefaultEffort(json::object& body, const std::string& configured, const NativeCapabilities& capabilities) {
      const auto* original = rt::getObject(body, "reasoning");
      auto reasoning = original ? *original : json::object{};
      if (capabilities.supportsEffort(configured)) reasoning["effort"] = configured;
      else if (capabilities.supportsEffort(defaults::DEFAULT_REASONING_EFFORT)) reasoning["effort"] = defaults::DEFAULT_REASONING_EFFORT;
      else if (!capabilities.nativeReasoningEfforts.empty()) reasoning["effort"] = capabilities.nativeReasoningEfforts.front();
      else if (capabilities.supportsNativeDisabledThinking) reasoning["effort"] = "none";
      else reasoning.erase("effort");
      if (reasoning.empty()) body.erase("reasoning");
      else body["reasoning"] = std::move(reasoning);
    }
    rt::Task<bool> reasoningProofCurrent(std::shared_ptr<rt::Kv> store, accounts::ClaudeCodeAccountBinding account,
      json::object body, SubscriptionOptions options) {
      rt::Promise<bool> checking(accounts::isClaudeCodeAccountCurrent(store, account));
      const bool current = co_await checking.wait();
      if (!current) co_return false;
      const auto* effort = requestedEffort(body);
      if (!effort) co_return true;
      rt::Promise<NativeCapabilities> loading(nativeCapabilities(store, account, options));
      const auto capability = co_await loading.wait();
      co_return effort->is_string() && capability.supportsEffort(std::string_view(effort->as_string()));
    }
    rt::Task<void> recordQuotaOutcome(std::shared_ptr<rt::Kv> store, quota::QuotaOutcome outcome) {
      rt::Promise<std::optional<quota::ClaudeCodeQuotaState>> pending(quota::recordClaudeCodeQuotaOutcome(store, outcome));
      const auto result = co_await pending.wait();
      (void)result;
    }
    rt::Task<void> recordAccountOutcome(std::shared_ptr<rt::Kv> store, accounts::ClaudeCodeAccountBinding account,
      claude::ClaudeCodeResponsesResult result, std::string model) {
      const auto classification = result.classification;
      quota::QuotaOutcome outcome;
      outcome.binding = account; outcome.model_id = model; outcome.response_status = result.response.status();
      outcome.response_observed_at_ms = result.observed_at_ms; outcome.observation = result.quota; outcome.observation_source = "response_headers";
      outcome.exhaustion = classification.exhaustion; outcome.auth_invalid = classification.kind == "auth_invalid"; outcome.served = classification.kind == "ok";
      if (classification.kind == "transient_rate_limited") outcome.transient = quota::QuotaOutcome::Transient{classification.retry_after_ms};
      if (claude::isClaudeCodeConfigurationKind(classification.kind)) outcome.config_error = quota::QuotaOutcome::ConfigError{
        classification.kind, result.response.status(), classification.detail, classification.retry_after_ms};
      const std::function<rt::Task<void>()> recordQuota = [store, outcome] { return recordQuotaOutcome(store, outcome); };
      rt::Promise<void> recordingQuota(health::bestEffortPaidFallbackBookkeeping("claude_code quota recording", recordQuota));
      co_await recordingQuota.wait();
      const std::function<rt::Task<void>()> recordHealth = [classification, result, account] {
        return provider::health::recordClaudeCodeProviderHealth(healthEventByClassification(classification.kind), result.response.status(), rt::dateNow, result.request_id, account).wait();
      };
      rt::Promise<void> recordingHealth(health::bestEffortPaidFallbackBookkeeping("claude_code health recording", recordHealth));
      co_await recordingHealth.wait();
    }
    struct PoolState {
      accounts::ClaudeCodeAccountBinding account;
      std::string account_hash;
      std::optional<quota::ClaudeCodeQuotaState> quota;
    };
    struct PoolView { accounts::ClaudeCodeAccountStore roster; std::vector<PoolState> states; bool fresh; };
    rt::Task<PoolState> loadPoolState(std::shared_ptr<rt::Kv> store, accounts::ClaudeCodeAccountBinding account) {
      rt::Promise<std::string> hashing(provider::selection::codexSubscriptionHash(account.account_id));
      std::string account_hash = co_await hashing.wait();
      rt::Promise<std::optional<quota::ClaudeCodeQuotaState>> loading(quota::loadClaudeCodeQuotaState(store, account));
      const auto state = co_await loading.wait();
      co_return PoolState{account, std::move(account_hash), state};
    }
    std::string identity(const accounts::ClaudeCodeAccountStore& store) {
      json::array rows;
      for (const auto& account : store.accounts)
        rows.push_back(json::array{account.account_id, account.account_cohort_id, account.evidence_generation, account.disabled});
      return rt::jsonStringify(
        json::array{store.active_account_id ? json::value(*store.active_account_id) : json::value(nullptr), store.active_generation, rows});
    }
    bool accountEligible(const std::optional<provider::selection::ProviderSelection>& selection, const PoolState& state) {
      const auto eligibility = provider::selection::subscriptionAccountEligibility(selection, "claude_code");
      return claude_subscription::claudeSubscriptionAccountEligible(eligibility, state.account_hash, state.account.disabled);
    }
    rt::Task<PoolView> poolView(std::shared_ptr<rt::Kv> store, std::string model, claude::ClaudeCodeEnvLookup env) {
      (void)model;
      rt::Promise<accounts::ClaudeCodeAccountStore> loading(accounts::loadClaudeCodeAccountStore(store, env));
      const auto roster = co_await loading.wait();
      std::vector<rt::Promise<PoolState>> pending;
      for (const auto& account : roster.accounts) pending.emplace_back(loadPoolState(store, account));
      const auto all = rt::all(std::move(pending));
      const auto states = co_await all.wait();
      rt::Promise<accounts::ClaudeCodeAccountStore> reloading(accounts::loadClaudeCodeAccountStore(store, env));
      const auto latest = co_await reloading.wait();
      co_return PoolView{roster, states, identity(roster) == identity(latest)};
    }
    bool hasProof(const PoolState& state, const std::string& model) { return quota::claudeCodePoolProofForModel(state.quota, state.account, model).has_value(); }
    struct RequestLifetime { bool dispatched = false; std::unordered_set<std::string> attempted; std::string keyId; };
    telemetry::RoutedResponsesUpstream claudeLocalError(const claude::ClaudeCodeError& error) {
      const http::OpenaiErrorOptions options{.type = error.status >= 500 ? "server_error" : "invalid_request_error"};
      return routedClaudeResponse(http::openaiError(error.status, error.message, error.code, options), true);
    }
    bool workerRequiresOAuth(const SubscriptionOptions& options) {
      return options.usageContext && options.usageContext->claudeOAuthOnly;
    }

    bool credentialAllowed(const SubscriptionOptions& options, const PoolState& state) {
      return !workerRequiresOAuth(options) || state.account.credential.kind == "oauth";
    }

    void recordWorkerSubscriptionUnavailable(const SubscriptionOptions& options) {
      if (workerRequiresOAuth(options) && options.usageContext->responseTelemetry)
        options.usageContext->responseTelemetry->workerSubscriptionUnavailable = true;
    }

    telemetry::RoutedResponsesUpstream workerOAuthUnavailable() {
      return claudeLocalError(claude::ClaudeCodeError(
        "The worker requires an OAuth-backed Claude subscription.", "claude_code_worker_subscription_unavailable", 503));
    }

    rt::Task<std::optional<api_key_policy::ApiKeyProviderDispatch>> beforeAccountDispatch(std::shared_ptr<rt::Kv> store,
      accounts::ClaudeCodeAccountBinding account, json::object body, SubscriptionOptions options, std::shared_ptr<RequestLifetime> lifetime,
      std::optional<provider::selection::ProviderSelection> selection) {
      if (workerRequiresOAuth(options) && account.credential.kind != "oauth") {
        throw claude::ClaudeCodeError("The worker requires an OAuth-backed Claude subscription.",
                                     "claude_code_worker_subscription_unavailable", 503);
      }
      std::optional<api_key_policy::ApiKeyProviderDispatch> dispatch;
      if (!lifetime->dispatched) {
        if (options.usageContext && options.usageContext->beforeProviderDispatch) {
          rt::Promise<std::optional<api_key_policy::ApiKeyProviderDispatch>> pending(options.usageContext->beforeProviderDispatch("claude_code"));
          dispatch = co_await pending.wait();
        } else co_await rt::microtask();
      }
      rt::Promise<access::ClaudeCodeAccessPolicy> loading(access::loadClaudeCodeAccessPolicy(store, options.env));
      const auto policy = co_await loading.wait();
      if (std::find(policy.allowed_key_ids.begin(), policy.allowed_key_ids.end(), lifetime->keyId) == policy.allowed_key_ids.end()) {
        if (dispatch) { rt::Promise<void> cancelling(dispatch->cancelBeforeTransport()); co_await cancelling.wait(); }
        else co_await rt::microtask();
        throw claude::ClaudeCodeError("The principal is no longer allowed to use the Claude subscription.", "claude_code_access_denied", 403);
      }
      rt::Promise<std::string> hashing(provider::selection::codexSubscriptionHash(account.account_id));
      const std::string account_hash = co_await hashing.wait();
      if (!claude_subscription::claudeSubscriptionAccountEligible(provider::selection::subscriptionAccountEligibility(selection, "claude_code"),
                                                                  account_hash, account.disabled)) {
        if (dispatch) { rt::Promise<void> cancelling(dispatch->cancelBeforeTransport()); co_await cancelling.wait(); }
        else co_await rt::microtask();
        throw claude::ClaudeCodeError("Claude account is no longer eligible for this provider selection.", "claude_code_account_not_eligible", 409);
      }
      rt::Promise<bool> checking(reasoningProofCurrent(store, account, body, options));
      const bool proofCurrent = co_await checking.wait();
      if (!proofCurrent) {
        if (dispatch) { rt::Promise<void> cancelling(dispatch->cancelBeforeTransport()); co_await cancelling.wait(); }
        else co_await rt::microtask();
        throw claude::ClaudeCodeError("Claude credential/workspace capability proof changed before dispatch.", "claude_code_request_invalid", 400);
      }
      co_return dispatch;
    }
    struct DispatchResult {
      std::optional<claude::ClaudeCodeResponsesResult> result{};
      std::optional<telemetry::RoutedResponsesUpstream> routed{};
      bool compactionGuarded = false;
    };
    rt::Task<DispatchResult> dispatchAccount(std::shared_ptr<rt::Kv> store, accounts::ClaudeCodeAccountBinding account,
      json::object body, SubscriptionOptions options, std::shared_ptr<RequestLifetime> lifetime,
      std::optional<provider::selection::ProviderSelection> selection) {
      rt::Reason failure;
      bool compactionGuarded = false;
      try {
        NativeCapabilities capabilities;
        if (options.defaultReasoningEffort || requestedEffort(body)) {
          rt::Promise<NativeCapabilities> loading(nativeCapabilities(store, account, options));
          capabilities = co_await loading.wait();
        } else co_await rt::microtask();
        if (options.defaultReasoningEffort) applyNativeDefaultEffort(body, *options.defaultReasoningEffort, capabilities);
        claude::ClaudeCodeAuthenticatedFetchOptions fetchOptions;
        fetchOptions.credential = account.credential;
        if (account.workspace) fetchOptions.workspace = provider::claude_code_credentials::ClaudeCodeResolvedWorkspace{
          account.workspace->id, account.workspace->name, account.workspace->source};
        else fetchOptions.workspace = nullptr;
        fetchOptions.accountBinding = account; fetchOptions.kv = store; fetchOptions.env = options.env;
        fetchOptions.fetcher = options.fetcher; fetchOptions.signal = options.signal;
        fetchOptions.reasoningReplayScope = health::codexCacheScopeForUsageContext(options.usageContext).value_or("undefined") + ":" + account.account_id + ":" + account.account_cohort_id;
        fetchOptions.compactionPrincipal = lifetime->keyId;
        if (options.usageContext) fetchOptions.compactionSession = options.usageContext->compactionSession;
        fetchOptions.onCompactionBuffering = [context = options.usageContext, &compactionGuarded] {
          compactionGuarded = true;
          if (context && context->onClaudeCompactionBuffering) context->onClaudeCompactionBuffering();
        };
        fetchOptions.supportsNativeDisabledThinking = capabilities.supportsNativeDisabledThinking;
        fetchOptions.nativeReasoningEfforts = capabilities.nativeReasoningEfforts;
        fetchOptions.beforeDispatch = [store, account, body, options, lifetime, selection] {
          return beforeAccountDispatch(store, account, body, options, lifetime, selection);
        };
        fetchOptions.onDispatch = [options, lifetime] {
          if (!lifetime->dispatched) {
            if (options.usageContext && options.usageContext->responseTelemetry)
              options.usageContext->responseTelemetry->provider = "claude_code";
            telemetry::recordAttemptedProvider(options.usageContext, "claude_code");
            telemetry::recordFirstProviderDispatch(options.usageContext);
          }
          lifetime->dispatched = true;
        };
        if (options.usageContext) fetchOptions.sentinelUpstreamRecorder = options.usageContext->sentinelUpstreamRecorder;
        rt::Promise<claude::ClaudeCodeResponsesResult> fetching(claude::fetchClaudeCodeResponses(body, fetchOptions));
        const auto result = co_await fetching.wait();
        co_return DispatchResult{result, std::nullopt, compactionGuarded};
      } catch (const api_key_policy::ApiKeyQuotaDispatchError&) { throw; }
      catch (...) { failure = std::current_exception(); }
      if (options.signal && options.signal->aborted()) {
        const auto reason = options.signal->reason();
        const auto value = rt::thrownValue(reason);
        std::rethrow_exception(reason && (!value || !value->is_null()) ? reason : failure);
      }
      std::unique_ptr<claude::ClaudeCodeError> local;
      try { std::rethrow_exception(failure); } catch (const claude::ClaudeCodeError& error) { local = std::make_unique<claude::ClaudeCodeError>(error); } catch (...) {}
      if (!local) std::rethrow_exception(failure);
      if (!local->translation_reason.empty() && options.usageContext && options.usageContext->responseTelemetry)
        options.usageContext->responseTelemetry->translationFailureReason = local->translation_reason;
      if (local->code == "claude_code_upstream_unreachable") {
        const std::function<rt::Task<void>()> record = [account] {
          return provider::health::recordClaudeCodeProviderHealth("upstream_error", std::nullopt, rt::dateNow, std::nullopt, account).wait();
        };
        rt::Promise<void> recording(health::bestEffortPaidFallbackBookkeeping("claude_code failure recording", record));
        co_await recording.wait();
      }
      auto routed = claudeLocalError(*local);
      if (compactionGuarded) routed.allowRemovedProviderRecovery = false;
      co_return DispatchResult{std::nullopt, std::move(routed), compactionGuarded};
    }
    struct PoolChoice {
      std::optional<PoolState> state{};
      std::optional<telemetry::RoutedResponsesUpstream> unavailable{};
    };
    telemetry::RoutedResponsesUpstream unavailablePoolResponse(const PoolView& view, const SubscriptionOptions& options,
      const std::optional<provider::selection::ProviderSelection>& selection) {
      const double nowMs = rt::dateNow();
      std::optional<double> until;
      bool anyAllowed = false;
      for (const auto& state : view.states) {
        if (!accountEligible(selection, state) || !credentialAllowed(options, state)) continue;
        anyAllowed = true;
        const auto proof = quota::claudeCodePoolProofForModel(state.quota, state.account, options.model, nowMs);
        if (proof && proof->kind == "quota_exhausted")
          until = std::min(until.value_or(proof->expires_at_ms), proof->expires_at_ms);
      }
      if (until) return claudeQuotaUnavailable(until);
      if (workerRequiresOAuth(options) && !anyAllowed) return workerOAuthUnavailable();
      return claudeLocalError(claude::ClaudeCodeError("No eligible Claude subscription is available.", "claude_code_unavailable", 503));
    }

    rt::Task<PoolChoice> choosePoolAccount(std::shared_ptr<rt::Kv> store, SubscriptionOptions options,
      std::optional<provider::selection::ProviderSelection> selection) {
      rt::Promise<PoolView> loading(poolView(store, options.model, options.env));
      const auto view = co_await loading.wait();
      if (!view.fresh) co_return PoolChoice{};
      const auto active = std::find_if(view.states.begin(), view.states.end(), [&](const auto& state) { return state.account.account_id == view.roster.active_account_id; });
      const bool activeEligible = active != view.states.end() && accountEligible(selection, *active);
      if (activeEligible && !hasProof(*active, options.model)) {
        // A worker's credential restriction cannot displace a healthy global active account.
        if (!credentialAllowed(options, *active)) co_return PoolChoice{.unavailable = workerOAuthUnavailable()};
        co_return PoolChoice{.state = *active};
      }
      const auto next = std::find_if(view.states.begin(), view.states.end(), [&](const auto& candidate) {
        return accountEligible(selection, candidate) && credentialAllowed(options, candidate) && !hasProof(candidate, options.model);
      });
      if (next == view.states.end()) {
        recordWorkerSubscriptionUnavailable(options);
        co_return PoolChoice{.unavailable = unavailablePoolResponse(view, options, selection)};
      }
      std::optional<accounts::ClaudeCodeAccountBinding> expected;
      if (active != view.states.end()) expected = active->account;
      const auto workerGeneration = workerRequiresOAuth(options) ? std::optional(view.roster.active_generation) : std::nullopt;
      rt::Promise<bool> selecting(accounts::selectClaudeCodeAccount(store, next->account.account_id,
        activeEligible ? "authoritative_unavailability" : "account_not_eligible", expected, workerGeneration));
      const bool selected = co_await selecting.wait(); (void)selected;
      co_return PoolChoice{};
    }
    rt::Task<std::string> advanceAfterOutcome(std::shared_ptr<rt::Kv> store, accounts::ClaudeCodeAccountBinding account, SubscriptionOptions options,
      std::optional<provider::selection::ProviderSelection> selection) {
      rt::Promise<std::optional<quota::ClaudeCodeQuotaState>> loading(quota::loadClaudeCodeQuotaState(store, account));
      const auto state = co_await loading.wait();
      if (!quota::claudeCodePoolProofForModel(state, account, options.model)) co_return std::string("preserve");
      rt::Promise<PoolView> reloading(poolView(store, options.model, options.env));
      const auto latest = co_await reloading.wait();
      if (!latest.fresh) co_return std::string("preserve");
      const auto eligible = [&](const PoolState& candidate) {
        return accountEligible(selection, candidate) && credentialAllowed(options, candidate);
      };
      const auto anyEligible = [&] {
        return std::any_of(latest.states.begin(), latest.states.end(), eligible);
      };
      const auto allEligibleExhausted = [&] {
        bool found = false;
        for (const auto& candidate : latest.states)
          if (eligible(candidate)) {
            found = true;
            if (!hasProof(candidate, options.model)) return false;
          }
        return found;
      };
      if (!anyEligible() || allEligibleExhausted()) {
        recordWorkerSubscriptionUnavailable(options);
        co_return std::string(workerRequiresOAuth(options) ? "preserve" : "paid");
      }
      const auto next = std::find_if(latest.states.begin(), latest.states.end(), [&](const auto& candidate) {
        return eligible(candidate) && !hasProof(candidate, options.model);
      });
      if (next == latest.states.end()) co_return std::string("preserve");
      const auto workerGeneration = workerRequiresOAuth(options) ? std::optional(latest.roster.active_generation) : std::nullopt;
      rt::Promise<bool> selecting(accounts::selectClaudeCodeAccount(store, next->account.account_id,
        "authoritative_unavailability", account, workerGeneration));
      const bool selected = co_await selecting.wait();
      co_return std::string(selected ? "retry" : "preserve");
    }
    rt::Task<std::optional<SubscriptionAttempt>> servePoolAccount(std::shared_ptr<rt::Kv> store, PoolState state, json::object body,
      SubscriptionOptions options, std::shared_ptr<RequestLifetime> lifetime,
      std::optional<provider::selection::ProviderSelection> selection) {
      const auto account = state.account;
      if (!accountEligible(selection, state) || !credentialAllowed(options, state)) co_return std::nullopt;
      if (lifetime->attempted.contains(account.account_id)) co_return SubscriptionAttempt{claudeLocalError(claude::ClaudeCodeError(
        "Claude account selection changed during the request.", "claude_code_upstream_unreachable", 409))};
      lifetime->attempted.insert(account.account_id);
      if (quota::claudeCodeQuotaCoolingDown(state.quota)) {
        const auto lastError = state.quota ? state.quota->last_error : std::nullopt;
        const auto status = lastError ? lastError->status.value_or(429) : 429;
        const auto message = lastError && lastError->message ? *lastError->message : "The Claude subscription is cooling down after an upstream rejection.";
        rt::Headers headers;
        setRetryAfter(headers, state.quota->cooldown_until_ms);
        co_return SubscriptionAttempt{routedClaudeResponse(http::openaiError(
          status, message, "claude_code_cooling_down",
          {.type = status == 429 ? std::optional<std::string>("rate_limit_error") : std::optional<std::string>("invalid_request_error"),
           .headers = std::move(headers)}), true)};
      }
      rt::Promise<DispatchResult> dispatching(dispatchAccount(store, account, body, options, lifetime, selection));
      const auto attempted = co_await dispatching.wait();
      if (attempted.routed) co_return SubscriptionAttempt{*attempted.routed};
      auto result = *attempted.result;
      const auto outcomeAccount = result.account_binding.value_or(account);
      rt::Promise<void> recording(recordAccountOutcome(store, outcomeAccount, result, options.model));
      co_await recording.wait();
      if (result.classification.kind == "ok") {
        if (options.usageContext && options.usageContext->responseTelemetry) {
          auto& telemetry = *options.usageContext->responseTelemetry;
          telemetry.providerRequestId = result.request_id ? upstream_wire::normalizeProviderRequestId(std::string_view(*result.request_id)) : std::nullopt;
          telemetry.accountCohortId = outcomeAccount.account_cohort_id;
          if (result.prompt_cache_mode) telemetry.promptCacheMode = *result.prompt_cache_mode;
          if (result.explicit_breakpoint_count) telemetry.explicitBreakpointCount = *result.explicit_breakpoint_count;
          telemetry.claudeCacheBreakpoints = std::move(result.cache_breakpoints);
        }
        auto routed = routedClaudeResponse(result.response);
        if (attempted.compactionGuarded) routed.allowRemovedProviderRecovery = false;
        co_return SubscriptionAttempt{std::move(routed)};
      }
      // A guarded attempt owns the single tool-less retry. Do not dispatch an
      // additional account or provider after that retry has already failed.
      if (attempted.compactionGuarded) {
        auto routed = routedClaudeResponse(std::move(result.response));
        routed.allowRemovedProviderRecovery = false;
        co_return SubscriptionAttempt{std::move(routed)};
      }
      rt::Promise<std::string> advancing(advanceAfterOutcome(store, outcomeAccount, options, selection));
      const auto advance = co_await advancing.wait();
      if (advance == "retry") {
        upstream_wire::cancelResponseBody(result.response);
        co_return std::nullopt;
      }
      if (result.response.status() == 429 && result.classification.exhaustion && result.classification.exhaustion->reset_at_ms)
        setRetryAfter(result.response.headers(), *result.classification.exhaustion->reset_at_ms + quota::CLAUDE_CODE_RESET_MARGIN_MS);
      co_return SubscriptionAttempt{routedClaudeResponse(std::move(result.response)), advance == "paid"};
    }
    rt::Task<SubscriptionAttempt> runClaudePool(std::shared_ptr<rt::Kv> store, json::object body,
      SubscriptionOptions options, std::string keyId, std::optional<provider::selection::ProviderSelection> selection) {
      const auto lifetime = std::make_shared<RequestLifetime>(); lifetime->keyId = keyId;
      for (int iteration = 0; iteration < 34; ++iteration) {
        rt::Promise<PoolChoice> choosing(choosePoolAccount(store, options, selection));
        const auto choice = co_await choosing.wait();
        if (choice.unavailable) co_return SubscriptionAttempt{*choice.unavailable, !workerRequiresOAuth(options)};
        if (!choice.state) continue;
        rt::Promise<std::optional<SubscriptionAttempt>> serving(servePoolAccount(store, *choice.state, body, options, lifetime, selection));
        const auto result = co_await serving.wait();
        if (result) co_return *result;
      }
      co_return SubscriptionAttempt{claudeLocalError(claude::ClaudeCodeError("Claude account selection did not settle.", "claude_code_upstream_unreachable", 409))};
    }
  }
  rt::Task<std::optional<SubscriptionAttempt>> attemptClaudeCodeSubscription(json::object body, SubscriptionOptions options) {
    if (!provider::surplus_claude_request::isSurplusClaudeModel(options.model) ||
        options.model.find('/', options.model.find("claude-")) != std::string::npos) co_return std::nullopt;
    const std::optional<telemetry::UsageContext> context = options.usageContext ? std::optional<telemetry::UsageContext>(*options.usageContext) : std::nullopt;
    options.usageContext = context ? &*context : nullptr;
    rt::Promise<std::optional<provider::selection::ProviderSelection>> selecting(provider::selection::loadProviderSelectionCached());
    const auto selection = co_await selecting.wait();
    if (!provider::selection::isProviderEnabled("claude_code", selection))
      co_return SubscriptionAttempt{claudeLocalError(claude::ClaudeCodeError("The Claude subscription provider is switched off.", "provider_disabled", 503)), true};
    const auto getting = kv::getKv();
    const auto store = co_await getting.wait();
    if (!store) co_return SubscriptionAttempt{claudeLocalError(claude::ClaudeCodeError("Claude account storage is unavailable.", "claude_code_unavailable", 503))};
    rt::Promise<access::ClaudeCodeAccessPolicy> loading(access::loadClaudeCodeAccessPolicy(store, options.env));
    const auto policy = co_await loading.wait();
    const auto keyId = options.usageContext ? options.usageContext->keyId : std::nullopt;
    if (!keyId || keyId->empty() || std::find(policy.allowed_key_ids.begin(), policy.allowed_key_ids.end(), *keyId) == policy.allowed_key_ids.end())
      co_return SubscriptionAttempt{claudeLocalError(claude::ClaudeCodeError("This API key is not allowed to use the Claude subscription.", "claude_code_access_denied", 403)), true};
    rt::Promise<SubscriptionAttempt> serving(runClaudePool(store, body, options, *keyId, selection));
    const auto result = co_await serving.wait();
    co_return result;
  }
}

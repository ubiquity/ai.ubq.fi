// Unified subscription administration across Codex, Claude Code and Gemini.
// Registered in tests/LINKS.txt with the provider-selection admin closure.
#include "uos/admin/codex.hpp"
#include "uos/admin/subscriptions.hpp"
#include "uos/catalog/store.hpp"
#include "uos/codex/auth.hpp"
#include "uos/config.hpp"
#include "uos/handler/index.hpp"
#include "uos/kv.hpp"
#include "uos/models/catalog.hpp"
#include "uos/provider/claude_code_accounts.hpp"
#include "uos/provider/claude_code_credentials.hpp"
#include "uos/provider/claude_code_models.hpp"
#include "uos/provider/gemini.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/process.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/runtime_config.hpp"
#include "uos/subscription/claude_code.hpp"
#include "uos/subscription/codex.hpp"
#include "uos/subscription/gemini.hpp"
#include "uos/subscription/types.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rt = uos::rt;
namespace json = uos::json;
namespace admin = uos::admin::subscriptions;
namespace codex_admin = uos::admin::codex;
namespace claude_accounts = uos::provider::claude_code_accounts;
namespace credentials = uos::provider::claude_code_credentials;
namespace claude = uos::subscription::claude_code;
namespace gem = uos::subscription::gemini;
namespace sel = uos::provider::selection;
namespace sub = uos::subscription;

#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

namespace {
  // The isolated test workdir has no static tree. Link the checkout's public assets into it so the
  // handler's static route initializes before it falls through to the admin subscription route.
  struct T2PublicAssets {
    std::vector<std::string> createdPaths;
    T2PublicAssets() {
      const auto temporary = rt::env::get("TMPDIR");
      const auto directory = rt::process::cwd();
      if (!temporary || !directory.starts_with(rt::path::dirname(*temporary) + "/"))
        throw rt::JsError("T2 public assets require the wrapper task workdir");
      const auto root = rt::path::resolve(rt::path::dirname(__FILE__), "../../..");
      const std::array<std::string, 3> names{"static", "favicon.png", "favicon-32.png"};
      for (const auto& name : names) {
        const auto target = rt::path::join(root, name);
        const auto assetPath = rt::path::join(directory, name);
        if (rt::fs::existsSync(assetPath)) {
          if (rt::fs::realpathSync(assetPath) != rt::fs::realpathSync(target))
            throw rt::JsError("T2 public asset fixture refuses an unexpected existing path");
        } else {
          rt::fs::symlinkSync(target, assetPath);
          createdPaths.push_back(assetPath);
        }
      }
    }
    ~T2PublicAssets() {
      for (const auto& assetPath : createdPaths) rt::fs::rmSync(assetPath);
    }
  };
  T2PublicAssets& t2PublicAssets() {
    static T2PublicAssets assets;
    return assets;
  }

  constexpr double NOW = 1'800'000'000'000;
  const std::string ADMIN_TOKEN = "fixture-subscriptions-admin";

  struct Fixture {
    rt::env::ScopedEnvironment environment{std::vector<std::pair<std::string, std::string>>{{"HOME", "/nonexistent/m05-admin-subscriptions"}}};
    std::shared_ptr<rt::MemoryKv> kv = std::make_shared<rt::MemoryKv>([] { return NOW; });
    uos::config::Config savedConfig = uos::config::config;
    rt::GlobalFetchOverride blocked{rt::Fetch([](rt::RequestInfo, rt::RequestInit) -> rt::Response {
      throw rt::JsError("admin_subscriptions_test forbids an unstubbed upstream call");
    })};

    Fixture() {
      uos::config::config.codexAuthJsonB64.clear();
      uos::config::config.authTokens.clear();
      uos::config::config.adminTokens.clear();
      uos::kv::setKvForTest(kv);
      resetCaches();
    }

    ~Fixture() {
      uos::kv::setKvForTest(nullptr);
      resetCaches();
      uos::provider::gemini::setGeminiSubscriptionAvailabilityForTest(false);
      uos::config::config = savedConfig;
    }

    static void resetCaches() {
      uos::codex::auth::resetCodexAuthCacheForTest();
      uos::runtime_config::resetRuntimeConfigCacheForTest();
      sel::resetProviderSelectionCacheForTest();
      credentials::resetClaudeCodeCredentialCacheForTest();
      uos::provider::claude_code_models::resetClaudeCodeModelsCacheForTest();
      uos::provider::health::resetProviderHealthThrottleForTest();
      uos::catalog::store::resetCodexCatalogMemoForTest();
    }
  };

  rt::Request jsonRequest(std::string method, std::string path, json::value body = nullptr, std::optional<std::string> token = std::nullopt) {
    rt::RequestInit init;
    init.method = std::move(method);
    init.headers = rt::Headers{{"content-type", "application/json"}};
    if (token) init.headers->set("authorization", "Bearer " + *token);
    if (!body.is_null()) init.body = rt::jsonStringify(body);
    return rt::Request("https://ai.ubq.fi" + path, std::move(init));
  }

  rt::Request getRequest(std::string path, std::optional<std::string> token = std::nullopt) {
    return jsonRequest("GET", std::move(path), nullptr, std::move(token));
  }

  const json::value* providerState(const json::value& body, std::string_view provider) {
    const auto* providers = rt::get(body, "providers");
    if (!providers || !providers->is_object()) return nullptr;
    return rt::get(*providers, provider);
  }

  const json::array* providerAccounts(const json::value& body, std::string_view provider) {
    const auto* state = providerState(body, provider);
    if (!state || !state->is_object()) return nullptr;
    const auto* accountsValue = rt::get(*state, "accounts");
    return accountsValue && accountsValue->is_array() ? &accountsValue->as_array() : nullptr;
  }

  const json::array* rowSubscriptions(const json::value& row) {
    const auto* subscriptions = rt::get(row, "subscriptions");
    return subscriptions && subscriptions->is_array() ? &subscriptions->as_array() : nullptr;
  }

  void expectNoSecrets(const json::value& value, std::initializer_list<std::string_view> secrets) {
    const std::string text = rt::jsonStringify(value);
    for (const std::string_view secret : secrets) EXPECT(!rt::includes(text, secret));
    EXPECT(!rt::includes(text, "access_token"));
    EXPECT(!rt::includes(text, "refresh_token"));
    EXPECT(!rt::includes(text, "\"credential\""));
  }

  void expectAccount(const json::value& account, std::string_view provider, std::string_view accountId, std::string_view label,
                     std::string_view state, bool active, bool canRefresh) {
    EXPECT_EQ(rt::getString(account, "provider"), std::optional<std::string_view>(provider));
    EXPECT_EQ(rt::getString(account, "account_id"), std::optional<std::string_view>(accountId));
    EXPECT_EQ(rt::getString(account, "label"), std::optional<std::string_view>(label));
    EXPECT_EQ(rt::getString(account, "state"), std::optional<std::string_view>(state));
    EXPECT_EQ(rt::getBool(account, "active"), std::optional<bool>(active));
    EXPECT_EQ(rt::getBool(account, "disabled"), std::optional<bool>(state == "disabled"));
    EXPECT_EQ(rt::getBool(account, "can_refresh"), std::optional<bool>(canRefresh));
    const std::optional<std::string_view> hash = rt::getString(account, "account_hash");
    ASSERT(hash.has_value());
    EXPECT_EQ(hash->size(), std::size_t(64));
    const std::string selectionId = std::string(provider) + ":" + std::string(*hash);
    EXPECT_EQ(rt::getString(account, "selection_id"), std::optional<std::string_view>(selectionId));
    EXPECT(rt::isNumber(*rt::get(account, "updated_at_ms")));
  }

  std::string textField(const json::value& value, std::string_view key) {
    const std::optional<std::string_view> text = rt::getString(value, key);
    if (!text) throw rt::JsError("missing string field " + std::string(key));
    return std::string(*text);
  }

  uos::types::CodexAuthState codexAccount(std::string id) {
    return uos::types::CodexAuthState{
      .access_token = "codex-access-secret-" + id,
      .refresh_token = "codex-refresh-secret-" + id,
      .account_id = std::move(id),
      .updated_at_ms = NOW,
      .native_owner = std::nullopt,
      .disabled = std::nullopt,
    };
  }

  rt::Task<claude_accounts::ClaudeCodeAccountBinding> addClaude(std::shared_ptr<rt::Kv> kv, std::string secret, std::string label) {
    claude_accounts::AccountUpdate input;
    input.createNew = true;
    input.activate = false;
    input.credential = credentials::ClaudeCodeResolvedCredential{
      .kind = "oauth",
      .secret = std::move(secret),
      .hint = "configured",
      .label = std::move(label),
      .source = "kv",
      .updated_at_ms = NOW,
    };
    return claude::upsertClaudeSubscription(std::move(kv), std::move(input));
  }

  rt::Task<std::optional<sub::AccountView>> addGemini(std::shared_ptr<rt::Kv> kv, std::string id, std::string label) {
    const std::string accountId = id;
    gem::GeminiSubscriptionInput input{
      .account_id = std::move(id),
      .access_token = "gemini-access-secret-" + accountId,
      .refresh_token = "gemini-refresh-secret-" + accountId,
      .expiry_ms = NOW + 3'600'000,
      .email = std::string(),
      .label = std::move(label),
      .oauth_client_id = "gemini-client-id-" + accountId,
      .oauth_client_secret = "gemini-client-secret-" + accountId,
    };
    return gem::upsertGeminiSubscription(std::move(kv), gem::geminiSubscriptionEnvironment(), std::move(input), NOW);
  }

  rt::Fetch codexModelsFetch() {
    return rt::Fetch([](rt::RequestInfo, rt::RequestInit) {
      return rt::Response::json(json::object{{"models", json::array{json::object{{"slug", "gpt-5.6-sol"}, {"display_name", "GPT-5.6 Sol"},
                                                                             {"supported_reasoning_levels", json::array{"low", "high"}}}}}});
    });
  }

  rt::Fetch claudeModelsFetch() {
    return rt::Fetch([](rt::RequestInfo, rt::RequestInit) {
      return rt::Response::json(json::object{{"data", json::array{json::object{{"id", "claude-fixture-model"}, {"created", 0}}}}, {"has_more", false}});
    });
  }

  json::object codexAuthBody(std::string accountId) {
    return json::object{{"auth", json::object{{"tokens", json::object{{"access_token", "codex-access-secret-" + accountId},
                                                                      {"refresh_token", "codex-refresh-secret-" + accountId},
                                                                      {"account_id", std::move(accountId)}}}}}};
  }

  uos::models::catalog::ModelCatalogSnapshot selectionCatalog() {
    uos::models::catalog::ModelCatalogSnapshot snapshot;
    snapshot.models = {{.id = "gpt-5.6-sol", .providers = {{"codex", "openai", {"/v1/responses"}}}},
                       {.id = "claude-fixture", .providers = {{"claude_code", "anthropic", {"/v1/responses"}}}},
                       {.id = "gemini-fixture", .providers = {{"gemini", "google", {"/v1/chat/completions"}}}}};
    snapshot.sources.set("codex", {.status = "available", .count = 1, .updated_at_ms = 1});
    snapshot.sources.set("claude_code", {.status = "available", .count = 1, .updated_at_ms = 2});
    snapshot.sources.set("gemini", {.status = "available", .count = 1, .updated_at_ms = 3});
    return snapshot;
  }
}

ASYNC_TEST("subscription admin GET reports every provider with a valid empty pool") {
  Fixture fixture;
  AWAIT(response, admin::handleAdminSubscriptions());
  EXPECT_EQ(response.status(), 200);
  EXPECT_EQ(response.headers().get("cache-control"), std::optional<std::string>("no-store"));
  AWAIT(body, response.json());
  EXPECT(rt::isNumber(*rt::get(body, "generated_at_ms")));
  for (const std::string_view provider : sub::SUBSCRIPTION_PROVIDER_IDS) {
    const auto* state = providerState(body, provider);
    ASSERT(state != nullptr);
    ASSERT(state->is_object());
    const auto* accounts = providerAccounts(body, provider);
    ASSERT(accounts != nullptr);
    EXPECT(accounts->empty());
    EXPECT(rt::get(*state, "active_account_hash") && rt::get(*state, "active_account_hash")->is_null());
    EXPECT_EQ(rt::getNumber(*state, "generation"), std::optional<double>(0));
  }
}

ASYNC_TEST("subscription admin GET projects one and two Codex accounts without secrets") {
  Fixture fixture;
  AWAIT(firstPool, sub::upsertCodexSubscription(fixture.kv, codexAccount("codex-one"), NOW + 1));
  EXPECT_EQ(firstPool.accounts.size(), std::size_t(1));
  AWAIT(oneResponse, admin::handleAdminSubscriptions());
  AWAIT(oneBody, oneResponse.json());
  const auto* oneAccounts = providerAccounts(oneBody, "codex");
  ASSERT(oneAccounts != nullptr);
  ASSERT_EQ(oneAccounts->size(), std::size_t(1));
  expectAccount((*oneAccounts)[0], "codex", "codex-one", "Codex account 1", "active", true, true);
  AWAIT(secondPool, sub::upsertCodexSubscription(fixture.kv, codexAccount("codex-two"), NOW + 2));
  EXPECT_EQ(secondPool.accounts.size(), std::size_t(2));
  AWAIT(response, admin::handleAdminSubscriptions());
  ASSERT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  const auto* accounts = providerAccounts(body, "codex");
  ASSERT(accounts != nullptr);
  ASSERT_EQ(accounts->size(), std::size_t(2));
  expectAccount((*accounts)[0], "codex", "codex-one", "Codex account 1", "active", true, true);
  expectAccount((*accounts)[1], "codex", "codex-two", "Codex account 2", "standby", false, true);
  const auto* state = providerState(body, "codex");
  ASSERT(state != nullptr);
  EXPECT_EQ(rt::getString(*state, "active_account_hash"), rt::getString((*accounts)[0], "account_hash"));
  EXPECT_EQ(rt::getNumber(*state, "generation"), std::optional<double>(1));
  expectNoSecrets(body, {"codex-access-secret-", "codex-refresh-secret-"});
}

ASYNC_TEST("subscription admin GET projects one and two Claude Code accounts without secrets") {
  Fixture fixture;
  AWAIT(first, addClaude(fixture.kv, "sk-ant-oat-claude-secret-one", "Claude One"));
  AWAIT(oneResponse, admin::handleAdminSubscriptions());
  AWAIT(oneBody, oneResponse.json());
  const auto* oneAccounts = providerAccounts(oneBody, "claude_code");
  ASSERT(oneAccounts != nullptr);
  ASSERT_EQ(oneAccounts->size(), std::size_t(1));
  expectAccount((*oneAccounts)[0], "claude_code", first.account_id, "Claude One", "active", true, false);
  AWAIT(second, addClaude(fixture.kv, "sk-ant-oat-claude-secret-two", "Claude Two"));
  AWAIT(response, admin::handleAdminSubscriptions());
  ASSERT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  const auto* accounts = providerAccounts(body, "claude_code");
  ASSERT(accounts != nullptr);
  ASSERT_EQ(accounts->size(), std::size_t(2));
  expectAccount((*accounts)[0], "claude_code", first.account_id, "Claude One", "active", true, false);
  expectAccount((*accounts)[1], "claude_code", second.account_id, "Claude Two", "standby", false, false);
  const auto* state = providerState(body, "claude_code");
  ASSERT(state != nullptr);
  EXPECT_EQ(rt::getString(*state, "active_account_hash"), rt::getString((*accounts)[0], "account_hash"));
  EXPECT_EQ(rt::getNumber(*state, "generation"), std::optional<double>(1));
  expectNoSecrets(body, {"sk-ant-oat-claude-secret-", "claude-fingerprint"});
}

ASYNC_TEST("subscription admin GET projects one and two Gemini accounts without secrets") {
  Fixture fixture;
  AWAIT(first, addGemini(fixture.kv, "gemini-one", "Gemini One"));
  ASSERT(first.has_value());
  AWAIT(oneResponse, admin::handleAdminSubscriptions());
  AWAIT(oneBody, oneResponse.json());
  const auto* oneAccounts = providerAccounts(oneBody, "gemini");
  ASSERT(oneAccounts != nullptr);
  ASSERT_EQ(oneAccounts->size(), std::size_t(1));
  expectAccount((*oneAccounts)[0], "gemini", "gemini-one", "Gemini One", "active", true, true);
  AWAIT(second, addGemini(fixture.kv, "gemini-two", "Gemini Two"));
  ASSERT(second.has_value());
  AWAIT(response, admin::handleAdminSubscriptions());
  ASSERT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  const auto* accounts = providerAccounts(body, "gemini");
  ASSERT(accounts != nullptr);
  ASSERT_EQ(accounts->size(), std::size_t(2));
  expectAccount((*accounts)[0], "gemini", "gemini-one", "Gemini One", "active", true, true);
  expectAccount((*accounts)[1], "gemini", "gemini-two", "Gemini Two", "standby", false, true);
  const auto* state = providerState(body, "gemini");
  ASSERT(state != nullptr);
  EXPECT_EQ(rt::getString(*state, "active_account_hash"), rt::getString((*accounts)[0], "account_hash"));
  EXPECT_EQ(rt::getNumber(*state, "generation"), std::optional<double>(1));
  expectNoSecrets(body, {"gemini-access-secret-", "gemini-refresh-secret-", "gemini-client-secret-"});
}

ASYNC_TEST("Codex subscription admin add, activate, disable and delete preserve sticky selection") {
  Fixture fixture;
  const rt::GlobalFetchOverride fetch(codexModelsFetch());

  AWAIT(firstResponse, admin::handleAdminSubscriptionsAdd(jsonRequest("POST", "/admin/subscriptions/codex/accounts", codexAuthBody("acct-a")), "codex"));
  EXPECT_EQ(firstResponse.status(), 200);
  AWAIT(firstBody, firstResponse.json());
  EXPECT_EQ(rt::getBool(firstBody, "ok"), std::optional<bool>(true));
  EXPECT_EQ(rt::getNumber(firstBody, "account_count"), std::optional<double>(1));
  expectAccount(*rt::get(firstBody, "account"), "codex", "acct-a", "Codex account 1", "active", true, true);
  const std::string firstHash = textField(*rt::get(firstBody, "account"), "account_hash");

  AWAIT(secondResponse, admin::handleAdminSubscriptionsAdd(jsonRequest("POST", "/admin/subscriptions/codex/accounts", codexAuthBody("acct-b")), "codex"));
  EXPECT_EQ(secondResponse.status(), 200);
  AWAIT(secondBody, secondResponse.json());
  EXPECT_EQ(rt::getNumber(secondBody, "account_count"), std::optional<double>(2));
  expectAccount(*rt::get(secondBody, "account"), "codex", "acct-b", "Codex account 2", "standby", false, true);
  const std::string secondHash = textField(*rt::get(secondBody, "account"), "account_hash");

  AWAIT(sticky, admin::handleAdminSubscriptions());
  AWAIT(stickyBody, sticky.json());
  const auto* stickyAccounts = providerAccounts(stickyBody, "codex");
  ASSERT(stickyAccounts != nullptr);
  ASSERT_EQ(stickyAccounts->size(), std::size_t(2));
  EXPECT_EQ(rt::getString((*stickyAccounts)[0], "state"), std::optional<std::string_view>("active"));
  EXPECT_EQ(rt::getString((*stickyAccounts)[1], "state"), std::optional<std::string_view>("standby"));

  AWAIT(activated, admin::handleAdminSubscriptionsActivate("codex", "acct-b"));
  EXPECT_EQ(activated.status(), 200);
  AWAIT(activatedBody, activated.json());
  expectAccount(*rt::get(activatedBody, "account"), "codex", "acct-b", "Codex account 2", "active", true, true);
  const auto* activatedProvider = rt::getObject(activatedBody, "provider");
  ASSERT(activatedProvider != nullptr);
  const auto* activatedProviderAccounts = rt::getArray(*activatedProvider, "accounts");
  ASSERT(activatedProviderAccounts != nullptr);
  ASSERT_EQ(activatedProviderAccounts->size(), std::size_t(2));
  EXPECT_EQ(rt::getString(*activatedProvider, "active_account_hash"), std::optional<std::string_view>(secondHash));
  EXPECT(rt::isNumber(*rt::get(*activatedProvider, "generation")));

  AWAIT(disabled, admin::handleAdminSubscriptionsEnabled(jsonRequest("POST", "/admin/subscriptions/codex/accounts/acct-b/enabled",
                                                                     json::object{{"disabled", true}}), "codex", "acct-b"));
  EXPECT_EQ(disabled.status(), 200);
  AWAIT(disabledBody, disabled.json());
  expectAccount(*rt::get(disabledBody, "account"), "codex", "acct-b", "Codex account 2", "disabled", false, false);
  const auto* disabledProvider = rt::getObject(disabledBody, "provider");
  ASSERT(disabledProvider != nullptr);
  const auto* disabledProviderAccounts = rt::getArray(*disabledProvider, "accounts");
  ASSERT(disabledProviderAccounts != nullptr);
  ASSERT_EQ(disabledProviderAccounts->size(), std::size_t(2));
  EXPECT_EQ(rt::getString(*disabledProvider, "active_account_hash"), std::optional<std::string_view>(firstHash));
  EXPECT(rt::isNumber(*rt::get(*disabledProvider, "generation")));
  const json::value* disabledAccount = nullptr;
  for (const json::value& entry : *disabledProviderAccounts)
    if (rt::getString(entry, "account_id") == std::optional<std::string_view>("acct-b")) disabledAccount = &entry;
  ASSERT(disabledAccount != nullptr);
  EXPECT_EQ(rt::getBool(*disabledAccount, "disabled"), std::optional<bool>(true));
  EXPECT_EQ(rt::getBool(*disabledAccount, "active"), std::optional<bool>(false));

  AWAIT(promotedResponse, admin::handleAdminSubscriptions());
  AWAIT(promotedBody, promotedResponse.json());
  const auto* promotedAccounts = providerAccounts(promotedBody, "codex");
  ASSERT(promotedAccounts != nullptr);
  ASSERT_EQ(promotedAccounts->size(), std::size_t(2));
  EXPECT_EQ(rt::getString((*promotedAccounts)[0], "account_id"), std::optional<std::string_view>("acct-a"));
  EXPECT_EQ(rt::getString((*promotedAccounts)[0], "state"), std::optional<std::string_view>("active"));

  AWAIT(selection, sel::storeProviderSelection(fixture.kv, {"surplus", sel::subscriptionSelectionId("codex", firstHash),
                                                            sel::subscriptionSelectionId("codex", secondHash)}));
  ASSERT(selection.has_value());
  AWAIT(removed, admin::handleAdminSubscriptionsDelete("codex", secondHash));
  EXPECT_EQ(removed.status(), 200);
  AWAIT(removedBody, removed.json());
  EXPECT_EQ(rt::getBool(removedBody, "ok"), std::optional<bool>(true));
  EXPECT_EQ(rt::getString(removedBody, "removed"), std::optional<std::string_view>(secondHash));
  EXPECT_EQ(rt::getNumber(removedBody, "account_count"), std::optional<double>(1));
  AWAIT(pruned, sel::loadProviderSelection(fixture.kv));
  ASSERT(pruned.has_value());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), sel::subscriptionSelectionId("codex", secondHash)) == pruned->provider_ids.end());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), sel::subscriptionSelectionId("codex", firstHash)) != pruned->provider_ids.end());

  AWAIT(lastRemoved, admin::handleAdminSubscriptionsDelete("codex", sel::subscriptionSelectionId("codex", firstHash)));
  EXPECT_EQ(lastRemoved.status(), 200);
  AWAIT(lastRemovedBody, lastRemoved.json());
  EXPECT_EQ(rt::getNumber(lastRemovedBody, "account_count"), std::optional<double>(0));
  AWAIT(empty, admin::handleAdminSubscriptions());
  AWAIT(emptyBody, empty.json());
  const auto* emptyAccounts = providerAccounts(emptyBody, "codex");
  ASSERT(emptyAccounts != nullptr);
  EXPECT(emptyAccounts->empty());
  const auto* emptyState = providerState(emptyBody, "codex");
  ASSERT(emptyState != nullptr);
  EXPECT(rt::get(*emptyState, "active_account_hash") && rt::get(*emptyState, "active_account_hash")->is_null());
}

ASYNC_TEST("subscription admin delete preserves a prune-to-empty selection and reports stale ids") {
  Fixture fixture;
  const rt::GlobalFetchOverride fetch(codexModelsFetch());
  AWAIT(added, admin::handleAdminSubscriptionsAdd(
                 jsonRequest("POST", "/admin/subscriptions/codex/accounts", codexAuthBody("acct-only")), "codex"));
  ASSERT_EQ(added.status(), 200);
  AWAIT(addedBody, added.json());
  const std::string selectionId = textField(*rt::get(addedBody, "account"), "selection_id");
  AWAIT(stored, sel::storeProviderSelection(fixture.kv, {selectionId}));
  ASSERT(stored.has_value());

  AWAIT(removed, admin::handleAdminSubscriptionsDelete("codex", selectionId));
  EXPECT_EQ(removed.status(), 200);
  AWAIT(removedBody, removed.json());
  const auto* stale = rt::getArray(removedBody, "stale_selection_ids");
  ASSERT(stale != nullptr);
  ASSERT_EQ(stale->size(), std::size_t(1));
  EXPECT_EQ(rt::getString((*stale)[0]), std::optional<std::string_view>(selectionId));
  AWAIT(reloaded, sel::loadProviderSelection(fixture.kv));
  ASSERT(reloaded.has_value());
  EXPECT_EQ(reloaded->provider_ids, (std::vector<std::string>{selectionId}));

  AWAIT(empty, admin::handleAdminSubscriptions());
  AWAIT(emptyBody, empty.json());
  const auto* accounts = providerAccounts(emptyBody, "codex");
  ASSERT(accounts != nullptr);
  EXPECT(accounts->empty());
}

ASYNC_TEST("Claude Code and Gemini subscription admin add routes hot-swap accounts") {
  Fixture fixture;
  {
    const rt::GlobalFetchOverride fetch(claudeModelsFetch());
    AWAIT(firstResponse, admin::handleAdminSubscriptionsAdd(
                           jsonRequest("POST", "/admin/subscriptions/claude_code/accounts",
                                       json::object{{"credential", "sk-ant-oat-claude-admin-one"}, {"label", "Claude Admin One"},
                                                    {"workspace_id", "wrkspc_01ErorW3iFLRvQy55cpNWtEt"}}),
                           "claude_code"));
    EXPECT_EQ(firstResponse.status(), 200);
    AWAIT(firstBody, firstResponse.json());
    EXPECT_EQ(rt::getNumber(firstBody, "account_count"), std::optional<double>(1));
    expectAccount(*rt::get(firstBody, "account"), "claude_code", textField(*rt::get(firstBody, "account"), "account_id"),
                  "Claude Admin One", "active", true, false);
    EXPECT_EQ(rt::getString(*rt::get(firstBody, "account"), "workspace_id"), std::optional<std::string_view>("wrkspc_01ErorW3iFLRvQy55cpNWtEt"));
    AWAIT(unrefreshable, admin::handleAdminSubscriptionsRefresh(
                           rt::Request("https://ai.ubq.fi/admin/subscriptions/claude_code/accounts/" +
                                       textField(*rt::get(firstBody, "account"), "account_id") + "/refresh"),
                           "claude_code", textField(*rt::get(firstBody, "account"), "account_id")));
    EXPECT_EQ(unrefreshable.status(), 409);
    AWAIT(unrefreshableBody, unrefreshable.json());
    EXPECT_EQ(rt::getString(unrefreshableBody, "error"), std::optional<std::string_view>("account_not_refreshable"));

    AWAIT(secondResponse, admin::handleAdminSubscriptionsAdd(
                            jsonRequest("POST", "/admin/subscriptions/claude_code/accounts",
                                        json::object{{"credential", "sk-ant-oat-claude-admin-two"}, {"label", "Claude Admin Two"}}),
                            "claude_code"));
    EXPECT_EQ(secondResponse.status(), 200);
    AWAIT(secondBody, secondResponse.json());
    EXPECT_EQ(rt::getNumber(secondBody, "account_count"), std::optional<double>(2));
    expectAccount(*rt::get(secondBody, "account"), "claude_code", textField(*rt::get(secondBody, "account"), "account_id"),
                  "Claude Admin Two", "standby", false, false);
  }

  AWAIT(geminiFirstResponse, admin::handleAdminSubscriptionsAdd(
                               jsonRequest("POST", "/admin/subscriptions/gemini/accounts",
                                           json::object{{"account_id", "gemini-admin-one"},
                                                        {"access_token", "gemini-admin-access-one"}, {"refresh_token", "gemini-admin-refresh-one"},
                                                        {"oauth_client_id", "gemini-admin-client-id-one"},
                                                        {"oauth_client_secret", "gemini-admin-client-secret-one"}}),
                               "gemini"));
  EXPECT_EQ(geminiFirstResponse.status(), 200);
  AWAIT(geminiFirstBody, geminiFirstResponse.json());
  EXPECT_EQ(rt::getNumber(geminiFirstBody, "account_count"), std::optional<double>(1));
  const json::value& geminiFirstAccount = *rt::get(geminiFirstBody, "account");
  EXPECT_EQ(rt::getString(geminiFirstAccount, "provider"), std::optional<std::string_view>("gemini"));
  EXPECT_EQ(rt::getString(geminiFirstAccount, "state"), std::optional<std::string_view>("active"));
  AWAIT(geminiRoster, gem::loadGeminiSubscriptionRoster(fixture.kv, gem::geminiSubscriptionEnvironment(), NOW));
  ASSERT_EQ(geminiRoster.accounts.size(), std::size_t(1));
  EXPECT_EQ(geminiRoster.accounts[0].credential.oauth_client_id, std::optional<std::string>("gemini-admin-client-id-one"));
  EXPECT_EQ(geminiRoster.accounts[0].credential.oauth_client_secret, std::optional<std::string>("gemini-admin-client-secret-one"));
  AWAIT(partialClient, admin::handleAdminSubscriptionsAdd(
                         jsonRequest("POST", "/admin/subscriptions/gemini/accounts",
                                     json::object{{"account_id", "gemini-partial"}, {"access_token", "gemini-partial-access"},
                                                  {"oauth_client_id", "gemini-partial-client"}}),
                         "gemini"));
  EXPECT_EQ(partialClient.status(), 400);

  AWAIT(geminiSecondResponse, admin::handleAdminSubscriptionsAdd(
                                jsonRequest("POST", "/admin/subscriptions/gemini/accounts",
                                            json::object{{"access_token", "gemini-admin-access-two"}, {"refresh_token", "gemini-admin-refresh-two"},
                                                         {"email", "gemini-two@example.com"}, {"label", "Gemini Admin Two"}}),
                                "gemini"));
  EXPECT_EQ(geminiSecondResponse.status(), 200);
  AWAIT(geminiSecondBody, geminiSecondResponse.json());
  EXPECT_EQ(rt::getNumber(geminiSecondBody, "account_count"), std::optional<double>(2));
  expectAccount(*rt::get(geminiSecondBody, "account"), "gemini", "gemini-two@example.com", "Gemini Admin Two", "standby", false, true);
  expectNoSecrets(geminiFirstBody, {"gemini-admin-access-one", "gemini-admin-refresh-one", "gemini-admin-client-secret-one"});
}

ASYNC_TEST("provider selection GET prunes stale provider subscription ids and lists every provider") {
  Fixture fixture;
  AWAIT(claudeAccount, addClaude(fixture.kv, "sk-ant-oat-selection-live", "Selection Claude"));
  AWAIT(geminiAccount, addGemini(fixture.kv, "selection-gemini-live", "Selection Gemini"));
  ASSERT(geminiAccount.has_value());
  AWAIT(claudeHash, sel::codexSubscriptionHash(claudeAccount.account_id));
  const std::string liveClaude = sel::subscriptionSelectionId("claude_code", claudeHash);
  const std::string staleClaude = sel::subscriptionSelectionId("claude_code", std::string(64, 'c'));
  const std::string liveGemini = geminiAccount->selection_id;
  const std::string staleGemini = sel::subscriptionSelectionId("gemini", std::string(64, 'd'));
  AWAIT(stored, sel::storeProviderSelection(fixture.kv, {"surplus", staleClaude, liveClaude, staleGemini, liveGemini}));
  ASSERT(stored.has_value());

  codex_admin::CatalogDependencies dependencies;
  dependencies.buildCatalog = [] { return rt::fulfilledTask(selectionCatalog()); };
  AWAIT(response, codex_admin::handleAdminProviderSelectionGet(dependencies));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  const auto* providers = rt::getArray(body.at("data"), "providers");
  ASSERT(providers != nullptr);
  for (const json::value& row : *providers) {
    EXPECT(rowSubscriptions(row) != nullptr);
    const std::string id = textField(row, "id");
    if (id == "claude_code" || id == "gemini") {
      const json::array* subscriptions = rowSubscriptions(row);
      ASSERT(subscriptions != nullptr);
      ASSERT_EQ(subscriptions->size(), std::size_t(1));
      EXPECT_EQ(rt::getString((*subscriptions)[0], "id"),
                std::optional<std::string_view>(id == "claude_code" ? liveClaude : liveGemini));
      EXPECT_EQ(rt::getString((*subscriptions)[0], "label"),
                std::optional<std::string_view>(id == "claude_code" ? "Selection Claude" : "Selection Gemini"));
      EXPECT_EQ(rt::getString((*subscriptions)[0], "state"), std::optional<std::string_view>("active"));
      EXPECT_EQ(rt::getBool((*subscriptions)[0], "active"), std::optional<bool>(true));
    }
  }
  AWAIT(pruned, sel::loadProviderSelection(fixture.kv));
  ASSERT(pruned.has_value());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), staleClaude) == pruned->provider_ids.end());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), staleGemini) == pruned->provider_ids.end());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), liveClaude) != pruned->provider_ids.end());
  EXPECT(std::find(pruned->provider_ids.begin(), pruned->provider_ids.end(), liveGemini) != pruned->provider_ids.end());

  AWAIT(saved, codex_admin::handleAdminProviderSelectionSet(
                 jsonRequest("POST", "/admin/providers/selection", json::object{{"provider_ids", json::array{liveClaude, liveGemini, "surplus"}}})));
  EXPECT_EQ(saved.status(), 200);
  AWAIT(savedBody, saved.json());
  EXPECT_EQ(rt::getArray(savedBody, "provider_ids")->size(), std::size_t(3));
}

ASYNC_TEST("provider selection GET preserves a prune-to-empty selection and reports stale ids") {
  Fixture fixture;
  const std::string staleClaude = sel::subscriptionSelectionId("claude_code", std::string(64, 'e'));
  AWAIT(stored, sel::storeProviderSelection(fixture.kv, {staleClaude}));
  ASSERT(stored.has_value());

  codex_admin::CatalogDependencies dependencies;
  dependencies.buildCatalog = [] { return rt::fulfilledTask(selectionCatalog()); };
  AWAIT(response, codex_admin::handleAdminProviderSelectionGet(dependencies));
  EXPECT_EQ(response.status(), 200);
  AWAIT(body, response.json());
  const json::value& data = body.at("data");
  const auto* selection = rt::getObject(data, "selection");
  ASSERT(selection != nullptr);
  const auto* ids = rt::getArray(*selection, "provider_ids");
  ASSERT(ids != nullptr);
  ASSERT_EQ(ids->size(), std::size_t(1));
  EXPECT_EQ(rt::getString((*ids)[0]), std::optional<std::string_view>(staleClaude));
  const auto* stale = rt::getArray(data, "stale_selection_ids");
  ASSERT(stale != nullptr);
  ASSERT_EQ(stale->size(), std::size_t(1));
  EXPECT_EQ(rt::getString((*stale)[0]), std::optional<std::string_view>(staleClaude));
  EXPECT_EQ(rt::getBool(data, "filter_active"), std::optional<bool>(true));

  AWAIT(reloaded, sel::loadProviderSelection(fixture.kv));
  ASSERT(reloaded.has_value());
  EXPECT_EQ(reloaded->provider_ids, (std::vector<std::string>{staleClaude}));
}

ASYNC_TEST("subscription admin routes require authentication and return typed 404s") {
  t2PublicAssets();
  Fixture fixture;
  AWAIT(unauthenticated, uos::handler::index::handler(getRequest("/admin/subscriptions")));
  EXPECT_EQ(unauthenticated.status(), 401);
  AWAIT(unauthenticatedBody, unauthenticated.json());
  EXPECT_EQ(rt::getString(*rt::getObject(unauthenticatedBody, "error"), "code"), std::optional<std::string_view>("invalid_api_key"));

  uos::config::config.adminTokens.insert(ADMIN_TOKEN);
  AWAIT(authenticated, uos::handler::index::handler(getRequest("/admin/subscriptions", ADMIN_TOKEN)));
  EXPECT_EQ(authenticated.status(), 200);
  AWAIT(authenticatedBody, authenticated.json());
  for (const std::string_view provider : sub::SUBSCRIPTION_PROVIDER_IDS) EXPECT(providerState(authenticatedBody, provider) != nullptr);

  AWAIT(unknownProvider, uos::handler::index::handler(
                            jsonRequest("POST", "/admin/subscriptions/not-a-provider/accounts", json::object{}, ADMIN_TOKEN)));
  EXPECT_EQ(unknownProvider.status(), 404);
  AWAIT(unknownProviderBody, unknownProvider.json());
  EXPECT_EQ(rt::getString(unknownProviderBody, "error"), std::optional<std::string_view>("unknown_provider"));

  AWAIT(unknownAccount, uos::handler::index::handler(
                           jsonRequest("DELETE", "/admin/subscriptions/codex/accounts/not-an-account", nullptr, ADMIN_TOKEN)));
  EXPECT_EQ(unknownAccount.status(), 404);
  AWAIT(unknownAccountBody, unknownAccount.json());
  EXPECT_EQ(rt::getString(unknownAccountBody, "error"), std::optional<std::string_view>("unknown_account"));

  AWAIT(unknownAction, uos::handler::index::handler(
                          jsonRequest("POST", "/admin/subscriptions/codex/accounts/not-an-account/not-an-action", json::object{}, ADMIN_TOKEN)));
  EXPECT_EQ(unknownAction.status(), 404);
  AWAIT(unknownActionBody, unknownAction.json());
  EXPECT_EQ(rt::getString(unknownActionBody, "error"), std::optional<std::string_view>("unknown_provider"));
}

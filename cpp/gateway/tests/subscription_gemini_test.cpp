// Links: src/subscription/gemini.cpp src/subscription/types.cpp src/subscription/lease.cpp src/provider/selection.cpp src/kv.cpp src/utils.cpp
// Gemini/Antigravity N-account roster: legacy import, hot swap, sticky serial
// selection, durable failover evidence, selection pruning and refresh lineage.
#include "uos/provider/selection.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/kv.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/subscription/gemini.hpp"
#include "uos/subscription/lease.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace rt = uos::rt;
namespace json = uos::json;
namespace gem = uos::subscription::gemini;
namespace sub = uos::subscription;
namespace sel = uos::provider::selection;
#define AWAIT(name, expression) auto name##Task = (expression); auto name = co_await std::move(name##Task)

namespace {
  constexpr double NOW = 1'800'000'000'000;

  std::string scratchRoot() {
    const auto tmp = rt::env::get("TMPDIR");
    return tmp && !tmp->empty() ? *tmp : std::string("/tmp");
  }

  struct Fixture {
    std::string root = rt::fs::mkdtempSync(scratchRoot() + "/subscription-gemini-");
    std::string home = root + "/home";
    std::string state = home + "/.gemini/antigravity-cli";
    std::string token_path = state + "/antigravity-oauth-token";
    std::string client_path = state + "/oauth-client.json";

    explicit Fixture(bool with_token = false) {
      rt::fs::mkdirSync(home, {.recursive = true, .mode = 0700});
      rt::fs::mkdirSync(state, {.recursive = true, .mode = 0700});
      if (with_token) writeToken("cli-access-token", "cli-refresh-lineage", NOW + 3'600'000);
    }
    ~Fixture() { rt::fs::rmSync(root, {.recursive = true, .force = true}); }

    void writeToken(std::string access, std::string refresh, double expiry, std::string email = "owner@example.com") {
      json::object token{{"access_token", std::move(access)}, {"refresh_token", std::move(refresh)}, {"token_type", "Bearer"},
        {"expiry", rt::Date(expiry).toISOString()}, {"expires_in", rt::makeNumber((expiry - NOW) / 1000)}};
      json::object document{{"token", std::move(token)}, {"auth_method", "consumer"}, {"id_token_email", std::move(email)}};
      rt::fs::writeFileSync(token_path, rt::jsonStringify(json::value(document)), {.flag = "w", .mode = 0600});
    }

    void writeOAuthClient(std::string id = "client.apps.googleusercontent.com", std::string secret = "client-secret-sentinel") {
      json::object document{{"client_id", std::move(id)}, {"client_secret", std::move(secret)}};
      rt::fs::writeFileSync(client_path, rt::jsonStringify(json::value(document)), {.flag = "w", .mode = 0600});
    }

    json::object readToken() const {
      const auto document = rt::jsonParse(rt::fs::readFileSync(token_path, "utf8"));
      const auto* token = rt::getObject(document, "token");
      if (!token) return {};
      return *token;
    }
  };

  gem::GeminiSubscriptionEnvironment environment(const Fixture& fixture, bool oauth = false) {
    gem::GeminiSubscriptionEnvironment value{.home = fixture.home};
    if (oauth) {
      value.oauth_client_id = "client.apps.googleusercontent.com";
      value.oauth_client_secret = "client-secret-sentinel";
    }
    return value;
  }

  std::shared_ptr<rt::MemoryKv> memoryKv() { return std::make_shared<rt::MemoryKv>([] { return NOW; }); }

  json::value oauthAccount(std::string id, std::string access, std::string refresh, double expiry, std::string label = {}) {
    json::object value{{"account_id", std::move(id)}, {"access_token", std::move(access)}, {"refresh_token", std::move(refresh)},
      {"expiry_ms", rt::makeNumber(expiry)}};
    if (!label.empty()) value["label"] = std::move(label);
    return json::value(std::move(value));
  }

  const gem::GeminiSelectedAccount* selectedAccount(const gem::GeminiSubscriptionSelection& selection) {
    return std::get_if<gem::GeminiSelectedAccount>(&selection.outcome);
  }

  bool contains(const std::string& text, std::string_view needle) { return text.find(needle) != std::string::npos; }
}

ASYNC_TEST("Gemini subscription reports a valid empty pool without creating a tombstone") {
  Fixture fixture;
  auto kv = memoryKv();
  AWAIT(views, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW));
  EXPECT(views.empty());
  AWAIT(selection, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW));
  EXPECT(std::holds_alternative<sub::NoAccounts>(selection.outcome));
  EXPECT(!selection.roster_initialized);
  AWAIT(entry, kv->get(gem::geminiSubscriptionRosterKey()));
  EXPECT(!entry.versionstamp.has_value());
}

ASYNC_TEST("Gemini subscription imports a legacy CLI account once and preserves an empty tombstone") {
  Fixture fixture(true);
  auto kv = memoryKv();
  AWAIT(views, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW));
  ASSERT(views.size() == 1);
  EXPECT_EQ(views[0].provider, sub::SubscriptionProvider::gemini);
  EXPECT_EQ(views[0].account_id, "cli-shared");
  EXPECT_EQ(views[0].source, std::optional<std::string>("cli-shared"));
  EXPECT_EQ(views[0].reason, std::optional<std::string>("gemini_oauth_client_missing"));
  EXPECT(views[0].active);
  AWAIT(selection, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW));
  const auto* selected = selectedAccount(selection);
  ASSERT(selected != nullptr);
  EXPECT_EQ(selected->credential.access_token, "cli-access-token");
  EXPECT_EQ(selected->credential.refresh_token, "cli-refresh-lineage");
  EXPECT(selection.roster_initialized);

  AWAIT(removed, gem::removeGeminiSubscription(kv, environment(fixture), "cli-shared", NOW + 1));
  EXPECT(removed);
  AWAIT(entry, kv->get(gem::geminiSubscriptionRosterKey()));
  EXPECT(entry.versionstamp.has_value());
  AWAIT(after_remove, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 2));
  EXPECT(after_remove.empty());
  fixture.writeToken("replacement-access", "replacement-refresh", NOW + 7'200'000);
  AWAIT(after_rewrite, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 3));
  EXPECT(after_rewrite.empty());
  AWAIT(empty_selection, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 4));
  EXPECT(std::holds_alternative<sub::NoAccounts>(empty_selection.outcome));
  EXPECT(empty_selection.roster_initialized);
}

ASYNC_TEST("Gemini subscription adopts a legacy account to KV and reports precise missing reasons") {
  Fixture fixture(true);
  auto kv = memoryKv();
  AWAIT(first, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW));
  ASSERT_EQ(first.size(), std::size_t(1));
  EXPECT_EQ(first[0].source, std::optional<std::string>("cli-shared"));
  EXPECT_EQ(first[0].reason, std::optional<std::string>("gemini_oauth_client_missing"));

  fixture.writeOAuthClient();
  AWAIT(adopted, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 1));
  ASSERT_EQ(adopted.size(), std::size_t(1));
  EXPECT_EQ(adopted[0].source, std::optional<std::string>("kv"));
  EXPECT(!adopted[0].reason.has_value());
  AWAIT(roster, gem::loadGeminiSubscriptionRoster(kv, environment(fixture), NOW + 2));
  ASSERT_EQ(roster.accounts.size(), std::size_t(1));
  EXPECT_EQ(roster.accounts[0].credential.source, "kv");
  EXPECT_EQ(roster.accounts[0].credential.oauth_client_id, std::optional<std::string>("client.apps.googleusercontent.com"));
  EXPECT_EQ(roster.accounts[0].credential.oauth_client_secret, std::optional<std::string>("client-secret-sentinel"));
  EXPECT(!roster.accounts[0].credential.token_file_path.has_value());
  EXPECT_EQ(roster.accounts[0].source_transition_reason, "cli_shared_adopted");

  rt::fs::rmSync(fixture.token_path);
  AWAIT(after_remove, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 3));
  ASSERT_EQ(after_remove.size(), std::size_t(1));
  EXPECT_EQ(after_remove[0].source, std::optional<std::string>("kv"));
  EXPECT(!after_remove[0].reason.has_value());
  AWAIT(selection, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 4));
  ASSERT(selectedAccount(selection) != nullptr);
  EXPECT_EQ(selectedAccount(selection)->credential.oauth_client_secret, std::optional<std::string>("client-secret-sentinel"));
}

ASYNC_TEST("Gemini subscription keeps a cli-shared account when its credential file disappears") {
  Fixture fixture(true);
  auto kv = memoryKv();
  AWAIT(first, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW));
  ASSERT_EQ(first.size(), std::size_t(1));
  rt::fs::rmSync(fixture.token_path);
  AWAIT(missing, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 1));
  ASSERT_EQ(missing.size(), std::size_t(1));
  EXPECT_EQ(missing[0].source, std::optional<std::string>("cli-shared"));
  EXPECT_EQ(missing[0].reason, std::optional<std::string>("gemini_credential_file_missing"));
  AWAIT(selection, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 2));
  ASSERT(selectedAccount(selection) != nullptr);
  EXPECT_EQ(selectedAccount(selection)->credential.access_token, "cli-access-token");
}

ASYNC_TEST("Gemini subscription supports one, two and three account sticky selection") {
  Fixture fixture;
  auto kv = memoryKv();
  AWAIT(one, gem::upsertGeminiSubscription(kv, environment(fixture),
    oauthAccount("one", "access-one", "refresh-one", NOW + 3'600'000, "One"), NOW));
  ASSERT(one.has_value());
  EXPECT_EQ(one->account_id, "one");
  AWAIT(single, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 1));
  const auto* singleSelected = selectedAccount(single);
  ASSERT(singleSelected != nullptr);
  EXPECT_EQ(singleSelected->account_id, "one");

  AWAIT(two, gem::upsertGeminiSubscription(kv, environment(fixture),
    oauthAccount("two", "access-two", "refresh-two", NOW + 3'600'000, "Two"), NOW + 2));
  AWAIT(three, gem::upsertGeminiSubscription(kv, environment(fixture),
    oauthAccount("three", "access-three", "refresh-three", NOW + 3'600'000, "Three"), NOW + 3));
  ASSERT(two.has_value());
  ASSERT(three.has_value());
  AWAIT(views, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 4));
  ASSERT(views.size() == 3);
  EXPECT_EQ(views[0].account_id, "one");
  EXPECT(views[0].active);
  EXPECT_EQ(views[1].state, sub::SubscriptionState::standby);
  EXPECT_EQ(views[2].state, sub::SubscriptionState::standby);

  AWAIT(sticky, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 5));
  ASSERT(selectedAccount(sticky) != nullptr);
  EXPECT_EQ(selectedAccount(sticky)->account_id, "one");

  AWAIT(activated, gem::activateGeminiSubscription(kv, environment(fixture), "two", NOW + 6));
  EXPECT(activated);
  AWAIT(second, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 7));
  ASSERT(selectedAccount(second) != nullptr);
  EXPECT_EQ(selectedAccount(second)->account_id, "two");

  const auto hashThree = views[2].account_hash;
  AWAIT(narrowed_store, sel::storeProviderSelection(kv, {"gemini:" + hashThree}));
  ASSERT(narrowed_store.has_value());
  AWAIT(narrowed, gem::selectGeminiSubscription(kv, environment(fixture), narrowed_store, NOW + 8));
  ASSERT(selectedAccount(narrowed) != nullptr);
  EXPECT_EQ(selectedAccount(narrowed)->account_id, "three");
  AWAIT(activate_ineligible, gem::activateGeminiSubscription(kv, environment(fixture), "two", NOW + 9));
  EXPECT(activate_ineligible);
  AWAIT(still_narrowed, gem::selectGeminiSubscription(kv, environment(fixture), narrowed_store, NOW + 10));
  ASSERT(selectedAccount(still_narrowed) != nullptr);
  EXPECT_EQ(selectedAccount(still_narrowed)->account_id, "three");
}

ASYNC_TEST("Gemini subscription failover, disable, remove and stale selection pruning are durable") {
  Fixture fixture;
  auto kv = memoryKv();
  AWAIT(first, gem::upsertGeminiSubscription(kv, environment(fixture),
    oauthAccount("first", "access-first", "refresh-first", NOW + 3'600'000, "First"), NOW));
  AWAIT(second, gem::upsertGeminiSubscription(kv, environment(fixture),
    oauthAccount("second", "access-second", "refresh-second", NOW + 3'600'000, "Second"), NOW + 1));
  ASSERT(first.has_value());
  ASSERT(second.has_value());
  const std::string first_hash = first->account_hash;
  const std::string second_hash = second->account_hash;

  AWAIT(activated, gem::activateGeminiSubscription(kv, environment(fixture), "second", NOW + 2));
  EXPECT(activated);
  AWAIT(on_second, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 3));
  ASSERT(selectedAccount(on_second) != nullptr);
  EXPECT_EQ(selectedAccount(on_second)->account_id, "second");

  AWAIT(exhausted, gem::markGeminiAccountExhausted(kv, environment(fixture), second_hash, NOW + 60'000, NOW + 4));
  EXPECT(exhausted);
  AWAIT(failover, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 5));
  ASSERT(selectedAccount(failover) != nullptr);
  EXPECT_EQ(selectedAccount(failover)->account_id, "first");
  AWAIT(after_failover, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 6));
  ASSERT(after_failover.size() == 2);
  EXPECT_EQ(after_failover[1].state, sub::SubscriptionState::exhausted);
  EXPECT_EQ(after_failover[1].retry_at_ms, std::optional<double>(NOW + 60'000));
  EXPECT_EQ(after_failover[0].active, true);

  AWAIT(invalid, gem::markGeminiAccountInvalid(kv, environment(fixture), first_hash, NOW + 7));
  EXPECT(invalid);
  AWAIT(none, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 8));
  EXPECT(std::holds_alternative<sub::AllUnavailable>(none.outcome));

  AWAIT(disabled, gem::setGeminiSubscriptionDisabled(kv, environment(fixture), first_hash, true, NOW + 9));
  EXPECT(disabled);
  AWAIT(disabled_views, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 10));
  bool first_disabled = false;
  for (const auto& view : disabled_views) first_disabled = first_disabled || (view.account_hash == first_hash && view.disabled);
  EXPECT(first_disabled);

  AWAIT(cleared, gem::clearGeminiAccountEvidence(kv, environment(fixture), second_hash, NOW + 11));
  EXPECT(cleared);
  AWAIT(second_again, gem::selectGeminiSubscription(kv, environment(fixture), std::nullopt, NOW + 12));
  ASSERT(selectedAccount(second_again) != nullptr);
  EXPECT_EQ(selectedAccount(second_again)->account_id, "second");

  AWAIT(stored, sel::storeProviderSelection(kv, {"gemini:" + first_hash, "gemini:" + second_hash}));
  ASSERT(stored.has_value());
  AWAIT(remove_first, gem::removeGeminiSubscription(kv, environment(fixture), first_hash, NOW + 13));
  EXPECT(remove_first);
  AWAIT(pruned_first, sel::loadProviderSelection(kv));
  ASSERT(pruned_first.has_value());
  const std::vector<std::string> expected_after_first{"gemini:" + second_hash};
  EXPECT_EQ(pruned_first->provider_ids, expected_after_first);
  AWAIT(remove_second, gem::removeGeminiSubscription(kv, environment(fixture), second_hash, NOW + 14));
  EXPECT(remove_second);
  AWAIT(pruned_empty, sel::loadProviderSelection(kv));
  ASSERT(pruned_empty.has_value());
  EXPECT(pruned_empty->provider_ids.empty());
  AWAIT(empty, gem::listGeminiSubscriptionViews(kv, environment(fixture), NOW + 15));
  EXPECT(empty.empty());
}

ASYNC_TEST("Gemini subscription views never expose credential material") {
  Fixture fixture;
  auto kv = memoryKv();
  AWAIT(upsert, gem::upsertGeminiSubscription(kv, environment(fixture, true),
    oauthAccount("private", "access-token-sentinel", "refresh-token-sentinel", NOW + 3'600'000, "Private"), NOW));
  ASSERT(upsert.has_value());
  AWAIT(views, gem::listGeminiSubscriptionViews(kv, environment(fixture, true), NOW + 1));
  ASSERT(views.size() == 1);
  const std::string encoded = rt::jsonStringify(views[0].toJson());
  EXPECT(!contains(encoded, "access-token-sentinel"));
  EXPECT(!contains(encoded, "refresh-token-sentinel"));
  EXPECT(!contains(encoded, "client-secret-sentinel"));
  EXPECT_EQ(views[0].selection_id, "gemini:" + views[0].account_hash);
  EXPECT_EQ(views[0].source, std::optional<std::string>("kv"));
}

ASYNC_TEST("Gemini refresh lease is exclusive and refresh completion persists only to KV") {
  Fixture fixture(true);
  fixture.writeOAuthClient();
  auto kv = memoryKv();
  const auto env = environment(fixture);
  AWAIT(views, gem::listGeminiSubscriptionViews(kv, env, NOW));
  ASSERT(views.size() == 1);
  EXPECT_EQ(views[0].source, std::optional<std::string>("kv"));
  AWAIT(selection, gem::selectGeminiSubscription(kv, env, std::nullopt, NOW + 1));
  const auto* selected = selectedAccount(selection);
  ASSERT(selected != nullptr);
  const rt::KvKey lease_key = sub::refreshLeaseKey(sub::SubscriptionProvider::gemini, selected->account_hash);
  AWAIT(claim, sub::claimRefreshLease(kv, lease_key, "owner-one", selected->credential_version, NOW + 2));
  EXPECT(claim);
  AWAIT(contended, sub::claimRefreshLease(kv, lease_key, "owner-two", selected->credential_version, NOW + 3));
  EXPECT(!contended);

  AWAIT(finished, gem::finishGeminiSubscriptionRefresh(kv, env, selected->account_hash, selected->credential_version,
    "refreshed-access", "rotated-refresh", NOW + 5'400'000, NOW + 4));
  EXPECT(finished.updated);
  EXPECT_EQ(fixture.readToken().at("access_token").get_string(), "cli-access-token");
  EXPECT_EQ(fixture.readToken().at("refresh_token").get_string(), "cli-refresh-lineage");

  AWAIT(released_wrong, sub::releaseRefreshLease(kv, lease_key, "owner-two"));
  EXPECT(!released_wrong);
  AWAIT(released, sub::releaseRefreshLease(kv, lease_key, "owner-one"));
  EXPECT(released);

  AWAIT(after_mixed, gem::selectGeminiSubscription(kv, env, std::nullopt, NOW + 5));
  const auto* current = selectedAccount(after_mixed);
  ASSERT(current != nullptr);
  EXPECT_EQ(current->credential.access_token, "refreshed-access");
  EXPECT_EQ(current->credential.refresh_token, "rotated-refresh");
  AWAIT(roster, gem::loadGeminiSubscriptionRoster(kv, env, NOW + 6));
  ASSERT_EQ(roster.accounts.size(), std::size_t(1));
  EXPECT_EQ(roster.accounts[0].credential.access_token, "refreshed-access");
  EXPECT_EQ(roster.accounts[0].credential.refresh_token, "rotated-refresh");
  EXPECT(!roster.accounts[0].credential.token_file_path.has_value());

  AWAIT(stale, gem::finishGeminiSubscriptionRefresh(kv, env, selected->account_hash, selected->credential_version,
    "stale-access", std::nullopt, NOW + 6'000'000, NOW + 7));
  EXPECT(!stale.updated);
  EXPECT_EQ(fixture.readToken().at("access_token").get_string(), "cli-access-token");
}

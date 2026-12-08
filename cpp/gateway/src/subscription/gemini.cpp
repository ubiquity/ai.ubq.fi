#include "uos/subscription/gemini.hpp"

#include "uos/kv.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/process.hpp"
#include "uos/rt/string.hpp"
#include "uos/subscription/lease.hpp"
#include "uos/subscription/pool.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uos::subscription::gemini {
  namespace {
    constexpr double GEMINI_REFRESH_MARGIN_MS = 120'000;
    constexpr std::size_t MAX_TEXT_BYTES = 256;
    constexpr std::size_t MAX_CLIENT_ID_BYTES = 4 * 1024;
    constexpr std::size_t MAX_SECRET_BYTES = 16 * 1024;
    constexpr rt::KvGetOptions STRONG_READ{.consistency = rt::KvConsistencyLevel::strong};

    struct LoadedRoster {
      GeminiSubscriptionRoster roster{};
      rt::KvEntryMaybe<> entry{};
    };

    bool finiteNonnegative(double value) { return std::isfinite(value) && value >= 0; }

    bool validText(std::string_view value, std::size_t maxBytes) {
      if (value.empty() || value.size() > maxBytes) return false;
      for (const char raw : value) {
        const auto byte = static_cast<unsigned char>(raw);
        if (byte < 0x20 || byte == 0x7f) return false;
      }
      return true;
    }

    std::optional<std::string> textValue(const json::value* value, std::size_t maxBytes = MAX_TEXT_BYTES) {
      if (!value || !value->is_string()) return std::nullopt;
      const std::string text = rt::trim(value->get_string());
      if (text.empty() || text.size() > maxBytes) return std::nullopt;
      if (!validText(text, maxBytes)) return std::nullopt;
      return text;
    }

    bool validIdentifier(std::string_view value) {
      if (value.empty() || value.size() > MAX_TEXT_BYTES) return false;
      for (const char raw : value) {
        const auto byte = static_cast<unsigned char>(raw);
        if (byte < 0x20 || byte == 0x7f) return false;
      }
      return true;
    }

    bool isHash(std::string_view value) {
      if (value.size() != 64) return false;
      for (const char byte : value)
        if (!((byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f'))) return false;
      return true;
    }

    json::value optionalStringJson(const std::optional<std::string>& value) {
      return value ? json::value(*value) : json::value(nullptr);
    }

    std::optional<double> expiryFromJson(const json::value* value) {
      if (!value) return std::nullopt;
      if (rt::isNumber(*value)) {
        const double number = rt::toNumber(*value);
        if (!finiteNonnegative(number)) return std::nullopt;
        return number < 10'000'000'000.0 ? number * 1000.0 : number;
      }
      if (value->is_string()) {
        const double parsed = rt::Date::parse(value->get_string());
        if (std::isfinite(parsed) && parsed >= 0) return parsed;
      }
      return std::nullopt;
    }

    std::optional<GeminiSubscriptionCredential> credentialFromJson(const json::value* value) {
      const json::object* object = value && value->is_object() ? &value->as_object() : nullptr;
      if (!object) return std::nullopt;
      GeminiSubscriptionCredential credential;
      const auto access = textValue(rt::get(*object, "access_token"), 16 * 1024);
      const auto refresh = textValue(rt::get(*object, "refresh_token"), 16 * 1024);
      const auto expiry = rt::getNumber(*object, "expiry_ms");
      if (!access || access->empty() || (expiry && !finiteNonnegative(*expiry))) return std::nullopt;
      credential.access_token = *access;
      if (refresh) credential.refresh_token = *refresh;
      credential.expiry_ms = expiry.value_or(0);
      const auto clientId = textValue(rt::get(*object, "oauth_client_id"), MAX_CLIENT_ID_BYTES);
      const auto clientSecret = textValue(rt::get(*object, "oauth_client_secret"), MAX_SECRET_BYTES);
      if (clientId && clientSecret) {
        credential.oauth_client_id = *clientId;
        credential.oauth_client_secret = *clientSecret;
      }
      if (const auto email = textValue(rt::get(*object, "email"))) credential.email = *email;
      if (const auto label = textValue(rt::get(*object, "label"))) credential.label = *label;
      if (const auto source = textValue(rt::get(*object, "source"), 32)) credential.source = *source;
      if (const auto path = textValue(rt::get(*object, "token_file_path"), 4096)) credential.token_file_path = *path;
      if (credential.source != "kv" && credential.source != "cli-shared") return std::nullopt;
      if (credential.source == "cli-shared" && !credential.token_file_path) return std::nullopt;
      if (credential.source == "kv") credential.token_file_path.reset();
      return credential;
    }

    json::value credentialToJson(const GeminiSubscriptionCredential& credential) {
      json::object out{
        {"access_token", credential.access_token},
        {"refresh_token", credential.refresh_token},
        {"expiry_ms", rt::makeNumber(credential.expiry_ms)},
        {"oauth_client_id", optionalStringJson(credential.oauth_client_id)},
        {"oauth_client_secret", optionalStringJson(credential.oauth_client_secret)},
        {"email", credential.email},
        {"label", credential.label},
        {"source", credential.source},
        {"token_file_path", optionalStringJson(credential.token_file_path)},
      };
      return json::value(std::move(out));
    }

    std::optional<GeminiAccountEvidence> evidenceFromJson(const json::value* value) {
      GeminiAccountEvidence evidence;
      if (!value || value->is_null()) return evidence;
      if (!value->is_object()) return std::nullopt;
      const auto& object = value->as_object();
      if (const auto* raw = rt::get(object, "exhausted_until_ms")) {
        if (raw->is_null()) evidence.exhausted_until_ms.reset();
        else if (rt::isNumber(*raw) && finiteNonnegative(rt::toNumber(*raw))) evidence.exhausted_until_ms = rt::toNumber(*raw);
        else return std::nullopt;
      }
      if (const auto* raw = rt::get(object, "invalid_for_credential_version")) {
        if (raw->is_null()) evidence.invalid_for_credential_version.reset();
        else if (const auto text = textValue(raw)) evidence.invalid_for_credential_version = *text;
        else return std::nullopt;
      }
      return evidence;
    }

    json::value evidenceToJson(const GeminiAccountEvidence& evidence) {
      json::object out;
      if (evidence.exhausted_until_ms) out["exhausted_until_ms"] = rt::makeNumber(*evidence.exhausted_until_ms);
      else out["exhausted_until_ms"] = json::value(nullptr);
      out["invalid_for_credential_version"] = optionalStringJson(evidence.invalid_for_credential_version);
      return json::value(std::move(out));
    }

    std::optional<GeminiSubscriptionAccount> accountFromJson(const json::value& value) {
      if (!value.is_object()) return std::nullopt;
      const auto& object = value.as_object();
      const auto accountId = textValue(rt::get(object, "account_id"));
      const auto accountHash = textValue(rt::get(object, "account_hash"), 64);
      const auto credentialVersion = textValue(rt::get(object, "credential_version"), 64);
      if (!accountId || !accountHash || !isHash(*accountHash) || !credentialVersion) return std::nullopt;
      const auto credential = credentialFromJson(rt::get(object, "credential"));
      if (!credential) return std::nullopt;
      GeminiSubscriptionAccount account;
      account.account_id = *accountId;
      account.account_hash = *accountHash;
      account.credential_version = *credentialVersion;
      account.credential = *credential;
      account.label = textValue(rt::get(object, "label")).value_or(account.credential.label.empty() ? account.account_id : account.credential.label);
      const auto revision = rt::getNumber(object, "revision");
      const auto updated = rt::getNumber(object, "updated_at_ms");
      if ((revision && (!finiteNonnegative(*revision) || !rt::Number::isSafeInteger(*revision))) ||
          (updated && !finiteNonnegative(*updated)))
        return std::nullopt;
      account.revision = revision ? static_cast<std::uint64_t>(*revision) : 0;
      account.disabled = rt::getBool(object, "disabled").value_or(false);
      account.updated_at_ms = updated.value_or(0);
      if (const auto* reason = rt::get(object, "source_transition_reason"))
        if (const auto text = textValue(reason, 64)) account.source_transition_reason = *text;
      if (const auto* raw = rt::get(object, "evidence")) {
        const auto evidence = evidenceFromJson(raw);
        if (!evidence) return std::nullopt;
        account.evidence = *evidence;
      }
      return account;
    }

    json::value accountToJson(const GeminiSubscriptionAccount& account) {
      json::object out{
        {"account_id", account.account_id},
        {"account_hash", account.account_hash},
        {"label", account.label},
        {"credential_version", account.credential_version},
        {"credential", credentialToJson(account.credential)},
        {"revision", rt::makeNumber(static_cast<double>(account.revision))},
        {"disabled", account.disabled},
        {"updated_at_ms", rt::makeNumber(account.updated_at_ms)},
        {"source_transition_reason", account.source_transition_reason},
        {"evidence", evidenceToJson(account.evidence)},
      };
      return json::value(std::move(out));
    }

    std::optional<GeminiSubscriptionRoster> rosterFromJson(const json::value& value) {
      if (!value.is_object()) return std::nullopt;
      const auto& object = value.as_object();
      const auto version = rt::getNumber(object, "v");
      if (!version || *version != 1) return std::nullopt;
      const auto* accounts = rt::getArray(object, "accounts");
      if (!accounts || accounts->size() > GEMINI_SUBSCRIPTION_MAX_ACCOUNTS) return std::nullopt;
      GeminiSubscriptionRoster roster;
      roster.generation = static_cast<std::uint64_t>(rt::getNumber(object, "generation").value_or(0));
      roster.active_generation = static_cast<std::uint64_t>(rt::getNumber(object, "active_generation").value_or(0));
      roster.updated_at_ms = rt::getNumber(object, "updated_at_ms").value_or(0);
      if (!finiteNonnegative(static_cast<double>(roster.generation)) || !finiteNonnegative(static_cast<double>(roster.active_generation)) ||
          !finiteNonnegative(roster.updated_at_ms))
        return std::nullopt;
      if (const auto* raw = rt::get(object, "active_account_hash")) {
        if (!raw->is_null()) {
          const auto hash = textValue(raw, 64);
          if (!hash || !isHash(*hash)) return std::nullopt;
          roster.active_account_hash = *hash;
        }
      }
      if (const auto* raw = rt::get(object, "active_transition_reason")) {
        if (!raw->is_null()) {
          const auto reason = textValue(raw);
          if (!reason) return std::nullopt;
          roster.active_transition_reason = *reason;
        }
      }
      std::set<std::string> ids;
      std::set<std::string> hashes;
      for (const auto& raw : *accounts) {
        const auto account = accountFromJson(raw);
        if (!account || !ids.insert(account->account_id).second || !hashes.insert(account->account_hash).second) return std::nullopt;
        roster.accounts.push_back(*account);
      }
      if (roster.active_account_hash && !hashes.contains(*roster.active_account_hash)) return std::nullopt;
      roster.initialized = true;
      return roster;
    }

    json::value rosterToJson(const GeminiSubscriptionRoster& roster) {
      json::array accounts;
      for (const auto& account : roster.accounts) accounts.push_back(accountToJson(account));
      json::object out{
        {"v", rt::makeNumber(1.0)},
        {"generation", rt::makeNumber(static_cast<double>(roster.generation))},
        {"accounts", std::move(accounts)},
        {"active_account_hash", optionalStringJson(roster.active_account_hash)},
        {"active_generation", rt::makeNumber(static_cast<double>(roster.active_generation))},
        {"active_transition_reason", roster.active_transition_reason},
        {"updated_at_ms", rt::makeNumber(roster.updated_at_ms)},
      };
      return json::value(std::move(out));
    }

    std::optional<std::string> cliTokenPath(const GeminiSubscriptionEnvironment& environment) {
      if (!environment.home || environment.home->empty()) return std::nullopt;
      return rt::path::join(*environment.home, ".gemini/antigravity-cli/antigravity-oauth-token");
    }

    bool ownerPrivateDirectory(const std::string& directory) {
      try {
        const auto info = rt::fs::lstatSync(directory);
        return info.isDirectory() && !info.isSymbolicLink() && info.uid == rt::process::getuid() && (info.mode & 077) == 0;
      } catch (...) {
        return false;
      }
    }

    bool ownerPrivateFile(const std::string& path) {
      try {
        const auto info = rt::fs::lstatSync(path);
        return info.isFile() && !info.isSymbolicLink() && info.uid == rt::process::getuid() && (info.mode & 077) == 0;
      } catch (...) {
        return false;
      }
    }

    std::optional<json::value> readCliDocument(const std::string& path) {
      if (!ownerPrivateFile(path)) return std::nullopt;
      try {
        json::value parsed = rt::jsonParse(rt::fs::readFileSync(path, "utf8"));
        if (!parsed.is_object() || !rt::getObject(parsed, "token")) return std::nullopt;
        return parsed;
      } catch (...) {
        return std::nullopt;
      }
    }

    struct OAuthClient {
      std::string id;
      std::string secret;
    };

    std::optional<OAuthClient> oauthClientFromEnvironment(const GeminiSubscriptionEnvironment& environment) {
      if (!environment.oauth_client_id || !environment.oauth_client_secret) return std::nullopt;
      if (!validText(*environment.oauth_client_id, MAX_CLIENT_ID_BYTES) || !validText(*environment.oauth_client_secret, MAX_SECRET_BYTES))
        return std::nullopt;
      return OAuthClient{*environment.oauth_client_id, *environment.oauth_client_secret};
    }

    std::optional<OAuthClient> readOAuthClientFile(const GeminiSubscriptionEnvironment& environment) {
      if (!environment.home || environment.home->empty()) return std::nullopt;
      const std::string directory = rt::path::join(*environment.home, ".gemini/antigravity-cli");
      if (!ownerPrivateDirectory(directory)) return std::nullopt;
      const std::string path = rt::path::join(directory, "oauth-client.json");
      if (!ownerPrivateFile(path)) return std::nullopt;
      try {
        const json::value parsed = rt::jsonParse(rt::fs::readFileSync(path, "utf8"));
        if (!parsed.is_object()) return std::nullopt;
        const auto id = textValue(rt::get(parsed, "client_id"), MAX_CLIENT_ID_BYTES);
        const auto secret = textValue(rt::get(parsed, "client_secret"), MAX_SECRET_BYTES);
        if (!id || !secret) return std::nullopt;
        return OAuthClient{*id, *secret};
      } catch (...) {
        return std::nullopt;
      }
    }

    std::optional<OAuthClient> readOAuthClient(const GeminiSubscriptionEnvironment& environment) {
      if (const auto stored = oauthClientFromEnvironment(environment)) return stored;
      return readOAuthClientFile(environment);
    }

    std::optional<GeminiSubscriptionCredential> readCliTokenDocument(const std::string& path) {
      if (!ownerPrivateDirectory(rt::path::dirname(path)) || !ownerPrivateFile(path)) return std::nullopt;
      const auto document = readCliDocument(path);
      if (!document) return std::nullopt;
      const auto* token = rt::getObject(*document, "token");
      if (!token) return std::nullopt;
      const auto access = textValue(rt::get(*token, "access_token"), MAX_SECRET_BYTES);
      if (!access) return std::nullopt;
      GeminiSubscriptionCredential credential;
      credential.access_token = *access;
      if (const auto refresh = textValue(rt::get(*token, "refresh_token"), MAX_SECRET_BYTES)) credential.refresh_token = *refresh;
      credential.expiry_ms = expiryFromJson(rt::get(*token, "expiry")).value_or(0);
      credential.source = "cli-shared";
      credential.token_file_path = path;
      if (const auto* email = rt::get(*document, "id_token_email")) credential.email = textValue(email).value_or("");
      if (credential.email.empty())
        if (const auto* email = rt::get(*document, "email")) credential.email = textValue(email).value_or("");
      if (credential.email.empty())
        if (const auto* email = rt::get(*token, "email")) credential.email = textValue(email).value_or("");
      credential.label = credential.email.empty() ? "Antigravity CLI" : credential.email;
      return credential;
    }

    struct LegacyCliCredential {
      GeminiSubscriptionCredential credential;
      std::optional<std::string> availability_reason{};
    };

    std::optional<LegacyCliCredential> readLegacyCliCredential(const GeminiSubscriptionEnvironment& environment) {
      const auto path = cliTokenPath(environment);
      if (!path) return std::nullopt;
      auto credential = readCliTokenDocument(*path);
      if (!credential) return std::nullopt;
      if (const auto client = readOAuthClient(environment)) {
        credential->oauth_client_id = client->id;
        credential->oauth_client_secret = client->secret;
      } else {
        return LegacyCliCredential{.credential = std::move(*credential),
                                   .availability_reason = std::optional<std::string>("gemini_oauth_client_missing")};
      }
      return LegacyCliCredential{.credential = std::move(*credential)};
    }

    rt::Task<std::string> credentialVersion(std::string_view accountId, const GeminiSubscriptionCredential& credential) {
      json::array identity{
        json::value(std::string(accountId)),
        json::value(credential.access_token),
        json::value(credential.refresh_token),
        rt::makeNumber(credential.expiry_ms),
        optionalStringJson(credential.oauth_client_id),
        optionalStringJson(credential.oauth_client_secret),
        json::value(credential.source),
      };
      rt::Promise<std::string> hashing(utils::sha256Hex(rt::jsonStringify(json::value(identity))));
      co_return co_await hashing.wait();
    }

    struct CliAdoption {
      bool adopted = false;
      std::optional<std::string> reason{};
    };

    /**
     * Convert one loaded "cli-shared" account to gateway-owned "kv" state when
     * the legacy token file and an OAuth client are readable and valid. The
     * caller persists the mutated account and the function never writes files.
     */
    rt::Task<CliAdoption> adoptCliSharedAccount(GeminiSubscriptionAccount& account,
                                                const GeminiSubscriptionEnvironment& environment, double nowMs) {
      if (account.credential.source != "cli-shared") {
        account.availability_reason.reset();
        co_return CliAdoption{};
      }
      const auto path = account.credential.token_file_path ? account.credential.token_file_path : cliTokenPath(environment);
      if (!path) {
        account.availability_reason = "gemini_credential_file_missing";
        co_return CliAdoption{.reason = account.availability_reason};
      }
      auto file = readCliTokenDocument(*path);
      if (!file) {
        account.availability_reason = "gemini_credential_file_missing";
        co_return CliAdoption{.reason = account.availability_reason};
      }
      std::optional<OAuthClient> client;
      if (account.credential.oauth_client_id && account.credential.oauth_client_secret &&
          validText(*account.credential.oauth_client_id, MAX_CLIENT_ID_BYTES) &&
          validText(*account.credential.oauth_client_secret, MAX_SECRET_BYTES))
        client = OAuthClient{*account.credential.oauth_client_id, *account.credential.oauth_client_secret};
      if (!client) client = readOAuthClient(environment);
      if (!client) {
        account.availability_reason = "gemini_oauth_client_missing";
        co_return CliAdoption{.reason = account.availability_reason};
      }
      account.credential.access_token = file->access_token;
      if (!file->refresh_token.empty()) account.credential.refresh_token = file->refresh_token;
      account.credential.expiry_ms = file->expiry_ms;
      account.credential.oauth_client_id = client->id;
      account.credential.oauth_client_secret = client->secret;
      account.credential.source = "kv";
      account.credential.token_file_path.reset();
      if (!file->email.empty()) {
        account.credential.email = file->email;
        if (account.label.empty() || account.label == "Antigravity CLI") account.label = file->email;
      }
      account.source_transition_reason = "cli_shared_adopted";
      account.availability_reason.reset();
      ++account.revision;
      account.updated_at_ms = nowMs;
      rt::Promise<std::string> versioning(credentialVersion(account.account_id, account.credential));
      account.credential_version = co_await versioning.wait();
      co_return CliAdoption{.adopted = true};
    }

    std::string fallbackLabel(const GeminiSubscriptionInput& input, const std::string& accountId) {
      if (!input.label.empty()) return input.label;
      if (!input.email.empty()) return input.email;
      return accountId;
    }

    std::optional<GeminiSelectedAccount> selectedFromAccount(const GeminiSubscriptionAccount& account) {
      return GeminiSelectedAccount{
        .account_id = account.account_id,
        .account_hash = account.account_hash,
        .label = account.label,
        .credential_version = account.credential_version,
        .credential = account.credential,
        .revision = account.revision,
      };
    }

    GeminiSubscriptionAccount* findAccount(GeminiSubscriptionRoster& roster, std::string_view accountIdOrHash) {
      for (auto& account : roster.accounts)
        if (account.account_id == accountIdOrHash || account.account_hash == accountIdOrHash) return &account;
      return nullptr;
    }

    const GeminiSubscriptionAccount* findAccount(const GeminiSubscriptionRoster& roster, std::string_view accountIdOrHash) {
      for (const auto& account : roster.accounts)
        if (account.account_id == accountIdOrHash || account.account_hash == accountIdOrHash) return &account;
      return nullptr;
    }

    void activateFirstEnabled(GeminiSubscriptionRoster& roster, std::string_view reason, double nowMs) {
      const auto first = std::find_if(roster.accounts.begin(), roster.accounts.end(), [](const auto& account) { return !account.disabled; });
      if (first == roster.accounts.end()) roster.active_account_hash.reset();
      else roster.active_account_hash = first->account_hash;
      roster.active_transition_reason = std::string(reason);
      ++roster.active_generation;
      roster.updated_at_ms = nowMs;
    }

    struct GeminiAdapter {
      using Credential = GeminiSubscriptionCredential;
      using Account = SubscriptionAccount<Credential>;

      std::map<std::string, GeminiAccountEvidence> evidence;

      AccountStatus accountStatus(const Account& account, std::string_view, double nowMs) const {
        const auto found = evidence.find(account.account_hash);
        const GeminiAccountEvidence* facts = found == evidence.end() ? nullptr : &found->second;
        if (facts && facts->invalid_for_credential_version && *facts->invalid_for_credential_version == account.credential_version)
          return AccountStatus{.state = SubscriptionState::invalid, .reason = std::optional<std::string>("credential_invalid")};
        if (facts && facts->exhausted_until_ms && *facts->exhausted_until_ms > nowMs)
          return AccountStatus{.state = SubscriptionState::exhausted, .retry_at_ms = facts->exhausted_until_ms,
                               .reason = std::optional<std::string>("quota_exhausted")};
        if (account.credential.refresh_token.empty() && account.credential.expiry_ms > 0 &&
            account.credential.expiry_ms <= nowMs + GEMINI_REFRESH_MARGIN_MS)
          return AccountStatus{.state = SubscriptionState::expired, .reason = std::optional<std::string>("credential_expired")};
        return AccountStatus{};
      }

      std::optional<double> expiresAtMs(const Account& account, double) const { return account.credential.expiry_ms; }
      bool canRefresh(const Account& account) const { return !account.credential.refresh_token.empty(); }
      std::optional<std::string> hint(const Account& account) const {
        if (!account.credential.email.empty()) return account.credential.email;
        if (account.credential.token_file_path) return account.credential.token_file_path;
        return std::nullopt;
      }
      std::optional<std::string> workspaceId(const Account& account) const {
        return account.credential.email.empty() ? std::nullopt : std::optional<std::string>(account.credential.email);
      }
      std::optional<std::string> source(const Account& account) const { return account.credential.source; }
    };

    SubscriptionRoster<GeminiSubscriptionCredential> genericRoster(const GeminiSubscriptionRoster& roster) {
      SubscriptionRoster<GeminiSubscriptionCredential> generic;
      generic.provider = SubscriptionProvider::gemini;
      generic.generation = roster.generation;
      generic.active_account_hash = roster.active_account_hash;
      generic.active_generation = roster.active_generation;
      generic.active_transition_reason = roster.active_transition_reason;
      generic.updated_at_ms = roster.updated_at_ms;
      generic.accounts.reserve(roster.accounts.size());
      for (const auto& account : roster.accounts) {
        generic.accounts.push_back(SubscriptionAccount<GeminiSubscriptionCredential>{
          .account_id = account.account_id,
          .account_hash = account.account_hash,
          .label = account.label,
          .credential_version = account.credential_version,
          .credential = account.credential,
          .revision = account.revision,
          .disabled = account.disabled,
          .updated_at_ms = account.updated_at_ms,
        });
      }
      return generic;
    }

    void applyGenericRoster(GeminiSubscriptionRoster& roster, SubscriptionRoster<GeminiSubscriptionCredential> generic) {
      std::map<std::string, GeminiAccountEvidence> previous;
      for (auto& account : roster.accounts) previous.emplace(account.account_hash, std::move(account.evidence));
      std::vector<GeminiSubscriptionAccount> accounts;
      accounts.reserve(generic.accounts.size());
      for (const auto& account : generic.accounts) {
        GeminiSubscriptionAccount value;
        value.account_id = account.account_id;
        value.account_hash = account.account_hash;
        value.label = account.label;
        value.credential_version = account.credential_version;
        value.credential = account.credential;
        value.revision = account.revision;
        value.disabled = account.disabled;
        value.updated_at_ms = account.updated_at_ms;
        if (const auto found = previous.find(value.account_hash); found != previous.end()) value.evidence = found->second;
        accounts.push_back(std::move(value));
      }
      roster.generation = generic.generation;
      roster.accounts = std::move(accounts);
      roster.active_account_hash = std::move(generic.active_account_hash);
      roster.active_generation = generic.active_generation;
      roster.active_transition_reason = std::move(generic.active_transition_reason);
      roster.updated_at_ms = generic.updated_at_ms;
    }

    std::optional<AccountView> viewOf(const GeminiSubscriptionRoster& roster, const GeminiSubscriptionAccount& account, double nowMs) {
      GeminiAdapter adapter;
      for (const auto& value : roster.accounts) adapter.evidence.emplace(value.account_hash, value.evidence);
      SubscriptionPool<GeminiAdapter> pool(SubscriptionProvider::gemini, std::move(adapter));
      pool.replaceRoster(genericRoster(roster), nowMs);
      for (const auto& candidate : pool.roster().accounts)
        if (candidate.account_hash == account.account_hash) {
          auto view = pool.view(candidate, nowMs);
          if (account.availability_reason) view.reason = account.availability_reason;
          return view;
        }
      return std::nullopt;
    }

    rt::Task<LoadedRoster> readRoster(std::shared_ptr<rt::Kv> kv) {
      if (!kv) co_return LoadedRoster{};
      auto reading = kv->get(geminiSubscriptionRosterKey(), STRONG_READ);
      rt::KvEntryMaybe<> entry = co_await std::move(reading);
      if (!entry.versionstamp) co_return LoadedRoster{.roster = GeminiSubscriptionRoster{}, .entry = std::move(entry)};
      const auto roster = rosterFromJson(entry.value.toJson());
      if (!roster) throw rt::JsError("Gemini subscription roster is corrupt.");
      co_return LoadedRoster{.roster = *roster, .entry = std::move(entry)};
    }

    rt::Task<bool> writeRoster(std::shared_ptr<rt::Kv> kv, const GeminiSubscriptionRoster& roster, rt::KvEntryMaybe<> expected) {
      std::unique_ptr<rt::AtomicOperation> operation = kv->atomic();
      operation->check(expected).set(geminiSubscriptionRosterKey(), rt::KvValue(rosterToJson(roster)));
      auto committing = operation->commit();
      const rt::KvCommitResult result = co_await std::move(committing);
      co_return result.ok;
    }

    rt::Task<GeminiSubscriptionAccount> bootstrapAccount(const LegacyCliCredential& legacy, double nowMs) {
      GeminiSubscriptionAccount account;
      account.account_id = std::string(GEMINI_SUBSCRIPTION_ACCOUNT_ID);
      rt::Promise<std::string> hashing(geminiSubscriptionAccountHash(account.account_id));
      account.account_hash = co_await hashing.wait();
      account.label = legacy.credential.label.empty() ? "Antigravity CLI" : legacy.credential.label;
      account.credential = legacy.credential;
      if (account.credential.oauth_client_id && account.credential.oauth_client_secret) {
        account.credential.source = "kv";
        account.credential.token_file_path.reset();
        account.source_transition_reason = "cli_shared_adopted";
      } else {
        account.source_transition_reason = "cli_shared_imported";
        account.availability_reason = legacy.availability_reason;
      }
      rt::Promise<std::string> versioning(credentialVersion(account.account_id, account.credential));
      account.credential_version = co_await versioning.wait();
      account.revision = 1;
      account.updated_at_ms = nowMs;
      co_return account;
    }

    rt::Task<LoadedRoster> loadRosterInternal(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment, double nowMs) {
      if (!kv) co_return LoadedRoster{};
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto loading = readRoster(kv);
        LoadedRoster loaded = co_await std::move(loading);
        if (loaded.roster.initialized) {
          bool adopted = false;
          for (auto& account : loaded.roster.accounts) {
            if (account.credential.source != "cli-shared") {
              account.availability_reason.reset();
              continue;
            }
            auto adopting = adoptCliSharedAccount(account, environment, nowMs);
            const CliAdoption result = co_await std::move(adopting);
            if (result.adopted) adopted = true;
            else account.availability_reason = result.reason;
          }
          if (!adopted) co_return loaded;
          loaded.roster.updated_at_ms = nowMs;
          ++loaded.roster.generation;
          (void)co_await writeRoster(kv, loaded.roster, loaded.entry);
          continue;
        }
        const auto credential = readLegacyCliCredential(environment);
        if (!credential) co_return loaded;
        auto accountTask = bootstrapAccount(*credential, nowMs);
        const GeminiSubscriptionAccount account = co_await std::move(accountTask);
        GeminiSubscriptionRoster roster;
        roster.generation = 1;
        roster.accounts.push_back(account);
        roster.active_account_hash = account.account_hash;
        roster.active_generation = 1;
        roster.active_transition_reason = "initial_activation";
        roster.updated_at_ms = nowMs;
        roster.initialized = true;
        auto writing = writeRoster(kv, roster, loaded.entry);
        if (co_await std::move(writing)) continue;
      }
      throw rt::JsError("Gemini subscription roster update conflicted.");
    }

    using Mutation = std::function<void(GeminiSubscriptionRoster&)>;

    rt::Task<std::optional<GeminiSubscriptionRoster>> mutateRoster(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                   double nowMs, Mutation mutation) {
      if (!kv) co_return std::nullopt;
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto loading = loadRosterInternal(kv, environment, nowMs);
        LoadedRoster loaded = co_await std::move(loading);
        GeminiSubscriptionRoster next = loaded.roster;
        mutation(next);
        next.initialized = true;
        next.updated_at_ms = nowMs;
        auto writing = writeRoster(kv, next, loaded.entry);
        if (co_await std::move(writing)) co_return next;
      }
      co_return std::nullopt;
    }

    std::vector<std::string> eligibleHashes(const GeminiSubscriptionRoster& roster,
                                            const provider::selection::SubscriptionAccountEligibility& eligibility) {
      std::vector<std::string> hashes;
      if (const auto* all = std::get_if<provider::selection::SubscriptionAccountEligibilityAll>(&eligibility)) {
        static_cast<void>(all);
        for (const auto& account : roster.accounts) hashes.push_back(account.account_hash);
      } else if (const auto* only = std::get_if<provider::selection::SubscriptionAccountEligibilityOnly>(&eligibility)) {
        for (const auto& account : roster.accounts)
          if (std::find(only->hashes.begin(), only->hashes.end(), account.account_hash) != only->hashes.end()) hashes.push_back(account.account_hash);
      }
      return hashes;
    }

    rt::Task<GeminiSubscriptionSelection> selectRoster(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                       const std::optional<provider::selection::ProviderSelection>& selection, double nowMs) {
      if (!kv) co_return GeminiSubscriptionSelection{.outcome = NoAccounts{}, .roster_initialized = false};
      const auto eligibility = provider::selection::subscriptionAccountEligibility(selection, "gemini");
      if (std::holds_alternative<provider::selection::SubscriptionAccountEligibilityNone>(eligibility))
        co_return GeminiSubscriptionSelection{.outcome = AllUnavailable{.reason = "provider_disabled"}, .roster_initialized = true};
      for (int attempt = 0; attempt < 4; ++attempt) {
        auto loading = loadRosterInternal(kv, environment, nowMs);
        LoadedRoster loaded = co_await std::move(loading);
        if (loaded.roster.accounts.empty())
          co_return GeminiSubscriptionSelection{.outcome = NoAccounts{}, .roster_initialized = loaded.roster.initialized};
        const std::vector<std::string> eligible = eligibleHashes(loaded.roster, eligibility);
        if (eligible.empty())
          co_return GeminiSubscriptionSelection{.outcome = AllUnavailable{.reason = "selected_accounts_unavailable"},
                                                .roster_initialized = loaded.roster.initialized};
        GeminiSubscriptionRoster next = loaded.roster;
        GeminiAdapter adapter;
        for (const auto& account : next.accounts) adapter.evidence.emplace(account.account_hash, account.evidence);
        SubscriptionPool<GeminiAdapter> pool(SubscriptionProvider::gemini, std::move(adapter));
        pool.replaceRoster(genericRoster(next), nowMs);
        const provider::selection::SubscriptionAccountEligibility effective = eligibility;
        const std::vector<std::string> hashes = eligibleHashes(next, effective);
        auto selecting = pool.select(hashes, std::string_view{}, nowMs);
        auto selected = std::move(selecting);
        applyGenericRoster(next, pool.roster());
        const bool changed = next.active_account_hash != loaded.roster.active_account_hash ||
          next.active_generation != loaded.roster.active_generation || next.active_transition_reason != loaded.roster.active_transition_reason ||
          next.generation != loaded.roster.generation;
        if (changed) {
          auto writing = writeRoster(kv, next, loaded.entry);
          if (!co_await std::move(writing)) continue;
        }
        if (const auto* outcome = std::get_if<SelectionOutcome>(&selected)) {
          auto account = findAccount(next, outcome->account_hash);
          if (!account) co_return GeminiSubscriptionSelection{.outcome = RoutingUnavailable{.reason = "selected_account_missing"},
                                                              .roster_initialized = true};
          if (const auto selectedAccount = selectedFromAccount(*account))
            co_return GeminiSubscriptionSelection{.outcome = *selectedAccount, .roster_initialized = true};
        }
        if (std::holds_alternative<NoAccounts>(selected))
          co_return GeminiSubscriptionSelection{.outcome = NoAccounts{}, .roster_initialized = true};
        if (const auto* exhausted = std::get_if<AllExhausted>(&selected))
          co_return GeminiSubscriptionSelection{.outcome = *exhausted, .roster_initialized = true};
        if (const auto* unavailable = std::get_if<AllUnavailable>(&selected))
          co_return GeminiSubscriptionSelection{.outcome = *unavailable, .roster_initialized = true};
        if (const auto* model = std::get_if<ModelUnavailable>(&selected))
          co_return GeminiSubscriptionSelection{.outcome = AllUnavailable{.reason = "selected_accounts_unavailable_" + model->model},
                                                .roster_initialized = true};
        if (const auto* routing = std::get_if<RoutingUnavailable>(&selected))
          co_return GeminiSubscriptionSelection{.outcome = *routing, .roster_initialized = true};
        co_return GeminiSubscriptionSelection{.outcome = RoutingUnavailable{.reason = "selection_failed"}, .roster_initialized = true};
      }
      co_return GeminiSubscriptionSelection{.outcome = RoutingUnavailable{.reason = "roster_conflict"}, .roster_initialized = true};
    }

  }

  rt::KvKey geminiSubscriptionRosterKey() {
    return rt::KvKey{"uos_ai", "subscription_pool", "v1", "gemini", "roster"};
  }

  GeminiSubscriptionEnvironment geminiSubscriptionEnvironment() {
    GeminiSubscriptionEnvironment environment;
    if (const auto home = rt::env::get("HOME")) environment.home = *home;
    if (const auto id = rt::env::get("UOS_GATEWAY_GEMINI_OAUTH_CLIENT_ID")) environment.oauth_client_id = *id;
    if (const auto secret = rt::env::get("UOS_GATEWAY_GEMINI_OAUTH_CLIENT_SECRET")) environment.oauth_client_secret = *secret;
    return environment;
  }

  std::optional<GeminiSubscriptionInput> parseGeminiSubscriptionInput(const json::value& value) {
    if (!value.is_object()) return std::nullopt;
    const auto& object = value.as_object();
    struct TextField {
      bool valid = true;
      std::optional<std::string> value{};
    };
    const auto readText = [&object](const char* key, std::size_t maxBytes, bool required) -> TextField {
      const auto* raw = rt::get(object, key);
      if (!raw || raw->is_null()) return TextField{.valid = !required};
      if (!raw->is_string()) return TextField{.valid = false};
      const std::string text = rt::trim(raw->get_string());
      if (text.empty()) return TextField{.valid = !required};
      if (!validText(text, maxBytes)) return TextField{.valid = false};
      return TextField{.value = text};
    };
    GeminiSubscriptionInput input;
    const auto accountId = readText("account_id", MAX_TEXT_BYTES, false);
    const auto access = readText("access_token", MAX_SECRET_BYTES, true);
    const auto refresh = readText("refresh_token", MAX_SECRET_BYTES, false);
    const auto email = readText("email", MAX_TEXT_BYTES, false);
    const auto label = readText("label", MAX_TEXT_BYTES, false);
    const auto clientId = readText("oauth_client_id", MAX_CLIENT_ID_BYTES, false);
    const auto clientSecret = readText("oauth_client_secret", MAX_SECRET_BYTES, false);
    if (!accountId.valid || !access.valid || !refresh.valid || !email.valid || !label.valid || !clientId.valid ||
        !clientSecret.valid || !access.value)
      return std::nullopt;
    input.account_id = accountId.value.value_or("");
    input.access_token = *access.value;
    input.refresh_token = refresh.value.value_or("");
    input.email = email.value.value_or("");
    input.label = label.value.value_or("");
    if (clientId.value.has_value() != clientSecret.value.has_value()) return std::nullopt;
    if (clientId.value) {
      input.oauth_client_id = *clientId.value;
      input.oauth_client_secret = *clientSecret.value;
    }
    if (const auto* millisecondExpiry = rt::get(object, "expiry_ms"); millisecondExpiry && !millisecondExpiry->is_null()) {
      if (!rt::isNumber(*millisecondExpiry)) return std::nullopt;
      const double expiry = rt::toNumber(*millisecondExpiry);
      if (!finiteNonnegative(expiry)) return std::nullopt;
      input.expiry_ms = expiry;
    } else if (const auto* isoValue = rt::get(object, "expiry"); isoValue && !isoValue->is_null()) {
      const auto isoExpiry = expiryFromJson(isoValue);
      if (!isoExpiry) return std::nullopt;
      input.expiry_ms = *isoExpiry;
    }
    if (input.account_id.empty()) input.account_id = !input.email.empty() ? input.email : input.label;
    if (input.account_id.empty() || !validIdentifier(input.account_id)) return std::nullopt;
    if (input.label.empty()) input.label = input.email;
    return input;
  }

  rt::Task<std::string> geminiSubscriptionAccountHash(std::string_view account_id) {
    rt::Promise<std::string> hashing(utils::sha256Hex(std::string(account_id)));
    co_return co_await hashing.wait();
  }

  rt::Task<GeminiSubscriptionRoster> loadGeminiSubscriptionRoster(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                 double now_ms) {
    auto loading = loadRosterInternal(std::move(kv), environment, now_ms);
    LoadedRoster loaded = co_await std::move(loading);
    co_return loaded.roster;
  }

  rt::Task<std::vector<AccountView>> listGeminiSubscriptionViews(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                double now_ms) {
    auto loading = loadRosterInternal(std::move(kv), environment, now_ms);
    const LoadedRoster loaded = co_await std::move(loading);
    GeminiAdapter adapter;
    for (const auto& account : loaded.roster.accounts) adapter.evidence.emplace(account.account_hash, account.evidence);
    SubscriptionPool<GeminiAdapter> pool(SubscriptionProvider::gemini, std::move(adapter));
    pool.replaceRoster(genericRoster(loaded.roster), now_ms);
    auto views = pool.views(now_ms);
    for (std::size_t index = 0; index < views.size() && index < loaded.roster.accounts.size(); ++index)
      if (loaded.roster.accounts[index].availability_reason) views[index].reason = loaded.roster.accounts[index].availability_reason;
    co_return views;
  }

  rt::Task<std::optional<AccountView>> upsertGeminiSubscription(std::shared_ptr<rt::Kv> kv,
                                                               GeminiSubscriptionEnvironment environment,
                                                               GeminiSubscriptionInput input, double now_ms) {
    input.account_id = rt::trim(input.account_id);
    if (!input.label.empty()) input.label = rt::trim(input.label);
    if (!input.email.empty()) input.email = rt::trim(input.email);
    if (!validText(input.access_token, MAX_SECRET_BYTES) || !validIdentifier(input.account_id)) co_return std::nullopt;
    if (!input.refresh_token.empty() && !validText(input.refresh_token, MAX_SECRET_BYTES)) co_return std::nullopt;
    if (!input.email.empty() && !validText(input.email, MAX_TEXT_BYTES)) co_return std::nullopt;
    if (!input.label.empty() && !validText(input.label, MAX_TEXT_BYTES)) co_return std::nullopt;
    if (input.oauth_client_id.has_value() != input.oauth_client_secret.has_value()) co_return std::nullopt;
    if (input.oauth_client_id && (!validText(*input.oauth_client_id, MAX_CLIENT_ID_BYTES) ||
                                  !validText(*input.oauth_client_secret, MAX_SECRET_BYTES)))
      co_return std::nullopt;
    rt::Promise<std::string> hashing(geminiSubscriptionAccountHash(input.account_id));
    const std::string hash = co_await hashing.wait();
    GeminiSubscriptionCredential credential{
      .access_token = input.access_token,
      .refresh_token = input.refresh_token,
      .expiry_ms = input.expiry_ms,
      .oauth_client_id = input.oauth_client_id,
      .oauth_client_secret = input.oauth_client_secret,
      .email = input.email,
      .label = fallbackLabel(input, input.account_id),
      .source = "kv",
      .token_file_path = std::nullopt,
    };
    rt::Promise<std::string> versioning(credentialVersion(input.account_id, credential));
    const std::string version = co_await versioning.wait();
    auto mutation = [input, hash, credential, version, now_ms](GeminiSubscriptionRoster& roster) {
      GeminiSubscriptionAccount* existing = nullptr;
      for (auto& account : roster.accounts)
        if (account.account_id == input.account_id) existing = &account;
      if (existing) {
        existing->account_hash = hash;
        existing->label = credential.label;
        existing->credential = credential;
        existing->credential_version = version;
        existing->source_transition_reason.clear();
        existing->availability_reason.reset();
        ++existing->revision;
        existing->updated_at_ms = now_ms;
      } else {
        if (roster.accounts.size() >= GEMINI_SUBSCRIPTION_MAX_ACCOUNTS) return;
        GeminiSubscriptionAccount account;
        account.account_id = input.account_id;
        account.account_hash = hash;
        account.label = credential.label;
        account.credential = credential;
        account.credential_version = version;
        account.source_transition_reason = "admin_upsert";
        account.revision = 1;
        account.updated_at_ms = now_ms;
        roster.accounts.push_back(std::move(account));
        ++roster.generation;
        if (!roster.active_account_hash) {
          roster.active_account_hash = hash;
          roster.active_transition_reason = "initial_activation";
          ++roster.active_generation;
        }
      }
      // Keep the active pointer valid when a hash was repaired by the update.
      if (roster.active_account_hash) {
        bool present = false;
        for (const auto& account : roster.accounts) present = present || account.account_hash == *roster.active_account_hash;
        if (!present) activateFirstEnabled(roster, "account_removed_or_replaced", now_ms);
      }
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    auto updated = co_await std::move(mutating);
    if (!updated) co_return std::nullopt;
    const auto* account = findAccount(*updated, hash);
    if (!account) co_return std::nullopt;
    auto view = viewOf(*updated, *account, now_ms);
    co_return view;
  }

  rt::Task<std::optional<AccountView>> upsertGeminiSubscription(std::shared_ptr<rt::Kv> kv,
                                                               GeminiSubscriptionEnvironment environment,
                                                               json::value input, double now_ms) {
    const auto parsed = parseGeminiSubscriptionInput(input);
    if (!parsed) co_return std::nullopt;
    auto task = upsertGeminiSubscription(std::move(kv), std::move(environment), *parsed, now_ms);
    co_return co_await std::move(task);
  }

  rt::Task<bool> removeGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                          std::string_view account_id_or_hash, double now_ms) {
    if (!kv) co_return false;
    auto removed = std::make_shared<bool>(false);
    auto mutation = [wanted = std::string(account_id_or_hash), now_ms, removed](GeminiSubscriptionRoster& roster) {
      const auto first = std::find_if(roster.accounts.begin(), roster.accounts.end(), [&wanted](const auto& account) {
        return account.account_id == wanted || account.account_hash == wanted;
      });
      if (first == roster.accounts.end()) return;
      const std::string hash = first->account_hash;
      roster.accounts.erase(first);
      ++roster.generation;
      *removed = true;
      if (roster.active_account_hash && *roster.active_account_hash == hash) activateFirstEnabled(roster, "account_removed_or_replaced", now_ms);
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    auto updated = co_await std::move(mutating);
    if (!updated || !*removed) co_return false;
    std::vector<std::string> live;
    for (const auto& account : updated->accounts) live.push_back(account.account_hash);
    const auto selection = co_await provider::selection::loadProviderSelection(kv);
    if (selection) {
      const std::vector<std::string> pruned = provider::selection::pruneStaleSubscriptionSelectionIds(selection->provider_ids, "gemini", live);
      if (pruned != selection->provider_ids) co_await provider::selection::storeProviderSelection(kv, pruned);
    }
    co_return true;
  }

  rt::Task<bool> activateGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                            std::string_view account_id_or_hash, double now_ms) {
    auto activated = std::make_shared<bool>(false);
    auto mutation = [wanted = std::string(account_id_or_hash), activated](GeminiSubscriptionRoster& roster) {
      const GeminiSubscriptionAccount* account = findAccount(roster, wanted);
      if (!account || account->disabled) return;
      roster.active_account_hash = account->account_hash;
      roster.active_transition_reason = "manual_activation";
      ++roster.active_generation;
      *activated = true;
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    const auto updated = co_await std::move(mutating);
    co_return updated.has_value() && *activated;
  }

  rt::Task<bool> setGeminiSubscriptionDisabled(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                               std::string_view account_id_or_hash, bool disabled, double now_ms) {
    auto changed = std::make_shared<bool>(false);
    auto mutation = [wanted = std::string(account_id_or_hash), disabled, now_ms, changed](GeminiSubscriptionRoster& roster) {
      GeminiSubscriptionAccount* account = findAccount(roster, wanted);
      if (!account || account->disabled == disabled) return;
      account->disabled = disabled;
      account->updated_at_ms = now_ms;
      ++roster.generation;
      *changed = true;
      if (disabled && roster.active_account_hash && *roster.active_account_hash == account->account_hash)
        activateFirstEnabled(roster, "account_disabled", now_ms);
      else if (!disabled && !roster.active_account_hash)
        activateFirstEnabled(roster, "account_enabled", now_ms);
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    const auto updated = co_await std::move(mutating);
    co_return updated.has_value() && *changed;
  }

  rt::Task<bool> markGeminiAccountExhausted(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                            std::string_view account_id_or_hash, double exhausted_until_ms, double now_ms) {
    auto changed = std::make_shared<bool>(false);
    auto mutation = [wanted = std::string(account_id_or_hash), exhausted_until_ms, now_ms, changed](GeminiSubscriptionRoster& roster) {
      GeminiSubscriptionAccount* account = findAccount(roster, wanted);
      if (!account) return;
      if (exhausted_until_ms > now_ms) account->evidence.exhausted_until_ms = exhausted_until_ms;
      else account->evidence.exhausted_until_ms.reset();
      ++roster.generation;
      *changed = true;
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    const auto updated = co_await std::move(mutating);
    co_return updated.has_value() && *changed;
  }

  rt::Task<bool> markGeminiAccountInvalid(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                          std::string_view account_id_or_hash, double now_ms) {
    auto changed = std::make_shared<bool>(false);
    auto mutation = [wanted = std::string(account_id_or_hash), changed](GeminiSubscriptionRoster& roster) {
      GeminiSubscriptionAccount* account = findAccount(roster, wanted);
      if (!account) return;
      account->evidence.invalid_for_credential_version = account->credential_version;
      ++roster.generation;
      *changed = true;
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    const auto updated = co_await std::move(mutating);
    co_return updated.has_value() && *changed;
  }

  rt::Task<bool> clearGeminiAccountEvidence(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                            std::string_view account_id_or_hash, double now_ms) {
    auto changed = std::make_shared<bool>(false);
    auto mutation = [wanted = std::string(account_id_or_hash), changed](GeminiSubscriptionRoster& roster) {
      GeminiSubscriptionAccount* account = findAccount(roster, wanted);
      if (!account) return;
      account->evidence = {};
      ++roster.generation;
      *changed = true;
    };
    auto mutating = mutateRoster(kv, environment, now_ms, mutation);
    const auto updated = co_await std::move(mutating);
    co_return updated.has_value() && *changed;
  }

  rt::Task<GeminiSubscriptionSelection> selectGeminiSubscription(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment,
                                                                 std::optional<provider::selection::ProviderSelection> selection, double now_ms) {
    auto selecting = selectRoster(std::move(kv), environment, selection, now_ms);
    co_return co_await std::move(selecting);
  }

  rt::Task<std::optional<GeminiSelectedAccount>> findGeminiSubscription(std::shared_ptr<rt::Kv> kv,
                                                                        GeminiSubscriptionEnvironment environment, std::string_view account_hash,
                                                                        double now_ms) {
    auto loading = loadRosterInternal(std::move(kv), environment, now_ms);
    const LoadedRoster loaded = co_await std::move(loading);
    const auto* account = findAccount(loaded.roster, account_hash);
    if (!account) co_return std::nullopt;
    co_return selectedFromAccount(*account);
  }

  rt::Task<bool> geminiSubscriptionPoolConfigured(std::shared_ptr<rt::Kv> kv, GeminiSubscriptionEnvironment environment, double now_ms) {
    auto loading = loadRosterInternal(std::move(kv), environment, now_ms);
    const LoadedRoster loaded = co_await std::move(loading);
    co_return std::any_of(loaded.roster.accounts.begin(), loaded.roster.accounts.end(), [](const auto& account) { return !account.disabled; });
  }

  rt::Task<GeminiRefreshCompletion> finishGeminiSubscriptionRefresh(std::shared_ptr<rt::Kv> kv,
                                                                    GeminiSubscriptionEnvironment environment, std::string_view account_hash,
                                                                    std::string_view expected_credential_version, std::string access_token,
                                                                    std::optional<std::string> refresh_token, double expiry_ms,
                                                                    double now_ms) {
    if (!kv || access_token.empty() || !std::isfinite(expiry_ms) || expiry_ms < 0) co_return GeminiRefreshCompletion{};
    for (int attempt = 0; attempt < 4; ++attempt) {
      auto loading = loadRosterInternal(kv, environment, now_ms);
      LoadedRoster loaded = co_await std::move(loading);
      GeminiSubscriptionAccount* account = findAccount(loaded.roster, account_hash);
      if (!account || account->credential_version != expected_credential_version) co_return GeminiRefreshCompletion{};
      account->credential.access_token = std::move(access_token);
      if (refresh_token && !refresh_token->empty()) account->credential.refresh_token = std::move(*refresh_token);
      account->credential.expiry_ms = expiry_ms;
      ++account->revision;
      account->updated_at_ms = now_ms;
      rt::Promise<std::string> versioning(credentialVersion(account->account_id, account->credential));
      account->credential_version = co_await versioning.wait();
      ++loaded.roster.generation;
      loaded.roster.updated_at_ms = now_ms;
      auto writing = writeRoster(kv, loaded.roster, loaded.entry);
      if (!co_await std::move(writing)) continue;
      co_return GeminiRefreshCompletion{.updated = true};
    }
    co_return GeminiRefreshCompletion{};
  }
}

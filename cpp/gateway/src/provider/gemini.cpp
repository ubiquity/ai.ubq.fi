// Google Antigravity Gemini subscription provider. The transport is the same
// Cloud Code endpoint the official CLI calls directly, with the gateway owning
// the OAuth refresh. See `provider/gemini.hpp` for the contract.
#include "uos/provider/gemini.hpp"

#include "uos/admin/gemini_quota.hpp"
#include "uos/api_key_policy.hpp"
#include "uos/defaults.hpp"
#include "uos/deepseek/responses_payload.hpp"
#include "uos/deepseek/responses_stream.hpp"
#include "uos/http.hpp"
#include "uos/kv.hpp"
#include "uos/input_normalization.hpp"
#include "uos/openai.hpp"
#include "uos/provider/health.hpp"
#include "uos/provider/selection.hpp"
#include "uos/request_policy.hpp"
#include "uos/responses_request.hpp"
#include "uos/subscription/gemini.hpp"
#include "uos/subscription/lease.hpp"
#include "uos/upstream_wire.hpp"
#include "uos/utils.hpp"
#include "uos/chat/stream_translation.hpp"

#include "uos/rt/abort.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/crypto.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fs.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/limits.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/text_codec.hpp"

#include <algorithm>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uos::provider::gemini {
  namespace {
    namespace tel = openai_telemetry;
    namespace payload = deepseek::responses_payload;
    constexpr std::size_t MAX_STREAM_BYTES = 24 * 1024 * 1024;
    constexpr std::size_t MAX_SCHEMA_DEPTH = 24;
    constexpr double GEMINI_TOKEN_REFRESH_TIMEOUT_MS = 30'000;

    struct GeminiError : rt::JsError {
      int status_code;
      std::string code;
      GeminiError(int status, std::string code_, std::string message_)
        : rt::JsError(std::move(message_)), status_code(status), code(std::move(code_)) {}
    };

    const GeminiError* geminiErrorOf(const rt::Reason& reason) noexcept {
      if (!reason) return nullptr;
      try {
        std::rethrow_exception(reason);
      } catch (const GeminiError& error) {
        return &error;
      } catch (...) {
      }
      return nullptr;
    }

    std::optional<double> nonnegativeNumber(const json::value* value) {
      if (!value || !rt::isNumber(*value)) return std::nullopt;
      const double number = rt::toNumber(*value);
      return rt::Number::isFinite(number) && number >= 0 ? std::optional(number) : std::nullopt;
    }

    /** Removes `$schema`, `additionalProperties` and other unsupported JSON Schema keywords. */
    json::value sanitizeSchema(const json::value& input, std::size_t depth = 0) {
      if (depth > MAX_SCHEMA_DEPTH || !input.is_object()) return input;
      json::object result;
      for (const auto& [key, value] : input.as_object()) {
        auto outKey = key;
        if (key == "type" && value.is_string()) {
          const auto lower = rt::toString(value);
          if (lower == "object") result[outKey] = "OBJECT";
          else if (lower == "array") result[outKey] = "ARRAY";
          else if (lower == "string") result[outKey] = "STRING";
          else if (lower == "number" || lower == "integer") result[outKey] = "NUMBER";
          else if (lower == "boolean") result[outKey] = "BOOLEAN";
          else if (lower == "null") result[outKey] = "NULL";
          else result[outKey] = value;
          continue;
        }
        if (key == "properties" || key == "patternProperties" || key == "$defs" || key == "definitions") {
          json::object nested;
          if (value.is_object()) for (const auto& [name, schema] : value.as_object()) nested[name] = sanitizeSchema(schema, depth + 1);
          result[outKey] = std::move(nested);
          continue;
        }
        if (key == "items" || key == "prefixItems" || key == "anyOf" || key == "oneOf" || key == "allOf") {
          if (value.is_array()) {
            json::array items;
            for (const auto& schema : value.as_array()) items.push_back(sanitizeSchema(schema, depth + 1));
            result[outKey] = std::move(items);
          } else if (value.is_object()) {
            result[outKey] = sanitizeSchema(value, depth + 1);
          }
          continue;
        }
        if (key == "additionalProperties" || key == "additional_properties" || key == "definitions") continue;
        if (key == "$schema" || key == "$id") continue;
        if (key == "$ref") {
          result[outKey] = value;
          continue;
        }
      }
      return json::value(std::move(result));
    }

    json::object declaredTool(const json::value& tool) {
      const json::object* function = tool.is_object() ? rt::getObject(tool, "function") : nullptr;
      if (!function) function = tool.is_object() ? &tool.as_object() : nullptr;
      if (!function) return {};
      json::object declaration;
      const auto name = rt::getString(*function, "name");
      if (!name || name->empty()) return {};
      declaration["name"] = *name;
      if (const auto description = rt::getString(*function, "description")) declaration["description"] = *description;
      if (const auto* parameters = rt::get(*function, "parameters"); parameters && parameters->is_object()) {
        declaration["parameters"] = sanitizeSchema(*parameters);
      } else {
        declaration["parameters"] = json::object{{"type", "OBJECT"}};
      }
      return declaration;
    }

    json::array declarationsFor(const json::object& rawRecord) {
      json::array declarations;
      const auto add = [&declarations](json::object declaration) {
        if (declaration.empty()) return;
        const std::string name = std::string(*rt::getString(declaration, "name"));
        for (const auto& existing : declarations) if (rt::getString(existing, "name") == name) return;
        declarations.push_back(std::move(declaration));
      };
      if (const auto* tools = rt::getArray(rawRecord, "tools")) {
        for (const auto& tool : *tools) add(declaredTool(tool));
      }
      if (const auto* tools = rt::getArray(rawRecord, "functions")) {
        for (const auto& tool : *tools) add(declaredTool(tool));
      }
      return declarations;
    }

    struct RequestParts {
      json::array contents;
      std::optional<std::string> instructions{};
    };

    /** Codex replay omits the tool name on output items; recover it by call id. */
    using CallNames = std::map<std::string, std::string>;

    /** The assistant text plus the `thoughtSignature` replay data of one call. */
    struct PendingCall {
      std::string name;
      std::string arguments;
      std::string call_id;
      std::optional<std::string> signature;
    };

    json::object toolCallPart(const PendingCall& call) {
      json::object functionCall{{"name", call.name}, {"args", rt::jsonParse(call.arguments)}};
      if (!call.call_id.empty()) functionCall["id"] = call.call_id;
      json::object part{{"functionCall", std::move(functionCall)}};
      // Gemini requires a thought signature on replayed calls. The placeholder
      // validator is the documented way to replay calls from a foreign store.
      part["thoughtSignature"] = call.signature.value_or("skip_thought_signature_validator");
      return part;
    }

    json::object functionResponsePart(const std::string& name, const std::string& output, const std::string& callId) {
      json::value parsed;
      try {
        parsed = rt::jsonParse(output);
      } catch (...) {
      }
      json::object response;
      if (parsed.is_object() && parsed.as_object().size() <= 8) response = parsed.as_object();
      else response["output"] = output;
      json::object functionResponse{{"name", name}, {"response", std::move(response)}};
      if (!callId.empty()) functionResponse["id"] = callId;
      return json::object{{"functionResponse", std::move(functionResponse)}};
    }

    /** Replay signatures emitted to clients that do not preserve provider fields. */
    struct SignatureCache {
      rt::OrderedMap<std::string, std::string> values;
      std::vector<std::string> order;

      void remember(const std::string& callId, const std::string& signature) {
        if (callId.empty() || signature.empty()) return;
        if (!values.has(callId)) order.push_back(callId);
        values.set(callId, signature);
        while (order.size() > 512) order.erase(order.begin());
      }
      std::optional<std::string> lookup(const std::string& callId) const {
        if (callId.empty()) return std::nullopt;
        const std::string* found = values.get(callId);
        return found ? std::optional<std::string>(*found) : std::nullopt;
      }
    };

    SignatureCache& signatureCache() {
      static SignatureCache cache;
      return cache;
    }

    struct Accumulator {
      std::optional<std::pair<std::string, std::vector<json::object>>> pending;
      json::array contents;

      void flush() {
        if (!pending || pending->second.empty()) return;
        json::array parts;
        parts.reserve(pending->second.size());
        for (auto& part : pending->second) parts.push_back(std::move(part));
        contents.push_back(json::object{{"role", pending->first}, {"parts", std::move(parts)}});
        pending.reset();
      }
      void part(const std::string& role, json::object value) {
        if (!pending || pending->first != role) {
          flush();
          pending.emplace(role, std::vector<json::object>{});
        }
        pending->second.push_back(std::move(value));
      }
      void text(const std::string& role, const std::string& value) {
        if (rt::trim(value).empty()) return;
        part(role, json::object{{"text", value}});
      }
    };

    std::string roleFor(std::string_view role) { return role == "assistant" || role == "model" ? "model" : "user"; }

    std::optional<std::string> textField(const ::uos::types::MessageContentItem& item) {
      if (const auto* text = std::get_if<::uos::types::MessageContentItemInputText>(&item)) return text->text;
      if (const auto* text = std::get_if<::uos::types::MessageContentItemOutputText>(&item)) return text->text;
      return std::nullopt;
    }

    std::string textOrEmpty(const std::optional<std::string_view>& value) { return value ? std::string(*value) : std::string(); }

    std::string toolOutputText(const json::object& item, bool responses) {
      const auto* output = rt::get(item, "output");
      if (!output) return std::string();
      if (output->is_string()) return std::string(output->get_string());
      if (responses && output->is_array()) {
        std::string joined;
        for (const auto& entry : output->as_array())
          if (const auto text = rt::getString(entry, "text")) joined += std::string(joined.empty() ? "" : "\n") + std::string(*text);
        if (!joined.empty()) return joined;
      }
      return rt::jsonStringify(*output);
    }

    void appendCall(Accumulator& out, const json::object& record, CallNames& names) {
      const auto* arguments = rt::get(record, "arguments");
      PendingCall call{textOrEmpty(rt::getString(record, "name")),
        arguments ? (arguments->is_string() ? std::string(arguments->get_string()) : rt::jsonStringify(*arguments)) : std::string("{}"),
        textOrEmpty(rt::getString(record, "call_id")), std::nullopt};
      if (const auto signature = rt::getString(record, "thoughtSignature")) call.signature = std::string(*signature);
      else if (const auto cached = signatureCache().lookup(call.call_id)) call.signature = *cached;
      if (const auto input = rt::getString(record, "input")) call.arguments = std::string(*input);
      if (!call.call_id.empty()) names[call.call_id] = call.name;
      out.part("model", toolCallPart(call));
    }

    RequestParts projectResponses(const json::object& rawRecord, const std::vector<::uos::types::ResponseInputItem>& input) {
      RequestParts out;
      Accumulator accumulator;
      CallNames names;
      std::vector<std::string> instructions;
      if (const auto value = rt::getString(rawRecord, "instructions"))
        if (!rt::trim(*value).empty()) instructions.push_back(std::string(*value));
      for (const auto& item : input) {
        if (const auto* message = std::get_if<::uos::types::ResponseMessageItem>(&item)) {
          if (message->role == "developer" || message->role == "system") {
            for (const auto& content : message->content)
              if (const auto text = textField(content); text && !rt::trim(*text).empty()) instructions.push_back(std::string(*text));
            continue;
          }
          for (const auto& content : message->content) {
            const auto text = textField(content);
            if (text) accumulator.text(roleFor(message->role), *text);
          }
          continue;
        }
        const auto& record = std::get<json::object>(item);
        const auto type = rt::getString(record, "type").value_or("");
        if (type == "function_call" || type == "custom_tool_call") {
          appendCall(accumulator, record, names);
          continue;
        }
        if (type == "function_call_output" || type == "custom_tool_call_output") {
          const std::string callId = textOrEmpty(rt::getString(record, "call_id"));
          const auto declared = textOrEmpty(rt::getString(record, "name"));
          const auto known = names.find(callId);
          const std::string name = !declared.empty() ? declared : known != names.end() ? known->second : std::string();
          accumulator.part("user", functionResponsePart(name, toolOutputText(record, true), callId));
          continue;
        }
        if (type == "reasoning") continue;
        throw GeminiError(400, "gemini_unsupported_content", "Gemini subscription does not support input item type " + std::string(type) + ".");
      }
      accumulator.flush();
      if (accumulator.contents.empty()) throw GeminiError(400, "gemini_empty_prompt", "Gemini subscription requires non-empty input.");
      out.contents = std::move(accumulator.contents);
      if (!instructions.empty()) out.instructions = rt::join(instructions, "\n\n");
      return out;
    }

    RequestParts projectChat(const json::object& rawRecord) {
      const auto* messages = rt::getArray(rawRecord, "messages");
      if (!messages) throw GeminiError(400, "gemini_invalid_messages", "messages must be an array.");
      RequestParts out;
      Accumulator accumulator;
      CallNames names;
      std::vector<std::string> instructions;
      bool sawText = false;
      for (std::size_t index = 0; index < messages->size(); ++index) {
        const auto normalized = input_normalization::normalizeChatMessage((*messages)[index], static_cast<double>(index));
        if (const auto* failure = std::get_if<input_normalization::NormalizationResultNotOk>(&normalized))
          throw GeminiError(400, "gemini_invalid_messages", failure->message);
        const auto& value = std::get<input_normalization::NormalizationResultOk<input_normalization::NormalizedChatMessage>>(normalized).value;
        if (value.instruction && !rt::trim(*value.instruction).empty()) instructions.push_back(std::string(*value.instruction));
        for (const auto& entry : value.input) {
          if (const auto* message = std::get_if<::uos::types::ResponseMessageItem>(&entry)) {
            for (const auto& content : message->content) {
              const auto text = textField(content);
              if (!text) continue;
              sawText = sawText || !rt::trim(*text).empty();
              accumulator.text(roleFor(message->role), *text);
            }
            continue;
          }
          const auto& record = std::get<json::object>(entry);
          const auto type = rt::getString(record, "type").value_or("");
          if (type == "function_call") appendCall(accumulator, record, names);
          else if (type == "function_call_output")
            accumulator.part("user", functionResponsePart(textOrEmpty(rt::getString(record, "name")), toolOutputText(record, false),
              textOrEmpty(rt::getString(record, "call_id"))));
        }
      }
      accumulator.flush();
      if (!sawText) throw GeminiError(400, "gemini_empty_prompt", "Gemini subscription requires non-empty messages.");
      out.contents = std::move(accumulator.contents);
      if (!instructions.empty()) out.instructions = rt::join(instructions, "\n\n");
      return out;
    }

    std::optional<std::string> jsonSchemaForResponses(const json::object& rawRecord) {
      const auto* text = rt::getObject(rawRecord, "text");
      const auto* format = text ? rt::getObject(*text, "format") : nullptr;
      if (!format) return std::nullopt;
      const auto type = rt::getString(*format, "type");
      if (type == std::optional<std::string_view>("json_object")) return std::string(R"({"type":"OBJECT"})");
      if (type != std::optional<std::string_view>("json_schema")) return std::nullopt;
      const auto* schema = rt::get(*format, "schema");
      return schema ? std::optional<std::string>(rt::jsonStringify(sanitizeSchema(*schema))) : std::nullopt;
    }

    std::optional<std::string> jsonSchemaForChat(const json::object& rawRecord) {
      const auto* format = rt::getObject(rawRecord, "response_format");
      if (!format) return std::nullopt;
      const auto type = rt::getString(*format, "type");
      if (type == std::optional<std::string_view>("json_object")) return std::string(R"({"type":"OBJECT"})");
      if (type != std::optional<std::string_view>("json_schema")) return std::nullopt;
      const auto* definition = rt::getObject(*format, "json_schema");
      const auto* schema = definition ? rt::get(*definition, "schema") : nullptr;
      return schema ? std::optional<std::string>(rt::jsonStringify(sanitizeSchema(*schema))) : std::nullopt;
    }

    constexpr std::string_view MODEL_INSTRUCTIONS =
      "You are serving as the model behind an OpenAI-compatible gateway used by Codex clients. "
      "Follow the client instructions exactly. When the client declares tools, call them through the native "
      "function-calling interface; the client executes them and returns the results.";

  }  // namespace

  // ---- Credentials ---------------------------------------------------------

  namespace {
    std::optional<std::string> credentialPath() {
      const auto directory = geminiStateDirectory();
      if (!directory) return std::nullopt;
      return rt::path::join(*directory, "antigravity-oauth-token");
    }

    double parseExpiry(const json::object& token) {
      const auto raw = rt::getString(token, "expiry");
      if (!raw) return 0;
      const double parsed = rt::Date::parse(*raw);
      return rt::Number::isFinite(parsed) ? parsed : 0;
    }
  }  // namespace

  std::optional<GeminiOAuthClient> geminiOAuthClient() {
    GeminiOAuthClient client;
    if (const auto id = rt::env::get("UOS_GATEWAY_GEMINI_OAUTH_CLIENT_ID")) client.id = *id;
    if (const auto secret = rt::env::get("UOS_GATEWAY_GEMINI_OAUTH_CLIENT_SECRET")) client.secret = *secret;
    if (!client.id.empty() && !client.secret.empty()) return client;
    const auto directory = geminiStateDirectory();
    if (!directory) return std::nullopt;
    try {
      const auto info = rt::fs::lstatSync(rt::path::join(*directory, "oauth-client.json"));
      if (!info.isFile() || info.isSymbolicLink() || info.uid != rt::process::getuid() || (info.mode & 077) != 0) return std::nullopt;
      const auto parsed = rt::jsonParse(rt::fs::readFileSync(rt::path::join(*directory, "oauth-client.json"), "utf8"));
      const auto id = rt::getString(parsed, "client_id");
      const auto secret = rt::getString(parsed, "client_secret");
      if (!id || !secret || id->empty() || secret->empty()) return std::nullopt;
      return GeminiOAuthClient{std::string(*id), std::string(*secret)};
    } catch (...) {
      return std::nullopt;
    }
  }

  std::optional<GeminiCredentials> geminiReadCredentials() {
    const auto path = credentialPath();
    if (!path) return std::nullopt;
    json::value parsed;
    try {
      std::string text = rt::fs::readFileSync(*path, "utf8");
      if (text.empty()) return std::nullopt;
      parsed = rt::jsonParse(text);
    } catch (...) {
      return std::nullopt;
    }
    if (!parsed.is_object()) return std::nullopt;
    const auto* token = rt::getObject(parsed, "token");
    if (!token) return std::nullopt;
    GeminiCredentials credentials;
    credentials.path = *path;
    credentials.document = parsed.as_object();
    if (const auto access = rt::getString(*token, "access_token")) credentials.access_token = *access;
    if (const auto refresh = rt::getString(*token, "refresh_token")) credentials.refresh_token = *refresh;
    credentials.expires_at_ms = parseExpiry(*token);
    if (credentials.access_token.empty()) return std::nullopt;
    return credentials;
  }

  void setGeminiSubscriptionAvailabilityForTest(bool configured) { geminiSubscriptionAvailabilityHint().store(configured); }

  rt::Task<bool> geminiSubscriptionReady() {
    if (!geminiOperatorOptIn()) {
      geminiSubscriptionAvailabilityHint().store(false);
      co_return false;
    }
    bool configured = false;
    bool roster_initialized = false;
    try {
      auto opening = kv::getKv();
      auto database = co_await opening.wait();
      if (database) {
        auto loading = subscription::gemini::loadGeminiSubscriptionRoster(
          database, subscription::gemini::geminiSubscriptionEnvironment(), rt::dateNow());
        const auto roster = co_await std::move(loading);
        roster_initialized = roster.initialized;
        configured = std::any_of(roster.accounts.begin(), roster.accounts.end(), [](const auto& account) { return !account.disabled; });
      }
    } catch (...) {
      configured = false;
    }
    if (!roster_initialized) configured = geminiLegacyCliConfigured();
    geminiSubscriptionAvailabilityHint().store(configured);
    co_return configured;
  }

  namespace {
    struct RefreshedToken {
      std::string access_token;
      std::optional<std::string> refresh_token{};
      double expires_at_ms = 0;
    };

    std::optional<GeminiOAuthClient> oauthClientFor(const std::optional<subscription::gemini::GeminiSelectedAccount>& account) {
      if (account && account->credential.oauth_client_id && account->credential.oauth_client_secret)
        return GeminiOAuthClient{*account->credential.oauth_client_id, *account->credential.oauth_client_secret};
      return geminiOAuthClient();
    }

    rt::Task<RefreshedToken> refreshAccessToken(const std::string& refreshToken,
                                                const std::optional<subscription::gemini::GeminiSelectedAccount>& account,
                                                const rt::AbortSignal& signal) {
      const auto client = oauthClientFor(account);
      if (!client) throw GeminiError(401, "gemini_auth_rejected", "The Antigravity refresh client is not configured; sign in with the CLI again.");
      const rt::AbortSignal deadline = rt::AbortSignal::timeout(GEMINI_TOKEN_REFRESH_TIMEOUT_MS);
      const rt::AbortSignal combined = rt::AbortSignal::any({signal, deadline});
      rt::RequestInit init;
      init.method = "POST";
      init.headers = rt::Headers{{"content-type", "application/x-www-form-urlencoded"}, {"accept", "application/json"}};
      std::string form = "grant_type=refresh_token&refresh_token=" + refreshToken + "&client_id=" + client->id +
        "&client_secret=" + client->secret;
      init.body = form;
      init.signal = combined;
      rt::Response response;
      try {
        rt::RequestInfo info(std::string("https://oauth2.googleapis.com/token"));
        rt::Promise<rt::Response> transport(rt::fetch(info, init));
        response = co_await transport.wait();
      } catch (...) {
        throw GeminiError(503, "gemini_auth_unreachable", "The Google token endpoint is unreachable.");
      }
      const auto text = co_await response.text();
      if (!response.ok()) {
        const bool invalid = response.status() == 400 || response.status() == 401;
        throw GeminiError(invalid ? 401 : 503, invalid ? "gemini_auth_rejected" : "gemini_auth_unreachable",
          invalid ? "The Antigravity session can no longer be refreshed; sign in with the CLI again." : "The Google token endpoint failed.");
      }
      json::value parsed;
      try {
        parsed = rt::jsonParse(text);
      } catch (...) {
        throw GeminiError(503, "gemini_auth_unreachable", "The Google token endpoint returned malformed JSON.");
      }
      const auto access = parsed.is_object() ? rt::getString(parsed, "access_token") : std::nullopt;
      if (!access || access->empty()) throw GeminiError(503, "gemini_auth_unreachable", "The Google token endpoint returned no access token.");
      RefreshedToken refreshed{.access_token = std::string(*access)};
      if (parsed.is_object()) {
        if (const auto nextRefresh = rt::getString(parsed, "refresh_token"); nextRefresh && !nextRefresh->empty())
          refreshed.refresh_token = std::string(*nextRefresh);
        const auto expires = rt::getNumber(parsed, "expires_in");
        const double lifetime = expires && rt::Number::isFinite(*expires) && *expires > 0 ? *expires * 1000.0 : 3'600'000.0;
        refreshed.expires_at_ms = rt::dateNow() + lifetime;
      }
      co_return refreshed;
    }

    /** Atomically updates the owner-private CLI file only for the observed refresh lineage. */
    bool writeCredentials(const std::string& path, std::string_view expectedRefreshToken, std::string_view accessToken,
                          std::string_view refreshToken, double expiresAtMs) {
      if (!geminiLegacyCliConfigured()) return false;
      try {
        json::value parsed = rt::jsonParse(rt::fs::readFileSync(path, "utf8"));
        if (!parsed.is_object()) return false;
        json::object document = parsed.as_object();
        auto* token = rt::getObject(document, "token");
        if (!token) return false;
        const auto currentRefresh = rt::getString(*token, "refresh_token");
        if (!currentRefresh || *currentRefresh != expectedRefreshToken) return false;
        const double currentExpiry = parseExpiry(*token);
        if (!(expiresAtMs > currentExpiry)) return false;
        (*token)["access_token"] = std::string(accessToken);
        if (!refreshToken.empty()) (*token)["refresh_token"] = std::string(refreshToken);
        (*token)["expiry"] = rt::Date(expiresAtMs).toISOString();
        const double lifetime = rt::Math::max(0.0, expiresAtMs - rt::dateNow());
        (*token)["expires_in"] = rt::makeNumber(lifetime / 1000);
        const std::string temporary = path + ".tmp-" + rt::crypto::randomUUID();
        rt::fs::writeFileSync(temporary, rt::jsonStringify(json::value(document)), {.flag = "wx", .mode = 0600});
        auto cleanup = rt::scopeExit([temporary] {
          try {
            if (rt::fs::existsSync(temporary)) rt::fs::rmSync(temporary, {.force = true});
          } catch (...) {
          }
        });
        rt::fs::renameSync(temporary, path);
        cleanup.release();
        return true;
      } catch (...) {
        return false;
      }
    }

    struct Access {
      std::string token;
      bool refreshed = false;
      bool account_invalid = false;
      std::optional<subscription::gemini::GeminiSelectedAccount> account{};
    };

    rt::Task<std::shared_ptr<rt::Kv>> currentKv() {
      try {
        auto opening = kv::getKv();
        co_return co_await opening.wait();
      } catch (...) {
        co_return nullptr;
      }
    }

    rt::Task<Access> legacyAccess(const rt::AbortSignal& signal, bool force) {
      if (!geminiLegacyCliConfigured())
        throw GeminiError(503, "gemini_cli_unavailable", "The Antigravity CLI credential is unavailable.");
      const auto credentials = geminiReadCredentials();
      if (!credentials) throw GeminiError(503, "gemini_cli_unavailable", "The Antigravity CLI credential is unavailable.");
      const bool expired = credentials->expires_at_ms > 0 && credentials->expires_at_ms <= rt::dateNow() + GEMINI_REFRESH_MARGIN_MS;
      if (!force && !expired) co_return Access{.token = credentials->access_token, .refreshed = false};
      if (credentials->refresh_token.empty())
        throw GeminiError(401, "gemini_auth_rejected", "The Antigravity session expired; sign in with the CLI again.");
      const auto token = co_await refreshAccessToken(credentials->refresh_token, std::nullopt, signal);
      writeCredentials(credentials->path, credentials->refresh_token, token.access_token,
                       token.refresh_token.value_or(credentials->refresh_token), token.expires_at_ms);
      co_return Access{.token = token.access_token, .refreshed = true};
    }

    rt::Task<void> markInvalidIfPooled(std::shared_ptr<rt::Kv> store,
                                       const std::optional<subscription::gemini::GeminiSelectedAccount>& account) {
      if (!store || !account) co_return;
      try {
        co_await subscription::gemini::markGeminiAccountInvalid(
          store, subscription::gemini::geminiSubscriptionEnvironment(), account->account_hash, rt::dateNow());
      } catch (...) {
      }
      co_return;
    }

    rt::Task<void> releaseLease(std::shared_ptr<rt::Kv> store, const rt::KvKey& key, const std::string& owner) {
      if (!store) co_return;
      try {
        co_await subscription::releaseRefreshLease(store, key, owner);
      } catch (...) {
      }
      co_return;
    }

    rt::Task<Access> selectedAccess(const subscription::gemini::GeminiSelectedAccount& selected, const rt::AbortSignal& signal,
                                    bool force) {
      auto store = co_await currentKv();
      if (!store) throw GeminiError(503, "gemini_account_unavailable", "The Gemini subscription store is unavailable.");
      const double now = rt::dateNow();
      const bool expired = selected.credential.expiry_ms > 0 && selected.credential.expiry_ms <= now + GEMINI_REFRESH_MARGIN_MS;
      if (!force && !expired) co_return Access{.token = selected.credential.access_token, .refreshed = false, .account = selected};
      if (selected.credential.refresh_token.empty()) {
        co_await markInvalidIfPooled(store, selected);
        co_return Access{.token = {}, .refreshed = false, .account_invalid = true, .account = selected};
      }
      const rt::KvKey leaseKey = subscription::refreshLeaseKey(subscription::SubscriptionProvider::gemini, selected.account_hash);
      const std::string owner = "gemini:" + rt::crypto::randomUUID();
      auto claiming = subscription::claimRefreshLease(store, leaseKey, owner, selected.credential_version, now);
      const bool claimed = co_await std::move(claiming);
      if (!claimed) {
        auto loading = subscription::gemini::findGeminiSubscription(
          store, subscription::gemini::geminiSubscriptionEnvironment(), selected.account_hash, rt::dateNow());
        const auto current = co_await std::move(loading);
        if (current && current->credential_version != selected.credential_version)
          co_return Access{.token = current->credential.access_token, .refreshed = true, .account = current};
        throw GeminiError(503, "gemini_refresh_in_progress", "Another request is refreshing this Antigravity account.");
      }
      auto currentTask = subscription::gemini::findGeminiSubscription(
        store, subscription::gemini::geminiSubscriptionEnvironment(), selected.account_hash, rt::dateNow());
      const auto current = co_await std::move(currentTask);
      if (!current) {
        co_await releaseLease(store, leaseKey, owner);
        co_return Access{.token = {}, .refreshed = false, .account_invalid = true, .account = selected};
      }
      if (current->credential_version != selected.credential_version) {
        co_await releaseLease(store, leaseKey, owner);
        co_return Access{.token = current->credential.access_token, .refreshed = true, .account = current};
      }
      RefreshedToken refreshed;
      rt::Reason refresh_failure;
      try {
        refreshed = co_await refreshAccessToken(current->credential.refresh_token, current, signal);
      } catch (...) {
        refresh_failure = std::current_exception();
      }
      if (refresh_failure) {
        const auto* error = geminiErrorOf(refresh_failure);
        const bool invalid = error && error->code == "gemini_auth_rejected";
        co_await releaseLease(store, leaseKey, owner);
        if (invalid) {
          co_await markInvalidIfPooled(store, current);
          co_return Access{.token = {}, .refreshed = false, .account_invalid = true, .account = current};
        }
        rt::rethrow(refresh_failure);
      }
      auto finishing = subscription::gemini::finishGeminiSubscriptionRefresh(
        store, subscription::gemini::geminiSubscriptionEnvironment(), current->account_hash, current->credential_version,
        refreshed.access_token, refreshed.refresh_token, refreshed.expires_at_ms, rt::dateNow());
      subscription::gemini::GeminiRefreshCompletion completion;
      rt::Reason finish_failure;
      try {
        completion = co_await std::move(finishing);
      } catch (...) {
        finish_failure = std::current_exception();
      }
      co_await releaseLease(store, leaseKey, owner);
      if (finish_failure) rt::rethrow(finish_failure);
      if (!completion.updated) {
        auto loading = subscription::gemini::findGeminiSubscription(
          store, subscription::gemini::geminiSubscriptionEnvironment(), selected.account_hash, rt::dateNow());
        const auto winner = co_await std::move(loading);
        if (winner && winner->credential_version != selected.credential_version)
          co_return Access{.token = winner->credential.access_token, .refreshed = true, .account = winner};
        throw GeminiError(503, "gemini_refresh_conflict", "The Antigravity account refresh conflicted with another writer.");
      }
      subscription::gemini::GeminiSelectedAccount updated = *current;
      updated.credential.access_token = refreshed.access_token;
      if (refreshed.refresh_token) updated.credential.refresh_token = *refreshed.refresh_token;
      updated.credential.expiry_ms = refreshed.expires_at_ms;
      co_return Access{.token = refreshed.access_token, .refreshed = true, .account = updated};
    }

    rt::Task<Access> resolvedAccess(const rt::AbortSignal& signal) {
      if (!geminiOperatorOptIn())
        throw GeminiError(503, "gemini_disabled", "Gemini subscription inference is not enabled on this gateway.");
      auto store = co_await currentKv();
      const auto providerSelection = co_await selection::loadProviderSelectionCached();
      subscription::gemini::GeminiSubscriptionSelection selected;
      rt::Reason selection_failure;
      try {
        auto selecting = subscription::gemini::selectGeminiSubscription(
          store, subscription::gemini::geminiSubscriptionEnvironment(), providerSelection, rt::dateNow());
        selected = co_await std::move(selecting);
      } catch (...) {
        selection_failure = std::current_exception();
      }
      if (selection_failure) {
        if (geminiLegacyCliConfigured()) co_return co_await legacyAccess(signal, false);
        rt::rethrow(selection_failure);
      }
      if (const auto* account = std::get_if<subscription::gemini::GeminiSelectedAccount>(&selected.outcome))
        co_return co_await selectedAccess(*account, signal, false);
      if (std::holds_alternative<subscription::NoAccounts>(selected.outcome)) {
        if (!selected.roster_initialized && geminiLegacyCliConfigured()) co_return co_await legacyAccess(signal, false);
        if (!selected.roster_initialized)
          throw GeminiError(503, "gemini_cli_unavailable", "The Antigravity credential is unavailable.");
        throw GeminiError(503, "gemini_account_unavailable", "No Antigravity subscription accounts are configured.");
      }
      if (std::holds_alternative<subscription::AllExhausted>(selected.outcome))
        throw GeminiError(429, "gemini_rate_limited", "All Antigravity subscription accounts are rate limited.");
      if (const auto* unavailable = std::get_if<subscription::AllUnavailable>(&selected.outcome)) {
        const bool credentials = unavailable->reason.value_or("") == "all_accounts_invalid" ||
          unavailable->reason.value_or("") == "all_accounts_expired";
        throw GeminiError(credentials ? 401 : 503, credentials ? "gemini_auth_rejected" : "gemini_account_unavailable",
                          credentials ? "No Antigravity account can sign in; add or re-authenticate one." :
                                        "No Antigravity subscription account is available.");
      }
      throw GeminiError(503, "gemini_account_unavailable", "Antigravity subscription routing is unavailable.");
    }

    rt::Task<rt::Response> sendRequest(const std::string& url, const json::object& body, const std::string& token,
                                       const rt::AbortSignal& signal) {
      rt::RequestInit init;
      init.method = "POST";
      init.headers = rt::Headers{{"authorization", "Bearer " + token}, {"content-type", "application/json"},
        {"user-agent", std::string(GEMINI_USER_AGENT)}, {"accept", "text/event-stream"}};
      init.body = rt::jsonStringify(json::value(body));
      init.signal = signal;
      try {
        rt::RequestInfo info(url);
        rt::Promise<rt::Response> transport(rt::fetch(info, init));
        co_return co_await transport.wait();
      } catch (...) {
        throw GeminiError(502, "gemini_upstream_unreachable", "The Antigravity endpoint is unreachable.");
      }
    }

    std::optional<double> parseRetryAfter(std::string_view value, double nowMs) {
      const std::string trimmed = rt::trim(value);
      if (trimmed.empty()) return std::nullopt;
      try {
        const double seconds = std::stod(trimmed);
        if (std::isfinite(seconds) && seconds >= 0) return nowMs + seconds * 1000.0;
      } catch (...) {
      }
      const double timestamp = rt::Date::parse(trimmed);
      return std::isfinite(timestamp) && timestamp > 0 ? std::optional<double>(timestamp) : std::nullopt;
    }

    std::optional<double> parseResetHeader(std::string_view value, double nowMs) {
      const std::string trimmed = rt::trim(value);
      if (trimmed.empty()) return std::nullopt;
      try {
        const double raw = std::stod(trimmed);
        if (std::isfinite(raw) && raw >= 0) {
          if (raw >= 1'000'000'000'000.0) return raw;
          if (raw >= 1'000'000'000.0) return raw * 1000.0;
          return nowMs + raw * 1000.0;
        }
      } catch (...) {
      }
      const double timestamp = rt::Date::parse(trimmed);
      return std::isfinite(timestamp) && timestamp > 0 ? std::optional<double>(timestamp) : std::nullopt;
    }

    rt::Task<std::optional<double>> quotaResetAtMs(const rt::Response& response, double nowMs) {
      if (const auto value = response.headers().get("retry-after"))
        if (const auto reset = parseRetryAfter(*value, nowMs)) co_return reset;
      for (const auto* header : {"x-ratelimit-reset", "x-ratelimit-reset-requests"}) {
        if (const auto value = response.headers().get(header)) {
          const auto reset = parseResetHeader(*value, nowMs);
          if (reset) co_return reset;
        }
      }
      try {
        auto clone = response.clone();
        auto textTask = clone.text();
        const std::string text = co_await std::move(textTask);
        const auto parsed = rt::jsonParse(text);
        if (const auto* error = rt::getObject(parsed, "error")) {
          if (const auto* details = rt::getArray(*error, "details")) {
            for (const auto& detail : *details) {
              if (const auto* metadata = rt::getObject(detail, "metadata")) {
                if (const auto value = rt::getString(*metadata, "quotaResetTimeStamp")) {
                  const double timestamp = rt::Date::parse(*value);
                  if (std::isfinite(timestamp) && timestamp > nowMs) co_return timestamp;
                }
              }
              if (const auto delay = rt::getString(detail, "retryDelay")) {
                std::string seconds(*delay);
                if (!seconds.empty() && seconds.back() == 's') seconds.pop_back();
                try {
                  const double value = std::stod(seconds);
                  if (std::isfinite(value) && value >= 0) co_return nowMs + value * 1000.0;
                } catch (...) {
                }
              }
            }
          }
        }
        if (const auto value = rt::getString(parsed, "reset_time")) {
          const double timestamp = rt::Date::parse(*value);
          if (std::isfinite(timestamp) && timestamp > nowMs) co_return timestamp;
        }
      } catch (...) {
      }
      co_return std::nullopt;
    }
  }  // namespace

  rt::Task<bool> refreshGeminiSubscriptionAccount(std::string account_hash, rt::AbortSignal signal) {
    auto store = co_await currentKv();
    if (!store) throw GeminiError(503, "gemini_account_unavailable", "The Gemini subscription store is unavailable.");
    auto loading = subscription::gemini::findGeminiSubscription(
      store, subscription::gemini::geminiSubscriptionEnvironment(), account_hash, rt::dateNow());
    const auto current = co_await std::move(loading);
    if (!current) co_return false;
    const auto access = co_await selectedAccess(*current, signal, true);
    if (access.account_invalid) co_return false;
    co_return access.refreshed;
  }

  rt::Task<rt::Response> geminiCall(std::string_view method, json::object body, const rt::AbortSignal& signal) {
    if (!geminiOperatorOptIn())
      throw GeminiError(503, "gemini_disabled", "Gemini subscription inference is not enabled on this gateway.");
    std::string url = std::string(GEMINI_UPSTREAM_ORIGIN) + "/v1internal:" + std::string(method);
    if (method == "streamGenerateContent") url += "?alt=sse";
    std::optional<rt::Response> lastResponse;
    constexpr int MAX_ACCOUNT_ATTEMPTS = static_cast<int>(subscription::gemini::GEMINI_SUBSCRIPTION_MAX_ACCOUNTS) + 8;
    for (int attempt = 0; attempt < MAX_ACCOUNT_ATTEMPTS; ++attempt) {
      Access access;
      try {
        access = co_await resolvedAccess(signal);
      } catch (const GeminiError& error) {
        if (lastResponse && (error.code == "gemini_rate_limited" || error.code == "gemini_auth_rejected" ||
                             error.code == "gemini_account_unavailable" || error.code == "gemini_cli_unavailable"))
          co_return *lastResponse;
        throw;
      }
      if (access.account_invalid) continue;
      rt::Response response = co_await sendRequest(url, body, access.token, signal);
      if (response.status() == 401 && !access.refreshed) {
        bool retried = false;
        if (access.account) {
          rt::Reason refresh_failure;
          try {
            access = co_await selectedAccess(*access.account, signal, true);
            retried = !access.account_invalid;
          } catch (...) {
            refresh_failure = std::current_exception();
          }
          if (refresh_failure) {
            const auto* error = geminiErrorOf(refresh_failure);
            if (!error || error->code != "gemini_auth_rejected") rt::rethrow(refresh_failure);
            auto store = co_await currentKv();
            co_await markInvalidIfPooled(store, access.account);
            lastResponse = response;
          }
        } else {
          access = co_await legacyAccess(signal, true);
          retried = true;
        }
        if (retried) response = co_await sendRequest(url, body, access.token, signal);
      }
      if (response.status() == 401 && access.account) {
        auto store = co_await currentKv();
        co_await markInvalidIfPooled(store, access.account);
        lastResponse = response;
        continue;
      }
      if (response.status() == 429 && access.account) {
        const double now = rt::dateNow();
        auto resetting = quotaResetAtMs(response, now);
        const auto reset = co_await std::move(resetting);
        bool marked = false;
        double exhaustedUntil = reset.value_or(now + 60'000.0);
        if (!(exhaustedUntil > now)) exhaustedUntil = now + 60'000.0;
        auto store = co_await currentKv();
        if (store) {
          try {
            auto marking = subscription::gemini::markGeminiAccountExhausted(
              store, subscription::gemini::geminiSubscriptionEnvironment(), access.account->account_hash,
              exhaustedUntil, now);
            marked = co_await std::move(marking);
          } catch (...) {
          }
        }
        if (!marked) co_return response;
        lastResponse = response;
        continue;
      }
      co_return response;
    }
    if (lastResponse) co_return *lastResponse;
    throw GeminiError(401, "gemini_auth_rejected", "The Antigravity session was rejected; sign in with the CLI again.");
  }

  std::optional<tel::UsageTokens> geminiUsageTokens(const json::object& usage) {
    const auto input = nonnegativeNumber(rt::get(usage, "promptTokenCount"));
    const auto output = nonnegativeNumber(rt::get(usage, "candidatesTokenCount"));
    const auto total = nonnegativeNumber(rt::get(usage, "totalTokenCount"));
    const auto cached = nonnegativeNumber(rt::get(usage, "cachedContentTokenCount"));
    if (!input || !output) return std::nullopt;
    tel::UsageTokens result{
      .inputTokens = input,
      .cachedInputTokens = cached,
      .cacheWriteInputTokens = std::nullopt,
      .outputTokens = output,
      .totalTokens = total.value_or(*input + *output),
      .status = "reported",
    };
    return result;
  }

  namespace {
    struct SseState {
      std::string text;
      std::vector<json::object> calls;
      json::object usage;
      std::optional<std::string> signature;
      std::optional<std::string> finish;
      std::optional<std::string> responseId;
      std::optional<std::string> modelVersion;
    };

    void absorbEvent(const json::value& event, SseState& state) {
      if (!event.is_object()) return;
      const auto* response = rt::getObject(event, "response");
      const json::object& envelope = response ? *response : event.as_object();
      if (const auto id = rt::getString(envelope, "responseId")) state.responseId = std::string(*id);
      if (const auto version = rt::getString(envelope, "modelVersion")) state.modelVersion = std::string(*version);
      if (const auto* usage = rt::getObject(envelope, "usageMetadata")) state.usage = *usage;
      const auto* candidates = rt::getArray(envelope, "candidates");
      if (!candidates) return;
      for (const auto& candidate : *candidates) {
        if (const auto finish = rt::getString(candidate, "finishReason")) state.finish = std::string(*finish);
        const auto* content = rt::getObject(candidate, "content");
        const auto* parts = content ? rt::getArray(*content, "parts") : nullptr;
        if (!parts) continue;
        for (const auto& part : *parts) {
          if (const auto signature = rt::getString(part, "thoughtSignature")) state.signature = std::string(*signature);
          if (const auto text = rt::getString(part, "text")) {
            const bool thought = rt::getBool(part, "thought").value_or(false);
            if (!thought && !text->empty()) state.text += *text;
          }
          if (const auto* call = rt::getObject(part, "functionCall")) {
            json::object entry;
            entry["name"] = rt::getString(*call, "name").value_or(std::string());
            const auto* args = rt::get(*call, "args");
            entry["arguments"] = args ? (args->is_string() ? std::string(args->get_string()) : rt::jsonStringify(*args)) : std::string("{}");
            const auto id = rt::getString(*call, "id");
            entry["call_id"] = id.value_or(std::string());
            entry["signature"] = state.signature.value_or(std::string("skip_thought_signature_validator"));
            state.calls.push_back(std::move(entry));
          }
        }
      }
    }

    std::string upstreamMessage(const std::string& text) {
      try {
        const auto parsed = rt::jsonParse(text);
        if (const auto* error = rt::getObject(parsed, "error")) {
          if (const auto message = rt::getString(*error, "message")) return std::string(*message);
        }
      } catch (...) {
      }
      return rt::trim(text).empty() ? "The Antigravity endpoint failed." : rt::slice(rt::trim(text), 0, 512);
    }

    int upstreamStatus(int status) {
      if (status == 429) return 429;
      if (status == 400 || status == 404) return 400;
      if (status == 401 || status == 403) return 401;
      if (status == 408) return 504;
      return 502;
    }

    std::string upstreamCode(int status) {
      if (status == 429) return "gemini_rate_limited";
      if (status == 401 || status == 403) return "gemini_auth_rejected";
      return "gemini_upstream_error";
    }
  }  // namespace

  rt::Task<GeminiTurn> geminiGenerate(const json::object& request, GeminiTurnOptions options, GeminiRunner runner) {
    options.request = request;
    if (runner) {
      if (options.onDispatch) options.onDispatch();
      co_return co_await runner(options);
    }
    if (options.signal && options.signal->aborted()) rt::rethrow(options.signal->reason());
    const rt::AbortController deadline;
    const auto timer = rt::setTimeout([deadline] {
      deadline.abort(rt::makeReason(rt::DOMException("Antigravity exceeded the gateway deadline.", "TimeoutError")));
    }, options.timeout_ms);
    const auto clearDeadline = rt::scopeExit([&] { rt::clearTimeout(timer); });
    const rt::AbortSignal signal = options.signal ? rt::AbortSignal::any({*options.signal, deadline.signal()}) : deadline.signal();
    if (options.onDispatch) options.onDispatch();
    json::object envelope{{"project", std::string(GEMINI_CLOUD_PROJECT)}, {"model", options.model}, {"request", request},
      {"userAgent", "antigravity"}, {"requestType", "agent"}};
    auto response = co_await geminiCall("streamGenerateContent", std::move(envelope), signal);
    if (response.status() != 200) {
      const auto text = co_await response.text();
      throw GeminiError(upstreamStatus(response.status()), upstreamCode(response.status()), upstreamMessage(text));
    }
    const auto body = response.body();
    if (!body) throw GeminiError(502, "gemini_upstream_error", "The Antigravity endpoint returned no stream.");
    const auto reader = body->getReader();
    rt::TextDecoder decoder;
    std::string pending;
    SseState state;
    rt::Reason failure;
    std::size_t bytes = 0;
    try {
      for (;;) {
        const auto reading = co_await reader.read();
        if (reading.done) break;
        if (!reading.value || reading.value->empty()) continue;
        bytes += reading.value->size();
        if (bytes > MAX_STREAM_BYTES) throw GeminiError(502, "gemini_output_too_large", "The Antigravity stream exceeded its gateway limit.");
        pending += decoder.decode(*reading.value, {.stream = true});
        std::size_t boundary = 0;
        while ((boundary = pending.find('\n')) != std::string::npos) {
          std::string line = rt::slice(pending, 0, boundary);
          pending.erase(0, boundary + 1);
          if (!line.empty() && line.back() == '\r') line.pop_back();
          if (line.rfind("data:", 0) != 0) continue;
          const std::string data = rt::trim(rt::slice(line, 5));
          if (data.empty() || data == "[DONE]") continue;
          json::value event;
          try {
            event = rt::jsonParse(data);
          } catch (...) {
            throw GeminiError(502, "gemini_upstream_error", "The Antigravity endpoint emitted malformed stream JSON.");
          }
          absorbEvent(event, state);
          if (state.text.size() && !options.beenLit && options.onLit) {
            options.beenLit = true;
            options.onLit();
          }
        }
      }
      pending += decoder.decode();
      if (!rt::trim(pending).empty()) {
        const std::string data = rt::trim(rt::slice(pending, pending.rfind("data:", 0) == 0 ? 5 : 0));
        if (!data.empty() && data != "[DONE]") {
          try {
            absorbEvent(rt::jsonParse(data), state);
          } catch (...) {
          }
        }
      }
    } catch (...) {
      failure = std::current_exception();
    }
    if (failure) {
      const auto cancelled = reader.cancelPromise();
      static_cast<void>(cancelled.catch_(rt::ignoreRejection));
      rt::rethrow(failure);
    }
    if (state.calls.empty() && rt::trim(state.text).empty()) {
      throw GeminiError(502, "gemini_empty_response", "The Antigravity endpoint returned an empty response.");
    }
    if (state.finish && *state.finish != "STOP" && *state.finish != "MAX_TOKENS" && state.calls.empty()) {
      throw GeminiError(502, "gemini_finish_" + *state.finish, "The Antigravity endpoint stopped with " + *state.finish + ".");
    }
    GeminiTurn turn;
    turn.text = std::move(state.text);
    turn.tool_calls = std::move(state.calls);
    turn.usage = std::move(state.usage);
    turn.response_id = std::move(state.responseId);
    turn.model_version = std::move(state.modelVersion);
    turn.finish_reason = std::move(state.finish);
    co_return turn;
  }

  namespace {
    GeminiRunner& testRunner() {
      static GeminiRunner runner;
      return runner;
    }
  }  // namespace

  void setGeminiRunnerForTest(GeminiRunner runner) { testRunner() = std::move(runner); }

  std::optional<GeminiSelection> geminiResolve(std::string_view model, std::string_view level) {
    const std::string trimmed = rt::trim(model);
    for (const auto& definition : GEMINI_MODELS) {
      std::string resolved;
      const std::string base(definition.id);
      if (trimmed == base) {
        resolved = rt::trim(level);
      } else if (trimmed.rfind(base + "-", 0) == 0) {
        // Legacy tier-specific ids stay resolvable while clients migrate.
        resolved = rt::slice(trimmed, base.size() + 1, trimmed.size());
      } else {
        continue;
      }
      if (resolved.empty()) resolved = std::string(definition.default_level);
      if (geminiReasoningLevel(definition, resolved)) return GeminiSelection{&definition, std::move(resolved)};
      if (resolved == "none" || resolved == "minimal") return GeminiSelection{&definition, "low"};
      if (resolved == "max" || resolved == "ultra")
        return GeminiSelection{&definition, std::string(definition.levels.back().id)};
      return GeminiSelection{&definition, std::string(definition.default_level)};
    }
    return std::nullopt;
  }

  std::optional<std::string> geminiUpstreamModelFor(std::string_view model) {
    const auto selection = geminiResolve(model, "");
    if (!selection) return std::nullopt;
    return std::string(selection->model->id) + "-" + selection->level;
  }

  bool isGeminiModel(std::string_view model) { return geminiResolve(model, "").has_value(); }

  namespace {
    std::string normalizedId(std::string_view raw, std::string_view prefix) {
      std::string id(prefix);
      for (const char value : raw) {
        if ((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9')) id.push_back(value);
        if (id.size() >= 48) break;
      }
      if (id.size() == prefix.size()) id += rt::crypto::randomUUID();
      return id;
    }

    json::object chatUsageObject(const tel::UsageTokens& usage) {
      json::object details;
      if (usage.cachedInputTokens) details["cached_tokens"] = rt::makeNumber(*usage.cachedInputTokens);
      json::object result{{"prompt_tokens", rt::makeNumber(*usage.inputTokens)}, {"completion_tokens", rt::makeNumber(*usage.outputTokens)},
        {"total_tokens", rt::makeNumber(*usage.totalTokens)}};
      if (!details.empty()) result["prompt_tokens_details"] = std::move(details);
      return result;
    }

    json::object syntheticCompletion(const std::string& id, const std::string& model, double created, const GeminiTurn& turn,
      const std::optional<tel::UsageTokens>& usage, const std::vector<std::string>& callIds) {
      json::object message{{"role", "assistant"}};
      std::string finishReason = "stop";
      if (!turn.tool_calls.empty()) {
        message["content"] = turn.text.empty() ? json::value(nullptr) : json::value(turn.text);
        json::array calls;
        for (std::size_t index = 0; index < turn.tool_calls.size(); ++index) {
          const auto& call = turn.tool_calls[index];
          json::object function{{"name", *rt::getString(call, "name")}, {"arguments", *rt::getString(call, "arguments")}};
          calls.push_back(json::object{{"id", callIds[index]}, {"type", "function"}, {"function", std::move(function)}});
        }
        message["tool_calls"] = std::move(calls);
        finishReason = "tool_calls";
      } else {
        message["content"] = turn.text;
      }
      json::object result{{"id", id}, {"object", "chat.completion"}, {"created", rt::makeNumber(created)}, {"model", model},
        {"choices", json::array{json::object{{"index", rt::makeNumber(0.0)}, {"message", std::move(message)}, {"finish_reason", finishReason}}}}};
      if (usage) result["usage"] = chatUsageObject(*usage);
      return result;
    }

    payload::DeepSeekResponsesEcho responsesEcho(const json::object& rawRecord) {
      const auto field = [&rawRecord](const char* key) { const auto* value = rt::get(rawRecord, key); return value ? *value : json::value(nullptr); };
      const auto instructions = rt::getString(rawRecord, "instructions");
      return payload::DeepSeekResponsesEcho{field("tools"), field("tool_choice"), field("parallel_tool_calls"),
        instructions && !rt::trim(*instructions).empty() ? std::optional<std::string>(*instructions) : std::nullopt};
    }

    rt::Response failureResponse(const rt::Reason& reason, const tel::UsageContext* context) {
      if (const auto* error = geminiErrorOf(reason)) {
        tel::recordStreamTerminalType(context, error->status_code == 429 ? "rate_limit" : "error");
        return http::openaiError(error->status_code, error->message, error->code);
      }
      if (reason && rt::isError(reason)) {
        const auto name = rt::errorName(reason);
        if (name == "AbortError") {
          tel::recordStreamTerminalType(context, "cancelled");
          return http::openaiError(499, "Request was cancelled.", "request_cancelled", {.type = "server_error", .param = std::optional<std::string>{}});
        }
        if (name == "TimeoutError") {
          tel::recordStreamTerminalType(context, "deadline");
          return http::openaiError(504, "Upstream request exceeded the gateway deadline.", "gateway_timeout", {.type = "server_error"});
        }
      }
      upstream_wire::logRedactedUpstreamError("[ai.ubq.fi] Antigravity request failed:", reason);
      tel::recordStreamTerminalType(context, "error");
      return http::openaiError(502, "Antigravity subscription failed to produce a response.", "gemini_upstream_error");
    }

    bool shouldRecordGeminiUpstreamFailure(const rt::Reason& reason) {
      if (!reason) return false;
      try {
        std::rethrow_exception(reason);
      } catch (const GeminiError& error) {
        return error.status_code >= 500;
      } catch (const rt::JsError& error) {
        return error.name != "AbortError" && error.name != "TimeoutError";
      } catch (...) {
        return true;
      }
    }

    rt::Response unavailableResponse() {
      if (geminiOperatorOptIn()) return http::openaiError(503, "The Antigravity credential is unavailable.", "gemini_cli_unavailable");
      return http::openaiError(503, "Gemini subscription inference is not enabled on this gateway.", "gemini_disabled");
    }

    struct Prepared {
      json::object request;
      std::string model;
      bool stream = false;
      bool includeUsage = false;
      std::string reasoning;
    };

    json::object buildRequest(const json::array& contents, const json::array& declarations,
      const GeminiModelDefinition& definition, std::string_view wireLevel, const std::optional<std::string>& schema,
      const std::optional<std::string>& instructions, std::optional<double> maxOutputTokens) {
      json::array instructionParts;
      instructionParts.push_back(json::object{{"text", std::string(MODEL_INSTRUCTIONS)}});
      if (instructions && !rt::trim(*instructions).empty()) instructionParts.push_back(json::object{{"text", *instructions}});
      json::object request;
      request["systemInstruction"] = json::object{{"role", "user"}, {"parts", std::move(instructionParts)}};
      request["contents"] = contents;
      if (!declarations.empty()) request["tools"] = json::array{json::object{{"functionDeclarations", declarations}}};
      json::object config;
      config["maxOutputTokens"] = rt::makeNumber(rt::Math::min(maxOutputTokens.value_or(definition.max_output_tokens), definition.max_output_tokens));
      config["thinkingConfig"] = json::object{{"includeThoughts", true}, {"thinkingLevel", wireLevel}};
      if (schema) {
        config["responseMimeType"] = "application/json";
        config["responseSchema"] = rt::jsonParse(*schema);
      }
      request["generationConfig"] = std::move(config);
      return request;
    }

    std::optional<std::string> requestedReasoningLevel(const json::object& rawRecord, bool responses) {
      const json::value* value = nullptr;
      if (responses) {
        if (const auto* reasoning = rt::getObject(rawRecord, "reasoning")) value = rt::get(*reasoning, "effort");
      } else {
        value = rt::get(rawRecord, "reasoning_effort");
      }
      if (!value) return std::nullopt;
      const auto normalized = defaults::normalizeReasoningEffort(*value);
      return normalized ? std::optional<std::string>(*normalized) : std::nullopt;
    }

    Prepared prepareCommon(const json::object& rawRecord, const GeminiSelection& selection, bool responses) {
      const auto parsedStream = request_policy::parseStreamField(rt::get(rawRecord, "stream"));
      if (const auto* failure = std::get_if<request_policy::ParseFieldNotOk>(&parsedStream))
        throw GeminiError(400, "gemini_invalid_stream", failure->message);
      Prepared prepared{};
      prepared.model = std::string(selection.model->id) + "-" + selection.level;
      prepared.stream = std::get<request_policy::ParseStreamFieldOk>(parsedStream).value;
      const auto streamOptions = request_policy::parseChatStreamOptions(rt::get(rawRecord, "stream_options"));
      if (const auto* failure = std::get_if<request_policy::ParseFieldNotOk>(&streamOptions))
        throw GeminiError(400, "gemini_invalid_stream_options", failure->message);
      prepared.includeUsage = responses || std::get<request_policy::ParseChatStreamOptionsOk>(streamOptions).includeUsage;
      prepared.reasoning = selection.level;
      return prepared;
    }
  }  // namespace

  namespace {
    struct CallIds {
      std::vector<std::string> values;
      std::vector<std::string> signatures;
    };

    CallIds assignCallIds(const GeminiTurn& turn, const std::string& seed) {
      CallIds ids;
      for (std::size_t index = 0; index < turn.tool_calls.size(); ++index) {
        const auto& call = turn.tool_calls[index];
        const auto upstreamId = rt::getString(call, "call_id");
        const auto callName = rt::getString(call, "name");
        const std::string name = callName ? std::string(*callName) : std::string();
        const std::string material = seed + std::to_string(index) + name;
        const std::string upstream = upstreamId ? std::string(*upstreamId) : std::string();
        ids.values.push_back(upstream.empty() ? normalizedId(material, "call_") : upstream);
        const auto signature = rt::getString(call, "signature");
        ids.signatures.push_back(signature ? std::string(*signature) : std::string("skip_thought_signature_validator"));
        signatureCache().remember(ids.values.back(), ids.signatures.back());
      }
      return ids;
    }

    json::array outputItems(const GeminiTurn& turn, const CallIds& ids) {
      json::array items;
      for (std::size_t index = 0; index < turn.tool_calls.size(); ++index) {
        const auto& call = turn.tool_calls[index];
        items.push_back(json::object{{"type", "function_call"}, {"id", "fc_" + ids.values[index]}, {"call_id", ids.values[index]},
          {"name", *rt::getString(call, "name")}, {"arguments", *rt::getString(call, "arguments")}, {"thoughtSignature", ids.signatures[index]}});
      }
      return items;
    }

    rt::Task<GeminiTurn> runWithAdmission(const Prepared& prepared, const tel::UsageContext* context, const GeminiHandlerOptions& options,
      const rt::AbortSignal& signal, bool& admitted) {
      std::optional<api_key_policy::ApiKeyProviderDispatch> dispatch;
      rt::Reason failure;
      GeminiTurn turn;
      try {
        if (signal.aborted()) rt::rethrow(signal.reason());
        if (context && context->beforeProviderDispatch) {
          auto dispatching = context->beforeProviderDispatch("gemini");
          dispatch = co_await std::move(dispatching);
        }
        if (signal.aborted()) rt::rethrow(signal.reason());
        tel::recordAttemptedProvider(context, "gemini");
        GeminiTurnOptions turnOptions{};
        turnOptions.model = prepared.model;
        turnOptions.reasoning_effort = prepared.reasoning;
        turnOptions.signal = signal;
        turnOptions.onDispatch = [context, &dispatch, &admitted] {
          if (dispatch) dispatch->markTransportStarted();
          admitted = true;
          tel::recordFirstProviderDispatch(context);
        };
        turnOptions.onLit = [context] { tel::recordFirstProviderHeaders(context); };
        auto task = geminiGenerate(prepared.request, std::move(turnOptions), options.runner);
        turn = co_await std::move(task);
      } catch (...) {
        failure = std::current_exception();
      }
      if (dispatch && !admitted) {
        auto cancellation = dispatch->cancelBeforeTransport();
        co_await std::move(cancellation);
      }
      if (failure) rt::rethrow(failure);
      co_return turn;
    }

    /** Fire-and-forget quota observation after a served turn. */
    void scheduleQuotaRefresh() {
      rt::spawn(admin::gemini_quota::refreshSnapshot(rt::path::resolve(rt::process::cwd(), ".data"),
                  admin::gemini_quota::GeminiQuotaOptions{.force_refresh = true}, rt::dateNow()),
        rt::ignoreRejection);
    }
  }  // namespace

  rt::Task<rt::Response> handleGeminiChatCompletions(rt::Request req, json::object rawRecord, std::string modelRaw,
    const tel::UsageContext* usageContext, GeminiHandlerOptions handlerOptions) {
    const rt::AbortSignal requestSignal = openai::inferenceSignal(req, usageContext);
    GeminiHandlerOptions options = handlerOptions;
    if (!options.runner && testRunner()) options.runner = testRunner();
    if (requestSignal.aborted()) {
      tel::recordStreamTerminalType(usageContext, "cancelled");
      co_return http::openaiError(499, "Request was cancelled.", "request_cancelled", {.type = "server_error", .param = std::optional<std::string>{}});
    }
    const auto selection = geminiResolve(modelRaw, requestedReasoningLevel(rawRecord, false).value_or(""));
    if (!selection)
      co_return http::openaiError(400, "Gemini subscription does not support model " + modelRaw + ".", "gemini_model_unknown");
    if (!options.runner) {
      auto ready = geminiSubscriptionReady();
      if (!co_await std::move(ready)) co_return unavailableResponse();
    }
    std::optional<GeminiTurn> turn;
    rt::Reason failure;
    bool admitted = false;
    bool streamRequested = false;
    bool includeUsage = false;
    std::string reasoning;
    try {
      auto prepared = prepareCommon(rawRecord, *selection, false);
      streamRequested = prepared.stream;
      includeUsage = prepared.includeUsage;
      reasoning = prepared.reasoning;
      const auto parts = projectChat(rawRecord);
      const auto declarations = declarationsFor(rawRecord);
      const auto schema = jsonSchemaForChat(rawRecord);
      const auto* level = geminiReasoningLevel(*selection->model, selection->level);
      prepared.request = buildRequest(parts.contents, declarations, *selection->model, level->wire, schema, parts.instructions,
        rt::getNumber(rt::get(rawRecord, "max_completion_tokens")));
      if (usageContext && usageContext->responseTelemetry) {
        usageContext->responseTelemetry->provider = "gemini";
        usageContext->responseTelemetry->reasoning = reasoning;
        usageContext->responseTelemetry->outputTokenAllowance = rt::getNumber(rt::get(rawRecord, "max_completion_tokens"));
      }
      const tel::RecordRequestUsageDetails details{.model = modelRaw, .route = "chat.completions", .stream = prepared.stream, .reasoning = reasoning};
      const auto recording = tel::recordRequestUsage(usageContext, details);
      co_await recording.wait();
      auto task = runWithAdmission(prepared, usageContext, options, requestSignal, admitted);
      turn = co_await std::move(task);
    } catch (...) {
      failure = std::current_exception();
    }
    if (failure) {
      if (admitted && shouldRecordGeminiUpstreamFailure(failure)) health::recordGeminiProviderHealth("upstream_error", 502);
      co_return failureResponse(failure, usageContext);
    }
    const auto usage = geminiUsageTokens(turn->usage);
    const double created = rt::Math::floor(rt::dateNow() / 1000);
    const std::string seed = turn->response_id.value_or("") + turn->text;
    const std::string id = normalizedId(seed, "chatcmpl-");
    const auto ids = assignCallIds(*turn, seed);
    if (usageContext && usageContext->responseTelemetry) usageContext->responseTelemetry->providerRequestId = turn->response_id;
    if (options.refreshQuota) scheduleQuotaRefresh();
    chat::stream_translation::markChatSemanticOutput(usageContext);
    tel::recordTerminalUsage(usageContext, usage, true);
    tel::recordStreamTerminalType(usageContext, "response.completed");
    tel::recordStreamTerminal(usageContext);
    health::recordGeminiProviderHealth("success", 200, {}, turn->response_id);
    rt::Headers headers{{"x-uos-upstream", "gemini"}};
    if (turn->response_id) headers.set("x-uos-provider-request-id", *turn->response_id);
    if (!streamRequested) co_return http::json(200, syntheticCompletion(id, modelRaw, created, *turn, usage, ids.values), headers);
    json::object delta{{"role", "assistant"}};
    const bool toolCall = !turn->tool_calls.empty();
    if (toolCall) {
      delta["content"] = turn->text.empty() ? json::value(nullptr) : json::value(turn->text);
      json::array calls;
      for (std::size_t index = 0; index < turn->tool_calls.size(); ++index) {
        const auto& call = turn->tool_calls[index];
        calls.push_back(json::object{{"index", rt::makeNumber(static_cast<double>(index))}, {"id", ids.values[index]}, {"type", "function"},
          {"function", json::object{{"name", *rt::getString(call, "name")}, {"arguments", *rt::getString(call, "arguments")}}}});
      }
      delta["tool_calls"] = std::move(calls);
    } else {
      delta["content"] = turn->text;
    }
    const std::string finishReason = toolCall ? "tool_calls" : "stop";
    std::string stream = "data: " + rt::jsonStringify(json::object{{"id", id}, {"object", "chat.completion.chunk"}, {"created", rt::makeNumber(created)},
      {"model", modelRaw}, {"choices", json::array{json::object{{"index", rt::makeNumber(0.0)}, {"delta", std::move(delta)}, {"finish_reason", finishReason}}}}}) + "\n\n";
    if (includeUsage && usage)
      stream += "data: " + rt::jsonStringify(json::object{{"id", id}, {"object", "chat.completion.chunk"}, {"created", rt::makeNumber(created)},
        {"model", modelRaw}, {"choices", json::array{}}, {"usage", chatUsageObject(*usage)}}) + "\n\n";
    stream += "data: [DONE]\n\n";
    headers.set("Content-Type", "text/event-stream");
    headers.set("Cache-Control", "no-cache");
    co_return rt::Response(stream, {.status = 200, .headers = headers});
  }

  rt::Task<rt::Response> handleGeminiResponses(rt::Request req, json::object rawRecord, std::string modelRaw,
    const tel::UsageContext* usageContext, GeminiHandlerOptions handlerOptions) {
    const rt::AbortSignal requestSignal = openai::inferenceSignal(req, usageContext);
    GeminiHandlerOptions options = handlerOptions;
    if (!options.runner && testRunner()) options.runner = testRunner();
    if (requestSignal.aborted()) {
      tel::recordStreamTerminalType(usageContext, "cancelled");
      co_return http::openaiError(499, "Request was cancelled.", "request_cancelled", {.type = "server_error", .param = std::optional<std::string>{}});
    }
    const auto selection = geminiResolve(modelRaw, requestedReasoningLevel(rawRecord, true).value_or(""));
    if (!selection)
      co_return http::openaiError(400, "Gemini subscription does not support model " + modelRaw + ".", "gemini_model_unknown");
    if (!options.runner) {
      auto ready = geminiSubscriptionReady();
      if (!co_await std::move(ready)) co_return unavailableResponse();
    }
    std::optional<GeminiTurn> turn;
    rt::Reason failure;
    bool admitted = false;
    bool streamRequested = false;
    std::string reasoning;
    try {
      auto prepared = prepareCommon(rawRecord, *selection, true);
      streamRequested = prepared.stream;
      reasoning = prepared.reasoning;
      const auto input = ::uos::responses_request::normalizeResponsesInput(rt::get(rawRecord, "input"));
      if (const auto* invalidInput = std::get_if<::uos::responses_request::ResponsesStepNotOk>(&input)) co_return invalidInput->response;
      const auto parts = projectResponses(rawRecord,
        std::get<::uos::responses_request::ResponsesStepOk<std::vector<::uos::types::ResponseInputItem>>>(input).value);
      const auto declarations = declarationsFor(rawRecord);
      const auto schema = jsonSchemaForResponses(rawRecord);
      const auto* level = geminiReasoningLevel(*selection->model, selection->level);
      prepared.request = buildRequest(parts.contents, declarations, *selection->model, level->wire, schema, parts.instructions,
        rt::getNumber(rt::get(rawRecord, "max_output_tokens")));
      if (usageContext && usageContext->responseTelemetry) {
        usageContext->responseTelemetry->provider = "gemini";
        usageContext->responseTelemetry->reasoning = reasoning;
        usageContext->responseTelemetry->outputTokenAllowance = rt::getNumber(rt::get(rawRecord, "max_output_tokens"));
        usageContext->responseTelemetry->semanticOutputObserved = false;
      }
      const tel::RecordRequestUsageDetails details{.model = modelRaw, .route = "responses", .stream = prepared.stream, .reasoning = reasoning};
      const auto recording = tel::recordRequestUsage(usageContext, details);
      co_await recording.wait();
      auto task = runWithAdmission(prepared, usageContext, options, requestSignal, admitted);
      turn = co_await std::move(task);
    } catch (...) {
      failure = std::current_exception();
    }
    if (failure) {
      if (admitted && shouldRecordGeminiUpstreamFailure(failure)) health::recordGeminiProviderHealth("upstream_error", 502);
      co_return failureResponse(failure, usageContext);
    }
    const auto usage = geminiUsageTokens(turn->usage);
    const double created = rt::Math::floor(rt::dateNow() / 1000);
    const std::string seed = turn->response_id.value_or("") + turn->text;
    const std::string responseId = normalizedId(seed, "resp_");
    const std::string chatId = normalizedId(seed, "chatcmpl-");
    const auto ids = assignCallIds(*turn, seed);
    if (usageContext && usageContext->responseTelemetry) usageContext->responseTelemetry->providerRequestId = turn->response_id;
    const auto echo = responsesEcho(rawRecord);
    const auto completion = syntheticCompletion(chatId, modelRaw, created, *turn, usage, ids.values);
    rt::Headers headers{{"x-uos-upstream", "gemini"}};
    if (turn->response_id) headers.set("x-uos-provider-request-id", *turn->response_id);
    if (options.refreshQuota) scheduleQuotaRefresh();
    chat::stream_translation::markChatSemanticOutput(usageContext);
    tel::recordTerminalUsage(usageContext, usage, true);
    tel::recordStreamTerminalType(usageContext, "response.completed");
    tel::recordStreamTerminal(usageContext);
    health::recordGeminiProviderHealth("success", 200, {}, turn->response_id);
    auto body = payload::toDeepSeekResponsesPayload(completion, modelRaw, responseId, echo);
    auto items = outputItems(*turn, ids);
    if (!items.empty()) rt::objectSet(body, "output", items);
    if (!streamRequested) co_return http::json(200, body, headers);
    auto translator = deepseek::responses_stream::createDeepSeekResponsesStreamTranslator(modelRaw, responseId, echo, created);
    auto events = translator.open();
    json::object delta{{"role", "assistant"}};
    const bool toolCall = !turn->tool_calls.empty();
    if (toolCall) {
      delta["content"] = turn->text.empty() ? json::value(nullptr) : json::value(turn->text);
      json::array calls;
      for (std::size_t index = 0; index < turn->tool_calls.size(); ++index) {
        const auto& call = turn->tool_calls[index];
        calls.push_back(json::object{{"index", rt::makeNumber(static_cast<double>(index))}, {"id", ids.values[index]}, {"type", "function"},
          {"function", json::object{{"name", *rt::getString(call, "name")}, {"arguments", *rt::getString(call, "arguments")}}}});
      }
      delta["tool_calls"] = std::move(calls);
    } else {
      delta["content"] = turn->text;
    }
    json::object completionChunk{{"choices", json::array{json::object{{"index", rt::makeNumber(0.0)}, {"delta", std::move(delta)},
      {"finish_reason", toolCall ? "tool_calls" : "stop"}}}}};
    if (usage) completionChunk["usage"] = chatUsageObject(*usage);
    auto pushed = translator.push(completionChunk);
    events.insert(events.end(), pushed.begin(), pushed.end());
    auto terminal = translator.finish();
    events.insert(events.end(), terminal.begin(), terminal.end());
    std::string encoded;
    double sequence = 0;
    for (auto& event : events) {
      rt::objectSet(event, "sequence_number", rt::makeNumber(sequence++));
      encoded += deepseek::responses_stream::encodeResponsesEvent(event);
    }
    headers.set("Content-Type", "text/event-stream");
    headers.set("Cache-Control", "no-cache");
    co_return rt::Response(encoded, {.status = 200, .headers = headers});
  }
}

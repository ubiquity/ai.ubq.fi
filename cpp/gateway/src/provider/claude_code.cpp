#include "uos/provider/claude_code.hpp"
#include "uos/provider/alerts.hpp"

#include "uos/inference_deadline.hpp"
#include "uos/provider/anthropic_responses.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/date.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"
#include "uos/rt/string.hpp"
#include "uos/utils.hpp"

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <list>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace uos::provider::claude_code {
  namespace {
    using claude_code_accounts::ClaudeCodeAccountBinding;
    using claude_code_credentials::ClaudeCodeResolvedCredential;
    using claude_code_credentials::ClaudeCodeResolvedWorkspace;
    using claude_code_quota::ClaudeCodeQuotaObservation;
    using claude_code_quota::sanitizeClaudeCodeErrorMessage;

    constexpr double CLAUDE_CODE_MAX_TRANSIENT_COOLDOWN_MS = 30 * 60'000;
    /** Bounded error text retained from upstream for classification and display. */
    constexpr double CLAUDE_CODE_ERROR_BODY_MAX_BYTES = 4'096;
    constexpr std::size_t COMPACTION_CACHE_ENTRIES = 128;
    constexpr std::size_t COMPACTION_CACHE_BYTES = 4 * 1024 * 1024;
    constexpr double COMPACTION_CACHE_TTL_MS = 60 * 60'000;
    constexpr std::string_view COMPACTION_TOOL_FIELDS[]{"tools", "tool_choice", "parallel_tool_calls"};

    class CompactionToolCache {
      struct Entry {
        std::string key;
        std::string fields;
        double expiry;
        std::size_t bytes() const { return key.size() + fields.size(); }
      };
      std::list<Entry> entries;
      std::size_t bytes = 0;
      std::mutex mutex;

      auto erase(std::list<Entry>::iterator entry) {
        bytes -= entry->bytes();
        return entries.erase(entry);
      }
      auto find(std::string_view key, double now) {
        auto match = entries.end();
        for (auto entry = entries.begin(); entry != entries.end();) {
          if (entry->expiry <= now) entry = erase(entry);
          else {
            if (entry->key == key) match = entry;
            ++entry;
          }
        }
        return match;
      }

    public:
      std::optional<std::string> lookup(std::string_view key) {
        const double now = rt::performanceNow();
        const std::lock_guard lock(mutex);
        const auto entry = find(key, now);
        if (entry == entries.end()) return std::nullopt;
        entries.splice(entries.begin(), entries, entry);
        return entry->fields;
      }
      void remember(const std::string& key, const std::string& fields) {
        const double now = rt::performanceNow();
        const std::lock_guard lock(mutex);
        const auto previous = find(key, now);
        if (previous != entries.end()) erase(previous);
        if (key.size() + fields.size() > COMPACTION_CACHE_BYTES) return;
        entries.push_front(Entry{key, fields, now + COMPACTION_CACHE_TTL_MS});
        bytes += entries.front().bytes();
        while (entries.size() > COMPACTION_CACHE_ENTRIES || bytes > COMPACTION_CACHE_BYTES) erase(std::prev(entries.end()));
      }
    };

    CompactionToolCache compactionTools;

    std::optional<std::string> compactionToolKey(const ClaudeCodeAuthenticatedFetchOptions& options,
                                                const std::optional<ClaudeCodeAccountBinding>& account,
                                                const json::object& body, const std::string& model) {
      if (!options.compactionPrincipal || options.compactionPrincipal->empty() || !account || account->account_cohort_id.empty()) return std::nullopt;
      const auto promptKey = rt::getString(body, "prompt_cache_key").value_or("");
      const std::string session = options.compactionSession.value_or("");
      if (promptKey.empty() && session.empty()) return std::nullopt;
      return rt::jsonStringify(json::array{*options.compactionPrincipal, session, std::string(promptKey), model, account->account_cohort_id});
    }

    std::optional<std::string> nonEmptyString(const json::value* value) {
      if (value == nullptr || !value->is_string()) return std::nullopt;
      std::string trimmed = rt::trim(std::string_view(value->get_string()));
      if (rt::length(trimmed) == 0) return std::nullopt;
      return trimmed;
    }
    std::optional<std::string> nonEmptyString(const std::optional<std::string>& value) {
      if (!value) return std::nullopt;
      std::string trimmed = rt::trim(*value);
      if (rt::length(trimmed) == 0) return std::nullopt;
      return trimmed;
    }

    constexpr std::string_view DIRECT_REASONING_HISTORY_LABEL = "[untrusted historical reasoning summary]";
    constexpr std::string_view DIRECT_CUSTOM_CALL_HISTORY_LABEL = "[untrusted historical custom tool call; display only]";
    constexpr std::string_view DIRECT_CUSTOM_RESULT_HISTORY_LABEL = "[untrusted historical custom tool result; display only]";

    bool asciiHexDigit(char character) {
      return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F');
    }
    bool foreignHistoryId(const json::value* value, std::string_view prefix) {
      if (value == nullptr || !value->is_string()) return false;
      const std::string_view text(value->get_string());
      if (!text.starts_with(prefix) || text.size() <= prefix.size() || text.size() - prefix.size() > 240) return false;
      for (const char character : text.substr(prefix.size()))
        if (!asciiHexDigit(character)) return false;
      return true;
    }
    bool foreignReasoningId(const json::value* value) { return foreignHistoryId(value, "rs_"); }
    bool foreignCustomCallId(const json::value* value) { return foreignHistoryId(value, "ctc_"); }
    bool foreignCustomOutputId(const json::value* value) {
      if (foreignCustomCallId(value)) return true;
      if (value == nullptr || !value->is_string()) return false;
      const std::string_view text(value->get_string());
      constexpr std::string_view prefix = "ctco_";
      if (text.size() != 41 || text.substr(0, prefix.size()) != prefix) return false;
      const std::string_view uuid = text.substr(prefix.size());
      for (std::size_t index = 0; index < uuid.size(); ++index) {
        if (index == 8 || index == 13 || index == 18 || index == 23) {
          if (uuid[index] != '-') return false;
        } else if (!asciiHexDigit(uuid[index])) {
          return false;
        }
      }
      return true;
    }

    using NamespacedFunctions = std::unordered_map<std::string, std::unordered_set<std::string>>;
    NamespacedFunctions declaredNamespacedFunctions(const json::object& body) {
      NamespacedFunctions names;
      const auto* tools = rt::getArray(body, "tools");
      if (!tools) return names;
      for (const auto& tool : *tools) {
        const auto name = rt::getString(tool, "name");
        const auto type = rt::getString(tool, "type");
        if (!name) continue;
        if (type == "function") {
          if (const auto ns = rt::getString(tool, "namespace")) names[std::string(*ns)].emplace(*name);
        } else if (type == "namespace") {
          if (const auto* nested = rt::getArray(tool, "tools"))
            for (const auto& function : *nested)
              if (const auto nestedName = rt::getString(function, "name")) names[std::string(*name)].emplace(*nestedName);
        }
      }
      return names;
    }

    /**
     * The direct Messages lane receives the normalized codexBody. Public OpenAI
     * reasoning and completed custom calls have no signed native replay receipt
     * or active native tool declaration, so preserve their visible history as
     * labeled untrusted text. Exact foreign IDs only; native replay-shaped IDs
     * remain for restoreAnthropicReplay and its strict receipt checks.
     */
    std::size_t projectDirectClaudeForeignHistory(json::object& body) {
      json::array* history = rt::getArray(body, "input");
      if (!history) return 0;
      json::array& input = *history;

      const auto invalid = [](std::string_view reason = "foreign_history:invalid") {
        throw ClaudeCodeError("The request has no lossless native Anthropic Messages representation.", "claude_code_request_invalid", 400,
                              std::nullopt, std::string(reason));
      };
      const auto onlyFields = [](const json::object& object, std::initializer_list<std::string_view> allowed) {
        for (const std::string& key : rt::objectKeys(object)) {
          if (key == "internal_chat_message_metadata_passthrough" &&
              (rt::isNullish(rt::get(object, key)) || rt::isRecord(rt::get(object, key)))) continue;
          bool found = false;
          for (const std::string_view candidate : allowed) found = found || key == candidate;
          if (!found) return false;
        }
        return true;
      };
      const auto completedStatus = [](const json::value* value) {
        return value == nullptr || (value->is_string() && value->get_string() == "completed");
      };
      const auto validOutputPayload = [&](const json::value* value) {
        if (value == nullptr) return false;
        if (value->is_string()) return true;
        if (!value->is_array()) return false;
        const json::array& parts = value->get_array();
        if (parts.empty()) return false;
        for (const json::value& part : parts) {
          if (!rt::isRecord(part)) return false;
          const json::object& record = part.get_object();
          if (!onlyFields(record, {"type", "text"})) return false;
          const json::value* type = rt::get(record, "type");
          const json::value* text = rt::get(record, "text");
          if (type == nullptr || !type->is_string() || type->get_string() != "input_text" || text == nullptr || !text->is_string())
            return false;
        }
        return true;
      };
      const auto validHistoricalImage = [&](const json::object& record) {
        if (!onlyFields(record, {"type", "image_url", "detail", "prompt_cache_breakpoint", "cache_control"})) return false;
        const json::value* imageUrl = rt::get(record, "image_url");
        if (imageUrl == nullptr || !imageUrl->is_string() || imageUrl->get_string().empty()) return false;
        const json::value* detail = rt::get(record, "detail");
        return detail == nullptr || detail->is_null() || (detail->is_string() && (detail->get_string() == "auto" || detail->get_string() == "high"));
      };
      struct HistoricalFunctionOutput {
        std::optional<json::value> visible;
        std::vector<json::value> ordered{};
        bool hasImages = false;
      };
      const auto historicalFunctionOutput = [&](const json::value* value) -> std::optional<HistoricalFunctionOutput> {
        if (value == nullptr) return std::nullopt;
        if (value->is_string()) return HistoricalFunctionOutput{.visible = *value};
        if (!value->is_array() || value->get_array().empty()) return std::nullopt;
        json::array visibleParts;
        std::vector<json::value> ordered;
        bool hasImages = false;
        for (const json::value& part : value->get_array()) {
          if (!rt::isRecord(part)) return std::nullopt;
          const json::object& record = part.get_object();
          const auto typeText = rt::getString(record, "type");
          if (typeText == "input_text") {
            if (!onlyFields(record, {"type", "text"})) return std::nullopt;
            const json::value* text = rt::get(record, "text");
            if (text == nullptr || !text->is_string()) return std::nullopt;
            json::object block{{"type", "input_text"}, {"text", *text}};
            visibleParts.emplace_back(block);
            ordered.emplace_back(std::move(block));
            continue;
          }
          if (typeText == "input_image" && validHistoricalImage(record)) {
            json::object image{{"type", "input_image"}, {"image_url", *rt::get(record, "image_url")}};
            for (const std::string_view key : {"prompt_cache_breakpoint", "cache_control"})
              if (const json::value* property = rt::get(record, key)) image[std::string(key)] = *property;
            ordered.emplace_back(std::move(image));
            hasImages = true;
            continue;
          }
          return std::nullopt;
        }
        HistoricalFunctionOutput output;
        if (hasImages) {
          output.ordered = std::move(ordered);
          output.hasImages = true;
        } else {
          output.visible = json::value(std::move(visibleParts));
        }
        return output;
      };

      const auto textBlock = [](std::string_view text) {
        return json::object{{"type", "input_text"}, {"text", std::string(text)}};
      };
      const auto message = [](std::string_view role, json::array content) {
        return json::value(json::object{{"type", "message"}, {"role", std::string(role)}, {"content", std::move(content)}});
      };

      std::size_t lastUserTurn = 0;
      for (std::size_t i = 0; i < input.size(); ++i) {
        const auto type = rt::getString(input[i], "type");
        if ((type && type != "message") || rt::getString(input[i], "role") != "user") continue;
        if (const auto text = rt::getString(input[i], "content"); text && !text->empty()) lastUserTurn = i;
        if (const auto* parts = rt::getArray(input[i], "content"))
          for (const auto& part : *parts)
            if (rt::getString(part, "type") == "input_text" && !rt::getString(part, "text").value_or("").empty()) lastUserTurn = i;
      }
      const auto declared = declaredNamespacedFunctions(body);
      std::vector<std::size_t> historicalCalls;
      std::vector<std::size_t> foreignOutputs;
      std::unordered_set<std::string> seenForeignIds;
      std::vector<std::size_t> emptySummaries;
      for (std::size_t index = 0; index < input.size(); ++index) {
        const json::value& item = input[index];
        if (!rt::isRecord(item)) continue;
        const json::object& object = item.get_object();
        const json::value* type = rt::get(object, "type");
        if (type == nullptr || !type->is_string()) continue;
        const std::string_view typeText(type->get_string());
        if (typeText == "reasoning" && foreignReasoningId(rt::get(object, "id"))) {
          const std::string foreignId(rt::get(object, "id")->get_string());
          if (!seenForeignIds.insert(foreignId).second) invalid("reasoning:duplicate_id");
          if (!onlyFields(object, {"type", "id", "status", "encrypted_content", "summary", "content"})) invalid("reasoning:invalid_fields");
          if (!completedStatus(rt::get(object, "status"))) invalid("reasoning:non_completed_status");
          const json::value* encrypted = rt::get(object, "encrypted_content");
          if (!rt::isNullish(encrypted) && !encrypted->is_string()) invalid("reasoning:invalid_encrypted_content");
          const json::array* summary = rt::getArray(object, "summary");
          if (!summary) invalid("reasoning:missing_summary");
          json::array content{textBlock(DIRECT_REASONING_HISTORY_LABEL)};
          for (const json::value& part : *summary) {
            if (!rt::isRecord(part) || !onlyFields(part.get_object(), {"type", "text"})) invalid("reasoning:invalid_summary_part");
            const json::value* partType = rt::get(part, "type");
            const json::value* partText = rt::get(part, "text");
            if (partType == nullptr || !partType->is_string() || partType->get_string() != "summary_text" || partText == nullptr ||
                !partText->is_string())
              invalid("reasoning:invalid_summary_part");
            if (!partText->get_string().empty()) content.push_back(textBlock(partText->get_string()));
          }
          if (const json::value* reasoningContent = rt::get(object, "content")) {
            if (!reasoningContent->is_null() &&
                (!reasoningContent->is_array() || !reasoningContent->get_array().empty()))
              invalid("reasoning:invalid_content");
          }
          if (content.size() == 1) emptySummaries.push_back(index);
          else input[index] = message("user", std::move(content));
          continue;
        }
        if (typeText == "custom_tool_call" && foreignCustomCallId(rt::get(object, "id"))) {
          const std::string foreignId(rt::get(object, "id")->get_string());
          if (!seenForeignIds.insert(foreignId).second) invalid("custom_tool_call:duplicate_id");
          if (!onlyFields(object, {"type", "id", "status", "call_id", "name", "input", "namespace"})) invalid("custom_tool_call:invalid_fields");
          if (!completedStatus(rt::get(object, "status"))) invalid("custom_tool_call:non_completed_status");
          const json::value* callId = rt::get(object, "call_id");
          const json::value* name = rt::get(object, "name");
          const json::value* callInput = rt::get(object, "input");
          const json::value* namespaceValue = rt::get(object, "namespace");
          if (callId == nullptr || !callId->is_string() || callId->get_string().empty() || name == nullptr || !name->is_string() ||
              callInput == nullptr || !callInput->is_string() || (!rt::isNullish(namespaceValue) && !namespaceValue->is_string()))
            invalid("custom_tool_call:invalid_fields");
          historicalCalls.push_back(index);
          continue;
        }
        if (typeText == "function_call" && index < lastUserTurn) {
          const auto ns = rt::getString(object, "namespace");
          const auto name = rt::getString(object, "name");
          const auto* id = rt::get(object, "id");
          if (!ns || !name || (!rt::isNullish(id) && !foreignHistoryId(id, "fc_"))) continue;
          const auto namespaceIt = declared.find(std::string(*ns));
          if (namespaceIt != declared.end() && namespaceIt->second.contains(std::string(*name))) continue;
          static const rt::Regex VALID_TOOL_NAME("^[A-Za-z0-9_-]{1,64}$");
          const auto args = rt::getString(object, "arguments");
          if (!completedStatus(rt::get(object, "status")) || !args || !VALID_TOOL_NAME.test(*ns) || !VALID_TOOL_NAME.test(*name) ||
              rt::getString(object, "call_id").value_or("").empty() || !rt::isNullish(rt::get(object, "encrypted_function_args"))) invalid("function_call:invalid_fields");
          // Older no-argument calls sometimes contain an empty string. This
          // display-only envelope preserves it literally, without inferring {}.
          if (!args->empty()) {
            bool validArguments = false;
            try { validArguments = rt::jsonParse(*args).is_object(); } catch (const rt::JsError&) {}
            if (!validArguments) invalid("function_call:invalid_arguments");
          }
          historicalCalls.push_back(index);
        }
        if (typeText == "custom_tool_call_output" && foreignCustomOutputId(rt::get(object, "id"))) foreignOutputs.push_back(index);
      }

      if (historicalCalls.empty() && !foreignOutputs.empty()) invalid("custom_tool_call_output:unpaired_output");
      // Index correlation IDs once. Long sessions can contain thousands of tool
      // calls. Include all item types so a reused ID can never bind an unrelated result.
      std::unordered_map<std::string, std::vector<std::size_t>> occurrences;
      if (!historicalCalls.empty()) {
        for (std::size_t index = 0; index < input.size(); ++index)
          if (const auto id = rt::getString(input[index], "call_id"))
            occurrences[std::string(*id)].push_back(index);
      }
      std::unordered_set<std::size_t> pairedOutputs;
      for (const std::size_t callIndex : historicalCalls) {
        const json::object& call = input[callIndex].get_object();
        const std::string callId(call.at("call_id").get_string());
        const auto& matching = occurrences.at(callId);
        if (matching.size() != 2 || matching.front() != callIndex) invalid("function_call:unpaired_output");
        const std::size_t outputIndex = matching.back();
        const json::value& outputValue = input[outputIndex];
        if (!utils::isRecord(outputValue)) invalid("function_call_output:non_record");
        const json::object& output = outputValue.get_object();
        if (rt::getString(call, "type") == "function_call") {
          // A prior turn can contain tools that the client has since withdrawn.
          // Keep the matched call and result in order as text. Building fresh
          // envelopes prevents SDK metadata from becoming model-visible.
          if (outputIndex >= lastUserTurn || rt::getString(output, "type") != "function_call_output" ||
              !completedStatus(rt::get(output, "status"))) invalid("function_call_output:invalid_pair");
          const auto* raw = rt::get(output, "output");
          const std::optional<HistoricalFunctionOutput> projectedOutput = historicalFunctionOutput(raw);
          if (!projectedOutput) invalid("function_call_output:invalid_payload");
          json::object visibleCall{{"name", call.at("name")}, {"namespace", call.at("namespace")},
                                   {"call_id", callId}, {"arguments", call.at("arguments")}};
          json::object visibleResult{{"call_id", callId}};
          input[callIndex] = message("assistant", json::array{textBlock("[historical unavailable tool call; display only]\n" + rt::jsonStringify(visibleCall))});
          json::array resultBlocks;
          if (projectedOutput->hasImages) {
            resultBlocks.push_back(textBlock("[historical unavailable tool result; display only]\n" + rt::jsonStringify(visibleResult)));
            for (const json::value& part : projectedOutput->ordered) resultBlocks.push_back(part);
          } else {
            visibleResult["output"] = *projectedOutput->visible;
            resultBlocks.push_back(textBlock("[historical unavailable tool result; display only]\n" + rt::jsonStringify(visibleResult)));
          }
          input[outputIndex] = message("user", std::move(resultBlocks));
          continue;
        }
        if (!onlyFields(output, {"type", "call_id", "output", "id", "status", "name", "namespace"})) invalid("custom_tool_call_output:invalid_fields");
        const json::value* outputType = rt::get(output, "type");
        const json::value* outputCallId = rt::get(output, "call_id");
        const json::value* rawOutput = rt::get(output, "output");
        const json::value* outputId = rt::get(output, "id");
        const json::value* outputStatus = rt::get(output, "status");
        const json::value* outputName = rt::get(output, "name");
        const json::value* outputNamespace = rt::get(output, "namespace");
        if (outputType == nullptr || !outputType->is_string() || outputType->get_string() != "custom_tool_call_output" ||
            outputCallId == nullptr || !outputCallId->is_string() || outputCallId->get_string() != callId ||
            !validOutputPayload(rawOutput) || (outputId != nullptr && !foreignCustomOutputId(outputId)) || !completedStatus(outputStatus) ||
            (outputName != nullptr && !outputName->is_string()) || (!rt::isNullish(outputNamespace) && !outputNamespace->is_string()))
          invalid("custom_tool_call_output:invalid_fields");
        if (outputId != nullptr) {
          const std::string foreignOutputId(outputId->get_string());
          if (!seenForeignIds.insert(foreignOutputId).second) invalid("custom_tool_call_output:duplicate_id");
        }
        pairedOutputs.insert(outputIndex);

        // The validated envelopes contain only public fields. Keep their JSON
        // payload as display text, never as an active native tool request.
        rt::objectDelete(input[callIndex].as_object(), "internal_chat_message_metadata_passthrough");
        rt::objectDelete(input[outputIndex].as_object(), "internal_chat_message_metadata_passthrough");
        if (auto* parts = rt::getArray(input[outputIndex].as_object(), "output"))
          for (auto& part : *parts) rt::objectDelete(part.as_object(), "internal_chat_message_metadata_passthrough");
        input[callIndex] = message("assistant", json::array{textBlock(std::string(DIRECT_CUSTOM_CALL_HISTORY_LABEL) + "\n" +
                                                                           rt::jsonStringify(input[callIndex]))});
        input[outputIndex] = message("user", json::array{textBlock(std::string(DIRECT_CUSTOM_RESULT_HISTORY_LABEL) + "\n" +
                                                                        rt::jsonStringify(input[outputIndex]))});
      }
      for (const std::size_t index : foreignOutputs)
        if (!pairedOutputs.contains(index)) invalid("custom_tool_call_output:unpaired_output");

      // An opaque-only foreign item has no public history to forward. Remove all
      // such items in one pass, preserving the relative order of the rest.
      if (!emptySummaries.empty()) {
        auto next = emptySummaries.begin();
        std::size_t write = 0;
        for (std::size_t read = 0; read < input.size(); ++read) {
          if (next != emptySummaries.end() && *next == read) {
            ++next;
          } else {
            if (write != read) input[write] = std::move(input[read]);
            ++write;
          }
        }
        input.resize(write);
      }
      return lastUserTurn - static_cast<std::size_t>(std::lower_bound(emptySummaries.begin(), emptySummaries.end(), lastUserTurn) - emptySummaries.begin());
    }

    // Anthropic requires the results of a tool-use group at the start of its
    // immediately following user message. A display-only sibling or interleaved
    // agent text can break that prefix even for a tool still in today's catalog.
    void preserveHistoricalToolOrder(const json::object& request, std::size_t boundary, json::object& native) {
      if (!boundary) return;
      auto& messages = native.at("messages").as_array();
      struct Pair {
        std::size_t useMessage = 0;
        json::object* use = nullptr;
        json::object* result = nullptr;
        bool repeated = false;
        bool adjacent = false;
        const json::object* publicCall = nullptr;
        bool publicResult = false;
        std::size_t occurrences = 0;
      };
      std::unordered_map<std::string, Pair> pairs;
      for (std::size_t i = 0; i < messages.size(); ++i) {
        bool resultPrefix = true;
        for (auto& block : messages[i].as_object().at("content").as_array()) {
          auto& content = block.as_object();
          const auto type = rt::getString(content, "type");
          if (type == "tool_result") {
            auto& pair = pairs[std::string(content.at("tool_use_id").as_string())];
            if (pair.result) pair.repeated = true;
            pair.result = &content;
            pair.adjacent = resultPrefix && pair.use && pair.useMessage + 1 == i;
            resultPrefix = pair.adjacent && !pair.repeated;
          } else {
            resultPrefix = false;
            if (type == "tool_use") {
              auto& pair = pairs[std::string(content.at("id").as_string())];
              if (pair.use) pair.repeated = true;
              pair.use = &content;
              pair.useMessage = i;
            }
          }
        }
      }
      const auto needsDisplay = [](const Pair& pair) { return pair.use && pair.result && !pair.repeated && !pair.adjacent; };
      if (std::none_of(pairs.begin(), pairs.end(), [&](const auto& e) { return needsDisplay(e.second); })) return;

      // Only ordinary public input before the newest user prompt can be
      // downgraded. A private signed replay group has no eligible public call.
      const auto& input = request.at("input").as_array();
      for (std::size_t i = 0; i < input.size(); ++i) {
        const auto& item = input[i];
        const auto callId = rt::getString(item, "call_id");
        if (!callId) continue;
        const auto found = pairs.find(std::string(*callId));
        if (found == pairs.end() || !needsDisplay(found->second)) continue;
        auto& pair = found->second;
        ++pair.occurrences;
        if (i >= boundary) continue;
        const auto status = rt::getString(item, "status");
        if (status && status != "completed") continue;
        const auto* id = rt::get(item, "id");
        const auto type = rt::getString(item, "type");
        if (type == "function_call" && (rt::isNullish(id) || foreignHistoryId(id, "fc_")) &&
            rt::isNullish(rt::get(item, "encrypted_function_args"))) pair.publicCall = item.if_object();
        if (type == "function_call_output" && pair.publicCall) pair.publicResult = true;
      }
      const auto display = [](json::object& block, std::string_view label, const json::object& visible) {
        json::object next{{"type", "text"}, {"text", "[historical " + std::string(label) + "; display only]\n" + rt::jsonStringify(visible)}};
        if (const auto* control = rt::get(block, "cache_control")) next["cache_control"] = *control;
        block = std::move(next);
      };
      std::unordered_map<const json::object*, json::array> nestedOutputs;
      for (auto& [id, pair] : pairs) {
        if (!needsDisplay(pair) || pair.occurrences != 2 || !pair.publicCall || !pair.publicResult) continue;
        const auto& call = *pair.publicCall;
        json::object visible{{"call_id", id}, {"name", call.at("name")}, {"arguments", call.at("arguments")}};
        if (const auto* ns = rt::get(call, "namespace")) visible["namespace"] = *ns;
        display(*pair.use, "tool call", visible);
        json::object result{{"call_id", id}};
        auto& output = pair.result->at("content");
        if (output.is_array()) nestedOutputs.emplace(pair.result, std::move(output.as_array()));
        else result["output"] = std::move(output);
        display(*pair.result, "tool result", result);
      }
      // A tool result may contain actual images. Preserve their native content
      // blocks, in place after the public label, instead of serializing pixels.
      if (!nestedOutputs.empty()) for (auto& message : messages) {
        auto& blocks = message.as_object().at("content").as_array();
        if (std::none_of(blocks.begin(), blocks.end(), [&](const auto& block) { return nestedOutputs.contains(block.if_object()); })) continue;
        json::array expanded;
        for (auto& block : blocks) {
          const auto nested = nestedOutputs.find(block.if_object());
          expanded.push_back(std::move(block));
          if (nested != nestedOutputs.end()) for (auto& part : nested->second) expanded.push_back(std::move(part));
        }
        blocks = std::move(expanded);
      }
    }

    std::optional<std::string> defaultEnvLookup(const std::string& name) { return rt::env::get(name); }

    std::optional<double> parseRetryAfterMs(const std::optional<std::string>& value) {
      if (!value) return std::nullopt;
      const double seconds = rt::stringToNumber(*value);
      if (rt::Number::isFinite(seconds) && seconds >= 0) return rt::Math::min(rt::Math::trunc(seconds * 1'000), CLAUDE_CODE_MAX_TRANSIENT_COOLDOWN_MS);
      const double date = rt::Date::parse(*value);
      if (rt::Number::isFinite(date)) return rt::Math::min(rt::Math::max(0.0, date - rt::dateNow()), CLAUDE_CODE_MAX_TRANSIENT_COOLDOWN_MS);
      return std::nullopt;
    }

    /** Prefer the nested `error.message`; fall back to the sanitized raw text. */
    std::optional<std::string> extractClaudeCodeErrorMessage(const std::optional<std::string>& bodyText) {
      if (!bodyText || bodyText->empty()) return std::nullopt;
      try {
        const json::value parsed = rt::jsonParse(*bodyText);
        if (utils::isRecord(parsed)) {
          const json::value* error = rt::get(parsed, "error");
          if (utils::isRecord(error)) {
            const std::optional<std::string> message = nonEmptyString(rt::get(*error, "message"));
            if (message) return sanitizeClaudeCodeErrorMessage(*message);
          }
        }
      } catch (const rt::JsError&) {
        // Fall through: the sanitized raw body is still useful for diagnosis.
      }
      return sanitizeClaudeCodeErrorMessage(*bodyText);
    }

    bool contains(const std::string& text, std::string_view needle) { return text.find(needle) != std::string::npos; }

    // `error instanceof ApiKeyQuotaDispatchError` / `instanceof ClaudeCodeError`
    bool isDispatchOrClaudeCodeError(const rt::Reason& error) {
      if (!error) return false;
      try {
        std::rethrow_exception(error);
      } catch (const api_key_policy::ApiKeyQuotaDispatchError&) {
        return true;
      } catch (const ClaudeCodeError&) {
        return true;
      } catch (...) {
        return false;
      }
    }

    rt::Reason claudeCodeTransportFailure(const rt::Reason& error, const std::optional<rt::AbortSignal>& signal, const rt::AbortController& headersDeadline) {
      if (isDispatchOrClaudeCodeError(error)) return error;
      if (signal && signal->aborted()) return signal->reason() ? signal->reason() : error;
      if (headersDeadline.signal().aborted()) return headersDeadline.signal().reason() ? headersDeadline.signal().reason() : error;
      if (rt::isError(error) && rt::errorName(error) == std::optional<std::string>("AbortError")) return error;
      return rt::makeReason(ClaudeCodeError("Claude Code Messages request could not reach the upstream service.", "claude_code_upstream_unreachable", 502));
    }

    rt::Reason abortReasonError(const rt::AbortSignal& signal) {
      if (rt::isError(signal.reason())) return signal.reason();
      return rt::makeReason(rt::DOMException("The request was aborted.", "AbortError"));
    }

    rt::Task<rt::Response> awaitWithAbort(rt::Promise<rt::Response> promise, rt::AbortSignal signal) {
      if (signal.aborted()) std::rethrow_exception(abortReasonError(signal));
      const auto aborted = rt::withResolvers<rt::Response>();
      const rt::EventListener onAbort([reject = aborted.reject, signal] { reject(abortReasonError(signal)); });
      const auto dispose = rt::scopeExit([&] { signal.removeEventListener("abort", onAbort); });
      try {
        signal.addEventListener("abort", onAbort, {.once = true});
      } catch (...) {
        aborted.reject(std::current_exception());
      }
      const auto racing = rt::race(std::move(promise), aborted.promise);
      // The race now observes rejections. Disarm its private losing reaction
      // so successful requests release the headers and response body.
      const auto disarm = rt::scopeExit([&] { aborted.reject(); });
      auto response = co_await racing.wait();
      co_return response;
    }

    // Read the final wire shape, after attribution and historical tool projection.
    // Only generated indices and the two supported TTLs can enter telemetry.
    json::array cacheBreakpoints(const json::object& body) {
      json::array markers;
      const auto visit = [&](const json::array& blocks, const std::string& path, const auto& self) -> void {
        for (std::size_t i = 0; i < blocks.size(); ++i) {
          const auto& block = blocks[i];
          if (const auto* control = rt::getObject(block, "cache_control")) {
            markers.emplace_back(json::object{{"path", path + "[" + std::to_string(i) + "]"},
                                              {"ttl", rt::getString(*control, "ttl") == "1h" ? "1h" : "5m"}});
          }
          if (rt::getString(block, "type") == "tool_result") {
            if (const auto* content = rt::getArray(block, "content"))
              self(*content, path + "[" + std::to_string(i) + "].content", self);
          }
        }
      };
      if (const auto* tools = rt::getArray(body, "tools")) visit(*tools, "tools", visit);
      if (const auto* system = rt::getArray(body, "system")) visit(*system, "system", visit);
      const auto& messages = body.at("messages").as_array();
      for (std::size_t i = 0; i < messages.size(); ++i)
        visit(messages[i].at("content").as_array(), "messages[" + std::to_string(i) + "].content", visit);
      return markers;
    }

    std::optional<std::string> responseRequestId(const rt::Response& response) {
      std::optional<std::string> id = response.headers().get("request-id");
      if (!id) id = response.headers().get("x-request-id");
      return nonEmptyString(id);
    }

    std::optional<std::string> responseReasoningSummary(const json::object& body) {
      const json::value* reasoning = rt::get(body, "reasoning");
      if (!utils::isRecord(reasoning)) return std::nullopt;
      return nonEmptyString(rt::get(*reasoning, "summary"));
    }

    /** Bounded body read for error classification; never throws. */
    rt::Task<std::optional<std::string>> readErrorBodyText(rt::Response response) {
      std::optional<std::string> out;
      try {
        const rt::Response copy = response.clone();
        const std::string text = co_await copy.text();
        out = static_cast<double>(rt::length(text)) > CLAUDE_CODE_ERROR_BODY_MAX_BYTES ? rt::slice(text, 0, CLAUDE_CODE_ERROR_BODY_MAX_BYTES) : text;
      } catch (...) {
        out = std::nullopt;
      }
      co_return out;
    }

    // Capability evidence from Messages is local to this process. Bound the
    // cache because model IDs arrive in requests and can be unbounded.
    bool rejectsNativeSystemMessages(std::string_view model, bool remember = false) {
      static std::mutex mutex;
      static std::unordered_set<std::string> rejected;
      const std::lock_guard lock(mutex);
      const std::string id(model);
      if (rejected.contains(id)) return true;
      if (!remember || id.size() > 512) return false;
      if (rejected.size() >= 256) rejected.erase(rejected.begin());
      rejected.insert(id);
      return true;
    }

    bool isNativeSystemRoleRejection(const std::optional<std::string>& bodyText) {
      if (!bodyText) return false;
      try {
        const auto body = rt::jsonParse(*bodyText);
        const auto* error = rt::getObject(body, "error");
        if (!error || rt::getString(*error, "type") != "invalid_request_error") return false;
        auto message = rt::toLowerCase(rt::getString(*error, "message").value_or(""));
        static const rt::Regex FIELD(R"(^messages(?:(?:\.[0-9]+|\[[0-9]+\])(?:\.role)?)?:\s*)");
        if (const auto match = FIELD.exec(message)) message.erase(0, (*match)[0]->size());
        // Position, tool-order, TTL and other validation errors are not
        // evidence that the model rejects the role itself.
        return rt::startsWith(message, "mid-conversation system messages are not supported") ||
          rt::startsWith(message, "the \"system\" role is not supported for this model") ||
          rt::startsWith(message, "the 'system' role is not supported for this model") ||
          rt::startsWith(message, "unexpected role \"system\". the messages api accepts a top-level") ||
          rt::startsWith(message, "unexpected role 'system'. the messages api accepts a top-level");
      } catch (const rt::JsError&) {
        return false;
      }
    }

    rt::Task<ClaudeCodeResolvedCredential> requireClaudeCodeCredential(std::optional<ClaudeCodeResolvedCredential> supplied, std::shared_ptr<rt::Kv> kv,
                                                                       ClaudeCodeEnvLookup env) {
      if (supplied) co_return std::move(*supplied);
      rt::Promise<std::optional<ClaudeCodeResolvedCredential>> resolving(claude_code_credentials::resolveClaudeCodeCredential(kv, env));
      std::optional<ClaudeCodeResolvedCredential> resolved = co_await resolving.wait();
      if (resolved) co_return std::move(*resolved);
      throw ClaudeCodeError("Claude subscription inference is unavailable because neither CLAUDE_API_KEY, " + std::string(CLAUDE_CODE_OAUTH_TOKEN_ENV) +
                              ", nor a stored credential is configured.",
                            "claude_code_credential_missing", 503);
    }

    struct ClaudeCodeWorkspaceListEntry {
      std::string id;
      std::optional<std::string> name;  // string | null
    };

    std::vector<ClaudeCodeWorkspaceListEntry> parseWorkspaceList(const json::value& value) {
      std::vector<ClaudeCodeWorkspaceListEntry> entries;
      if (!utils::isRecord(value)) return entries;
      const json::value* data = rt::get(value, "data");
      if (data == nullptr || !data->is_array()) return entries;
      for (const json::value& item : data->get_array()) {
        if (!utils::isRecord(item)) continue;
        std::optional<std::string> id = nonEmptyString(rt::get(item, "id"));
        if (!id || !rt::startsWith(*id, "wrkspc_")) continue;
        const json::value* archivedAt = rt::get(item, "archived_at");
        if (archivedAt != nullptr && !archivedAt->is_null()) continue;
        entries.push_back({.id = std::move(*id), .name = nonEmptyString(rt::get(item, "name"))});
      }
      return entries;
    }

    /**
     * The Console default workspace is the inference target for an
     * organization-scoped key, so a workspace literally named `Default` wins over
     * the listing order; otherwise the first non-archived workspace is used.
     */
    std::optional<ClaudeCodeWorkspaceListEntry> pickWorkspace(const std::vector<ClaudeCodeWorkspaceListEntry>& entries) {
      for (const ClaudeCodeWorkspaceListEntry& entry : entries)
        if (rt::toLowerCase(rt::trim(entry.name.value_or(""))) == "default") return entry;
      if (entries.empty()) return std::nullopt;
      return entries.front();
    }

    struct PerformClaudeCodeMessagesAttemptOptions {
      ClaudeCodeResolvedCredential credential;
      std::optional<ClaudeCodeResolvedWorkspace> workspace;  // ... | null
      std::string encodedBody;
      bool stream;
      std::optional<rt::AbortSignal> signal{};
      ClaudeCodeFetch fetcher{};
      std::function<rt::Task<std::optional<api_key_policy::ApiKeyProviderDispatch>>()> beforeDispatch{};
      std::function<void()> onDispatch{};
      std::optional<sentinel::upstream_capture::SentinelUpstreamRecorder> sentinelUpstreamRecorder{};
    };

    struct ClaudeCodeMessagesAttempt {
      rt::Response response;
      ClaudeCodeResponseClassification classification;
      std::optional<ClaudeCodeQuotaObservation> quota;  // ... | null
      std::optional<std::string> requestId;             // string | null
      double observedAtMs;
      bool nativeSystemRoleRejected = false;
    };

    rt::Task<ClaudeCodeMessagesAttempt> performClaudeCodeMessagesAttempt(PerformClaudeCodeMessagesAttemptOptions options) {
      ClaudeCodeRequestHeadersOptions headerOptions{.stream = options.stream};
      if (options.workspace) headerOptions.workspaceId = options.workspace->id;
      const rt::Headers headers = claudeCodeRequestHeaders(ClaudeCodeAuthHeaders{.kind = options.credential.kind, .secret = options.credential.secret}, headerOptions);
      const rt::AbortController headersDeadline;
      const rt::Timeout headersTimer = rt::setTimeout(
        [headersDeadline] { headersDeadline.abort(rt::makeReason(rt::DOMException("Claude Code response headers timed out.", "TimeoutError"))); },
        inference_deadline::STREAM_FIRST_EVENT_DEADLINE_MS);
      std::vector<rt::AbortSignal> sources;
      if (options.signal) {
        sources.push_back(*options.signal);
        sources.push_back(headersDeadline.signal());
      }
      const rt::AbortSignal signal = options.signal ? rt::AbortSignal::any(sources) : headersDeadline.signal();
      std::optional<rt::Response> response;
      std::optional<sentinel::upstream_capture::SentinelUpstreamAttemptHandle> upstreamAttempt;
      rt::Reason failure;
      try {
        std::optional<api_key_policy::ApiKeyProviderDispatch> dispatch;
        if (options.beforeDispatch) {
          rt::Promise<std::optional<api_key_policy::ApiKeyProviderDispatch>> dispatching(options.beforeDispatch());
          dispatch = co_await dispatching.wait();
        }
        if (signal.aborted()) {
          if (dispatch) {
            rt::Promise<void> cancelling(dispatch->cancelBeforeTransport());
            co_await cancelling.wait();
          } else {
            co_await rt::microtask();
          }
          if (signal.reason()) std::rethrow_exception(signal.reason());
          throw rt::DOMException("The request was aborted.", "AbortError");
        }
        if (dispatch) dispatch->markTransportStarted();
        if (options.onDispatch) options.onDispatch();
        if (options.sentinelUpstreamRecorder && options.sentinelUpstreamRecorder->startAttempt)
          upstreamAttempt = options.sentinelUpstreamRecorder->startAttempt("claude_code");
        const ClaudeCodeFetch fetcher = options.fetcher ? options.fetcher : rt::globalFetch();
        rt::RequestInit init;
        init.method = "POST";
        init.headers = headers;
        init.body = rt::BodyInit(options.encodedBody);
        init.redirect = "manual";
        init.signal = signal;
        rt::RequestInfo input = std::string(CLAUDE_CODE_MESSAGES_URL);
        rt::Promise<rt::Response> fetching(fetcher(std::move(input), std::move(init)));
        rt::Promise<rt::Response> waiting(awaitWithAbort(fetching, signal));
        response = co_await waiting.wait();
      } catch (...) {
        failure = std::current_exception();
      }
      if (failure) {
        if (upstreamAttempt && upstreamAttempt->recordFetchError) upstreamAttempt->recordFetchError();
        if (!(options.signal && options.signal->aborted())) {
          provider::alerts::noteTransportFailure(failure);
          // The route's health record covers "unreachable"; a header timeout bypasses it.
          if (headersDeadline.signal().aborted()) (void)provider::alerts::record("claude_code", provider::alerts::Kind::transient);
        }
        const rt::Reason thrown = claudeCodeTransportFailure(failure, options.signal, headersDeadline);
        rt::clearTimeout(headersTimer);
        std::rethrow_exception(thrown);
      }
      rt::clearTimeout(headersTimer);

      const std::optional<std::string> requestId = responseRequestId(*response);
      const double observedAtMs = rt::dateNow();
      const ClaudeCodeResponseClassification base = classifyClaudeCodeResponse(response->status(), response->headers());
      // Capture the rejection body used for retry decisions, even when that
      // attempt is discarded and never reaches the downstream normalizer.
      const rt::Response recorded = upstreamAttempt && upstreamAttempt->wrap ? upstreamAttempt->wrap(*response) : *response;
      ClaudeCodeResponseClassification classification = base;
      bool nativeSystemRoleRejected = false;
      if (base.kind != "ok") {
        rt::Promise<std::optional<std::string>> reading(readErrorBodyText(recorded));
        const std::optional<std::string> bodyText = co_await reading.wait();
        classification = classifyClaudeCodeErrorBody(base, bodyText);
        nativeSystemRoleRejected = response->status() == 400 && classification.kind == "request_rejected" &&
          isNativeSystemRoleRejection(bodyText);
      }
      std::optional<ClaudeCodeQuotaObservation> quota = claude_code_quota::observeClaudeCodeQuota(response->headers(), observedAtMs);
      co_return ClaudeCodeMessagesAttempt{
        .response = recorded,
        .classification = std::move(classification),
        .quota = std::move(quota),
        .requestId = requestId,
        .observedAtMs = observedAtMs,
        .nativeSystemRoleRejected = nativeSystemRoleRejected,
      };
    }
  }

  rt::OrderedSet<std::string> parseClaudeCodeAllowedKeyIds(const std::optional<std::string>& raw) {
    static const rt::Regex SEPARATORS("[\\s,]+", "");
    rt::OrderedSet<std::string> ids;
    if (!raw) return ids;
    for (const std::string& candidate : rt::split(*raw, SEPARATORS)) {
      std::string id = rt::trim(candidate);
      if (!id.empty()) ids.add(id);
    }
    return ids;
  }

  rt::OrderedSet<std::string> readClaudeCodeAllowedKeyIds(const ClaudeCodeEnvLookup& env) {
    const ClaudeCodeEnvLookup lookup = env ? env : ClaudeCodeEnvLookup(defaultEnvLookup);
    return parseClaudeCodeAllowedKeyIds(lookup(std::string(CLAUDE_CODE_ALLOWED_KEY_IDS_ENV)));
  }
  rt::OrderedSet<std::string> readClaudeCodeAllowedKeyIds() { return readClaudeCodeAllowedKeyIds(ClaudeCodeEnvLookup()); }

  ClaudeCodeEligibility resolveClaudeCodeEligibility(const ClaudeCodeEligibilityInput& input) {
    const double nowMs = input.nowMs ? *input.nowMs : rt::dateNow();
    if (!surplus_claude_request::isSurplusClaudeModel(input.model ? &*input.model : nullptr)) return ClaudeCodeEligibilityNotEligible{.reason = "model_unsupported"};
    if (!input.providerEnabled) return ClaudeCodeEligibilityNotEligible{.reason = "provider_disabled"};
    if (!input.keyId || input.keyId->empty() || !input.allowedKeyIds.has(*input.keyId)) return ClaudeCodeEligibilityNotEligible{.reason = "principal_not_allowed"};
    if (!input.credential) return ClaudeCodeEligibilityNotEligible{.reason = "credential_missing"};
    if (claude_code_quota::claudeCodeQuotaBlocked(input.quota, nowMs)) return ClaudeCodeEligibilityNotEligible{.reason = "quota_blocked"};
    if (claude_code_quota::claudeCodeQuotaCoolingDown(input.quota, nowMs)) return ClaudeCodeEligibilityNotEligible{.reason = "cooling_down"};
    return ClaudeCodeEligibilityEligible{.credential = *input.credential, .workspace = input.workspace};
  }

  bool isClaudeCodeConfigurationKind(std::string_view kind) {
    return kind == "billing_blocked" || kind == "workspace_not_found" || kind == "workspace_required" || kind == "forbidden";
  }

  ClaudeCodeResponseClassification classifyClaudeCodeResponse(double status, const rt::Headers& headers, double nowMs) {
    if (status >= 200 && status < 300) return {.kind = "ok", .exhaustion = std::nullopt, .retry_after_ms = std::nullopt, .detail = std::nullopt};
    if (status == 429) {
      const std::optional<ClaudeCodeQuotaObservation> observation = claude_code_quota::observeClaudeCodeQuota(headers, nowMs);
      std::optional<claude_code_quota::ClaudeCodeQuotaExhaustion> exhaustion = claude_code_quota::claudeCodeExhaustionFromResponse(status, observation);
      if (exhaustion) return {.kind = "durable_exhaustion", .exhaustion = std::move(exhaustion), .retry_after_ms = std::nullopt, .detail = std::nullopt};
      return {.kind = "transient_rate_limited", .exhaustion = std::nullopt, .retry_after_ms = parseRetryAfterMs(headers.get("retry-after")), .detail = std::nullopt};
    }
    if (status == 401) return {.kind = "auth_invalid", .exhaustion = std::nullopt, .retry_after_ms = std::nullopt, .detail = std::nullopt};
    if (status == 403) return {.kind = "forbidden", .exhaustion = std::nullopt, .retry_after_ms = std::nullopt, .detail = std::nullopt};
    if (status >= 500) return {.kind = "upstream_error", .exhaustion = std::nullopt, .retry_after_ms = std::nullopt, .detail = std::nullopt};
    return {.kind = "request_rejected", .exhaustion = std::nullopt, .retry_after_ms = std::nullopt, .detail = std::nullopt};
  }
  ClaudeCodeResponseClassification classifyClaudeCodeResponse(double status, const rt::Headers& headers) {
    return classifyClaudeCodeResponse(status, headers, rt::dateNow());
  }

  ClaudeCodeResponseClassification classifyClaudeCodeErrorBody(const ClaudeCodeResponseClassification& classification, const std::optional<std::string>& bodyText) {
    if (classification.kind == "ok" || classification.kind == "durable_exhaustion" || classification.kind == "upstream_error") return classification;
    const std::optional<std::string> detail = extractClaudeCodeErrorMessage(bodyText);
    if (!detail || detail->empty()) return classification;
    const std::string lower = rt::toLowerCase(*detail);
    ClaudeCodeResponseClassification withDetail = classification;
    withDetail.detail = detail;
    if (classification.kind == "request_rejected" && contains(lower, "not scoped to a workspace")) {
      withDetail.kind = "workspace_required";
      return withDetail;
    }
    if (contains(lower, "not found") && contains(lower, "workspace")) {
      withDetail.kind = "workspace_not_found";
      return withDetail;
    }
    if (contains(lower, "workspace") && contains(lower, "valid workspace")) {
      withDetail.kind = "workspace_not_found";
      return withDetail;
    }
    if (contains(lower, "credit balance") || contains(lower, "purchase credits")) {
      withDetail.kind = "billing_blocked";
      return withDetail;
    }
    if (contains(lower, "workspace") && contains(lower, "organization")) {
      withDetail.kind = "workspace_not_found";
      return withDetail;
    }
    return withDetail;
  }

  rt::Headers claudeCodeRequestHeaders(const ClaudeCodeAuthHeaders& credential, const ClaudeCodeRequestHeadersOptions& options) {
    rt::Headers headers;
    if (credential.kind == "oauth") {
      headers.set("Authorization", "Bearer " + credential.secret);
      headers.set("anthropic-beta", CLAUDE_CODE_OAUTH_BETA);
    } else {
      headers.set("x-api-key", credential.secret);
    }
    headers.set("Content-Type", "application/json");
    headers.set("Accept", options.stream ? "text/event-stream" : "application/json");
    headers.set("anthropic-version", CLAUDE_CODE_ANTHROPIC_VERSION);
    const std::optional<std::string> workspaceId = nonEmptyString(options.workspaceId);
    if (workspaceId) headers.set("anthropic-workspace-id", *workspaceId);
    return headers;
  }

  std::optional<surplus_claude_request::SurplusClaudeRequest> buildClaudeCodeRequest(const json::object& body, const BuildClaudeCodeRequestOptions& options,
                                                                                      std::string* failureReason) {
    if (!surplus_claude_request::isSurplusClaudeModel(rt::get(body, "model"))) {
      if (failureReason && failureReason->empty()) *failureReason = "model:unsupported";
      return std::nullopt;
    }
    std::optional<double> maxOutputTokens;
    if (rt::get(body, "max_output_tokens") == nullptr) maxOutputTokens = options.maxOutputTokens.value_or(CLAUDE_CODE_DEFAULT_MAX_OUTPUT_TOKENS);
    surplus_claude_request::SurplusClaudeRequestOptions builderOptions;
    builderOptions.provider = "claude_code";
    builderOptions.implicitCacheTtl = "1h";
    builderOptions.reasoningReplayScope = options.reasoningReplayScope;
    // The direct Messages route carries the documented adaptive-thinking wire
    // the shared builder already emits.
    builderOptions.supportsNativeReasoningEffort = (options.nativeReasoningEfforts ? static_cast<double>(options.nativeReasoningEfforts->size()) : 0.0) > 0;
    builderOptions.nativeReasoningEfforts = options.nativeReasoningEfforts;
    builderOptions.supportsNativeDisabledThinking = options.supportsNativeDisabledThinking;
    builderOptions.useNativeSystemMessages = options.useNativeSystemMessages;
    // Codex advertises hosted web_search by default; the direct Messages lane
    // has no equivalent server tool and must not reject the whole turn.
    builderOptions.omitHostedWebSearch = true;
    std::string reason;
    std::optional<surplus_claude_request::SurplusClaudeRequest> built = surplus_claude_request::buildSurplusClaudeRequest(body, maxOutputTokens, builderOptions, &reason);
    if (!built && options.useNativeSystemMessages && reason == "prompt_cache:ttl_order") {
      builderOptions.useNativeSystemMessages = false;
      reason.clear();
      built = surplus_claude_request::buildSurplusClaudeRequest(body, maxOutputTokens, builderOptions, &reason);
    }
    if (!built) {
      if (failureReason && failureReason->empty()) *failureReason = reason.empty() ? "claude_code:not_representable" : reason;
      return std::nullopt;
    }
    // `prompt_cache_key` is a reseller-router affinity hint with no place in the
    // native Messages contract, so it never reaches the direct route.
    json::object nativeBody = built->body;
    rt::objectDelete(nativeBody, "prompt_cache_key");
    if (options.systemAttribution.value_or(false)) {
      json::array system;
      json::object attribution;
      attribution["type"] = "text";
      attribution["text"] = json::string(CLAUDE_CODE_SYSTEM_ATTRIBUTION);
      system.emplace_back(std::move(attribution));
      if (const json::value* existing = rt::get(nativeBody, "system"); existing != nullptr && existing->is_array())
        for (const json::value& block : existing->get_array()) system.push_back(block);
      rt::objectSet(nativeBody, "system", json::value(std::move(system)));
    }
    built->body = std::move(nativeBody);
    return built;
  }
  std::optional<surplus_claude_request::SurplusClaudeRequest> buildClaudeCodeRequest(const json::object& body) {
    return buildClaudeCodeRequest(body, BuildClaudeCodeRequestOptions());
  }

  rt::Task<ClaudeCodeWorkspaceDiscoveryResult> discoverClaudeCodeWorkspace(DiscoverClaudeCodeWorkspaceOptions options) {
    const std::shared_ptr<rt::Kv> kv = options.kv;
    const rt::Headers headers = claudeCodeRequestHeaders(options.credential, ClaudeCodeRequestHeadersOptions{.stream = false});
    std::optional<rt::Response> received;
    rt::Reason fetchError;
    try {
      const ClaudeCodeFetch fetcher = options.fetcher ? options.fetcher : rt::globalFetch();
      rt::RequestInit init;
      init.method = "GET";
      init.headers = headers;
      init.redirect = "manual";
      init.signal = options.signal;
      rt::RequestInfo input = std::string(CLAUDE_CODE_WORKSPACES_URL);
      rt::Promise<rt::Response> fetching(fetcher(std::move(input), std::move(init)));
      received = co_await fetching.wait();
    } catch (...) {
      fetchError = std::current_exception();
    }
    if (fetchError) {
      const std::string message = rt::isError(fetchError) ? rt::errorMessage(fetchError).value_or("") : rt::reasonToString(fetchError);
      co_return ClaudeCodeWorkspaceDiscoveryResultNotOk{.status = std::nullopt, .error = sanitizeClaudeCodeErrorMessage(message)};
    }
    const rt::Response response = *received;
    std::optional<std::string> bodyText;
    try {
      const std::string text = co_await response.text();
      bodyText = text;
    } catch (...) {
      bodyText = std::nullopt;
    }
    if (!response.ok()) co_return ClaudeCodeWorkspaceDiscoveryResultNotOk{.status = response.status(), .error = sanitizeClaudeCodeErrorMessage(bodyText)};
    json::value parsed;
    try {
      parsed = bodyText && !bodyText->empty() ? rt::jsonParse(*bodyText) : json::value(nullptr);
    } catch (const rt::JsError&) {
      parsed = nullptr;
    }
    const std::optional<ClaudeCodeWorkspaceListEntry> picked = pickWorkspace(parseWorkspaceList(parsed));
    if (!picked)
      co_return ClaudeCodeWorkspaceDiscoveryResultNotOk{.status = response.status(), .error = std::string("No usable workspace was listed for this credential.")};
    const ClaudeCodeResolvedWorkspace workspace{.id = picked->id, .name = picked->name, .source = "discovered"};
    std::optional<ClaudeCodeAccountBinding> accountBinding = options.accountBinding;
    if (kv) {
      if (options.accountBinding) {
        rt::Promise<bool> checking(claude_code_accounts::isClaudeCodeAccountCurrent(kv, *options.accountBinding));
        const bool current = co_await checking.wait();
        if (!current) co_return ClaudeCodeWorkspaceDiscoveryResultNotOk{.status = std::nullopt, .error = std::string("Claude account changed during workspace discovery.")};
      }
      std::optional<claude_code_credentials::ClaudeCodeWorkspaceState> previous;
      try {
        rt::Promise<std::optional<claude_code_credentials::ClaudeCodeWorkspaceState>> loading(claude_code_credentials::loadClaudeCodeWorkspaceState(kv));
        previous = co_await loading.wait();
      } catch (...) {
        previous = std::nullopt;
      }
      claude_code_credentials::MergeClaudeCodeWorkspaceStateInput merge{.id = workspace.id, .name = workspace.name, .source = "discovered"};
      const claude_code_credentials::ClaudeCodeWorkspaceState state = claude_code_credentials::mergeClaudeCodeWorkspaceState(previous, merge);
      if (options.accountBinding) {
        claude_code_accounts::AccountUpdate update;
        update.accountId = options.accountBinding->account_id;
        update.workspace = state;
        update.expected = options.accountBinding;
        rt::Promise<ClaudeCodeAccountBinding> updating(claude_code_accounts::updateClaudeCodeAccount(kv, std::move(update)));
        accountBinding = co_await updating.wait();
      } else {
        rt::Promise<bool> storing(claude_code_credentials::storeClaudeCodeWorkspaceState(kv, state));
        co_await storing.wait();
      }
    }
    co_return ClaudeCodeWorkspaceDiscoveryResultOk{.workspace = workspace, .account_binding = accountBinding};
  }

  rt::Task<ClaudeCodeResponsesResult> fetchClaudeCodeResponses(json::value body, ClaudeCodeAuthenticatedFetchOptions options) {
    if (!utils::isRecord(body)) {
      throw ClaudeCodeError("Claude Code Messages requests must use a canonical JSON object body.", "claude_code_request_invalid", 400);
    }
    const std::shared_ptr<rt::Kv> kv = options.kv;
    rt::Promise<ClaudeCodeResolvedCredential> requiring(requireClaudeCodeCredential(options.credential, kv, options.env));
    const ClaudeCodeResolvedCredential credential = co_await requiring.wait();
    if (!body.is_object()) {
      throw ClaudeCodeError("The request has no lossless native Anthropic Messages representation.", "claude_code_request_invalid", 400,
                            std::nullopt, "body:non_object");
    }
    auto& object = body.as_object();
    const std::string model = rt::toString(rt::get(object, "model"));
    const auto toolKey = compactionToolKey(options, options.accountBinding, object, model);
    const auto* inputTools = rt::get(object, "tools");
    const bool toolLess = !inputTools || (inputTools->is_array() && inputTools->get_array().empty());
    std::optional<json::object> original;
    const auto* toolChoice = rt::get(object, "tool_choice");
    if (toolKey && toolLess && (!toolChoice || rt::getString(object, "tool_choice") == "auto")) {
      if (const auto encoded = compactionTools.lookup(*toolKey)) {
        const auto fields = rt::jsonParse(*encoded);
        original = object;
        for (const auto field : COMPACTION_TOOL_FIELDS) {
          if (const auto* value = rt::get(fields, field)) rt::objectSet(object, field, *value);
          else rt::objectDelete(object, field);
        }
      }
    }
    auto historyBoundary = projectDirectClaudeForeignHistory(object);
    const auto restoreOriginal = [&] {
      object = std::move(*original);
      original.reset();
      historyBoundary = projectDirectClaudeForeignHistory(object);
    };
    BuildClaudeCodeRequestOptions buildOptions;
    buildOptions.reasoningReplayScope = options.reasoningReplayScope;
    buildOptions.supportsNativeDisabledThinking = options.supportsNativeDisabledThinking;
    buildOptions.nativeReasoningEfforts = options.nativeReasoningEfforts;
    buildOptions.systemAttribution = credential.kind == "oauth";
    buildOptions.useNativeSystemMessages = !rejectsNativeSystemMessages(model);
    const auto build = [&] {
      std::string translation_reason;
      auto native = buildClaudeCodeRequest(object, buildOptions, &translation_reason);
      if (!native) {
        throw ClaudeCodeError("The request has no lossless native Anthropic Messages representation.", "claude_code_request_invalid", 400,
                              std::nullopt, translation_reason.empty() ? "claude_code:not_representable" : translation_reason);
      }
      preserveHistoricalToolOrder(object, historyBoundary, native->body);
      return std::move(*native);
    };
    const auto encode = [](const json::object& native) {
      try {
        return rt::jsonStringify(json::value(native));
      } catch (const rt::JsError&) {
        throw ClaudeCodeError("Claude Code Messages requests must use a JSON-serializable body.", "claude_code_request_invalid", 400);
      }
    };
    std::optional<surplus_claude_request::SurplusClaudeRequest> built;
    try {
      built = build();
    } catch (const ClaudeCodeError&) {
      if (!original) throw;
      restoreOriginal();
      built = build();
    }
    auto native = std::move(*built);
    const bool verifyToolFree = original.has_value();

    std::optional<ClaudeCodeResolvedWorkspace> initialWorkspace;
    if (options.workspace == rt::undefined) {
      rt::Promise<std::optional<ClaudeCodeResolvedWorkspace>> resolving(claude_code_credentials::resolveClaudeCodeWorkspace(kv, options.env));
      initialWorkspace = co_await resolving.wait();
    } else if (options.workspace.hasValue()) {
      initialWorkspace = *options.workspace;
    }

    PerformClaudeCodeMessagesAttemptOptions attemptOptions{
      .credential = credential,
      .workspace = std::nullopt,
      .encodedBody = encode(native.body),
      .stream = native.body.at("stream").get_bool(),
      .signal = options.signal,
      .fetcher = options.fetcher,
      .beforeDispatch = options.beforeDispatch,
      .onDispatch = options.onDispatch,
      .sentinelUpstreamRecorder = options.sentinelUpstreamRecorder,
    };

    std::optional<ClaudeCodeResolvedWorkspace> workspace = initialWorkspace;
    std::optional<ClaudeCodeAccountBinding> accountBinding = options.accountBinding;
    PerformClaudeCodeMessagesAttemptOptions firstAttempt = attemptOptions;
    firstAttempt.workspace = workspace;
    rt::Promise<ClaudeCodeMessagesAttempt> attempting(performClaudeCodeMessagesAttempt(std::move(firstAttempt)));
    ClaudeCodeMessagesAttempt attempt = co_await attempting.wait();
    // An organization-scoped key rejects the first request with a workspace
    // requirement; one discovery call (cached in KV) resolves it for the whole
    // deployment without a per-request lookup afterwards.
    // Disabled thinking was proven for the original binding, not a newly found
    // workspace. Preserve its first failure rather than transfer that permission.
    const json::value* thinking = rt::get(native.body, "thinking");
    const json::value* thinkingType = utils::isRecord(thinking) ? rt::get(*thinking, "type") : nullptr;
    const bool thinkingDisabled = thinkingType != nullptr && thinkingType->is_string() && thinkingType->get_string() == "disabled";
    if (attempt.classification.kind == "workspace_required" && !workspace && !thinkingDisabled) {
      DiscoverClaudeCodeWorkspaceOptions discoverOptions{
        .credential = ClaudeCodeAuthHeaders{.kind = credential.kind, .secret = credential.secret},
        .kv = kv,
        .fetcher = options.fetcher,
        .signal = options.signal,
        .accountBinding = options.accountBinding,
      };
      std::optional<ClaudeCodeWorkspaceDiscoveryResult> discovered;
      try {
        rt::Promise<ClaudeCodeWorkspaceDiscoveryResult> discovering(discoverClaudeCodeWorkspace(std::move(discoverOptions)));
        discovered = co_await discovering.wait();
      } catch (...) {
        discovered = std::nullopt;
      }
      if (discovered && std::holds_alternative<ClaudeCodeWorkspaceDiscoveryResultOk>(*discovered)) {
        const ClaudeCodeWorkspaceDiscoveryResultOk& found = std::get<ClaudeCodeWorkspaceDiscoveryResultOk>(*discovered);
        workspace = found.workspace;
        if (found.account_binding) accountBinding = found.account_binding;
        if (accountBinding) {
          rt::Promise<bool> checking(claude_code_accounts::isClaudeCodeAccountCurrent(kv, *accountBinding));
          const bool current = co_await checking.wait();
          if (!current) throw ClaudeCodeError("Claude account changed during workspace discovery.", "claude_code_request_invalid", 400);
        }
        // The retry is the same client dispatch: the single-use pre-transport
        // reservation and the first-provider attribution already happened for
        // this request and must not be claimed twice.
        PerformClaudeCodeMessagesAttemptOptions retryAttempt = attemptOptions;
        retryAttempt.workspace = workspace;
        if (original) {
          // The remembered prefix belongs to the original account cohort and workspace.
          restoreOriginal();
          native = build();
          retryAttempt.encodedBody = encode(native.body);
        }
        retryAttempt.beforeDispatch = nullptr;
        retryAttempt.onDispatch = nullptr;
        rt::Promise<ClaudeCodeMessagesAttempt> retrying(performClaudeCodeMessagesAttempt(std::move(retryAttempt)));
        attempt = co_await retrying.wait();
      }
    }

    const auto& messages = native.body.at("messages").as_array();
    if (attempt.nativeSystemRoleRejected && std::any_of(messages.begin(), messages.end(), [](const json::value& message) {
          return rt::getString(message, "role") == "system";
        })) {
      if (accountBinding) {
        rt::Promise<bool> checking(claude_code_accounts::isClaudeCodeAccountCurrent(kv, *accountBinding));
        if (!(co_await checking.wait()))
          throw ClaudeCodeError("Claude account changed before the system-role retry.", "claude_code_request_invalid", 400);
      }
      rejectsNativeSystemMessages(model, true);
      buildOptions.useNativeSystemMessages = false;
      native = build();
      PerformClaudeCodeMessagesAttemptOptions retryAttempt = attemptOptions;
      retryAttempt.encodedBody = encode(native.body);
      retryAttempt.workspace = workspace;
      retryAttempt.beforeDispatch = nullptr;
      retryAttempt.onDispatch = nullptr;
      rt::Promise<ClaudeCodeMessagesAttempt> retrying(performClaudeCodeMessagesAttempt(std::move(retryAttempt)));
      attempt = co_await retrying.wait();
    }

    if (verifyToolFree && attempt.classification.kind == "ok") {
      if (options.onCompactionBuffering) options.onCompactionBuffering();
      for (;;) {
        std::optional<rt::Response> buffered;
        try {
          auto buffer = anthropic_responses::bufferToolFreeMessages(attempt.response, options.signal);
          buffered = co_await std::move(buffer);
        } catch (...) {
          if (options.signal && options.signal->aborted()) throw;
          throw ClaudeCodeError("Claude compaction returned an invalid or incomplete response.", "claude_code_compaction_invalid_response", 502);
        }
        if (buffered) {
          attempt.response = std::move(*buffered);
          break;
        }
        if (!original)
          throw ClaudeCodeError("Claude compaction returned a tool call without tool declarations.", "claude_code_compaction_invalid_response", 502);
        if (accountBinding) {
          rt::Promise<bool> checking(claude_code_accounts::isClaudeCodeAccountCurrent(kv, *accountBinding));
          if (!(co_await checking.wait()))
            throw ClaudeCodeError("Claude account changed before the compaction retry.", "claude_code_request_invalid", 400);
        }
        restoreOriginal();
        native = build();
        auto retryAttempt = attemptOptions;
        retryAttempt.encodedBody = encode(native.body);
        retryAttempt.workspace = workspace;
        // The discarded attempt was consumed by the upstream recorder. Reuse
        // the transport reservation and settle only the selected response.
        retryAttempt.beforeDispatch = nullptr;
        retryAttempt.onDispatch = nullptr;
        rt::Promise<ClaudeCodeMessagesAttempt> retrying(performClaudeCodeMessagesAttempt(std::move(retryAttempt)));
        attempt = co_await retrying.wait();
        if (attempt.classification.kind != "ok") break;
      }
    }

    anthropic_responses::AnthropicResponsesOptions normalizeOptions;
    normalizeOptions.model = model;
    normalizeOptions.requestId = attempt.requestId;
    normalizeOptions.signal = options.signal;
    normalizeOptions.reasoningSummary = responseReasoningSummary(object);
    normalizeOptions.reasoningReplayScope = options.reasoningReplayScope;
    normalizeOptions.provider = "claude_code";
    normalizeOptions.toolNames = native.toolNames;
    if (!toolLess && attempt.classification.kind == "ok" && rt::hasOwn(native.body, "tools")) {
      if (auto key = compactionToolKey(options, accountBinding, object, model)) {
        json::object fields;
        for (const auto field : COMPACTION_TOOL_FIELDS)
          if (const auto* value = rt::get(object, field)) rt::objectSet(fields, field, *value);
        normalizeOptions.onCompleted = [key = std::move(*key), fields = rt::jsonStringify(fields)] { compactionTools.remember(key, fields); };
      }
    }
    rt::Promise<rt::Response> normalizing(anthropic_responses::normalizeAnthropicResponsesResponse(attempt.response, std::move(normalizeOptions)));
    const rt::Response delivered = co_await normalizing.wait();
    co_return ClaudeCodeResponsesResult{
      .account_binding = accountBinding,
      .observed_at_ms = attempt.observedAtMs,
      .response = delivered,
      .request_id = attempt.requestId,
      .credential = credential,
      .workspace = workspace,
      .prompt_cache_mode = native.promptCacheMode,
      .explicit_breakpoint_count = native.explicitBreakpointCount,
      .cache_breakpoints = cacheBreakpoints(native.body),
      .quota = attempt.quota,
      .classification = attempt.classification,
    };
  }
  rt::Task<ClaudeCodeResponsesResult> fetchClaudeCodeResponses(json::value body) {
    return fetchClaudeCodeResponses(std::move(body), ClaudeCodeAuthenticatedFetchOptions());
  }

  claude_code_credentials::ClaudeCodeCredentialKind claudeCodeCredentialKind(const std::string& secret) {
    return claude_code_credentials::classifyClaudeCodeCredentialKind(secret);
  }
}

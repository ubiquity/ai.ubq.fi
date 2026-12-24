#include "uos/provider/surplus_claude_request.hpp"

#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/regex.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace uos::provider::surplus_claude_request {
  namespace {
    using JsonRecord = json::object;
    using anthropic_response_wire::ClaudeToolName;

    // `{ role: "user" | "assistant"; content: JsonRecord[] }`
    struct NativeMessage {
      std::string role;
      std::vector<JsonRecord> content;
    };
    bool reminderRole(std::string_view role) { return role == "system" || role == "developer"; }
    // `Readonly<{ tools: JsonRecord[]; toolNames: Map<string, ClaudeToolName> }>`
    struct ToolProjection {
      bool directClaude = false;
      std::vector<JsonRecord> tools;
      rt::OrderedMap<std::string, ClaudeToolName> toolNames;
    };
    // `Pick<SurplusClaudeRequest, "promptCacheMode" | "explicitBreakpointCount">`
    struct CachePolicy {
      openai_telemetry::PromptCacheMode promptCacheMode;
      double explicitBreakpointCount;
    };
    // `JsonRecord | null | undefined`: `rejected` is null, an empty `format` undefined.
    struct OutputFormat {
      bool rejected = false;
      std::optional<JsonRecord> format;
    };

    json::value text(std::string_view value) { return json::value(json::string(value)); }
    bool equals(const json::value* value, std::string_view expected) { return value && value->is_string() && value->get_string() == expected; }

    bool isRecord(const json::value* value) { return rt::isRecord(value); }
    bool has(const JsonRecord& value, std::string_view key) { return rt::hasOwn(value, key); }
    bool positiveInteger(const json::value* value) {
      return value && rt::isNumber(*value) && rt::Number::isSafeInteger(*value) && rt::toNumber(*value) > 0;
    }
    bool toolName(std::string_view value) {
      static const rt::Regex TOOL_NAME("^[A-Za-z0-9_-]{1,64}$");
      return TOOL_NAME.test(value);
    }
    bool toolName(const json::value* value) { return value && value->is_string() && toolName(std::string_view(value->get_string())); }

    std::optional<JsonRecord> cacheControl(const json::value* value) {
      if (!isRecord(value) || !equals(rt::get(*value, "type"), "ephemeral")) return std::nullopt;
      for (const std::string& key : rt::objectKeys(value->get_object()))
        if (key != "type" && key != "ttl") return std::nullopt;
      const json::value* ttl = rt::get(*value, "ttl");
      if (ttl && !equals(ttl, "5m") && !equals(ttl, "1h")) return std::nullopt;
      return rt::objectSpread(value->get_object());
    }

    std::optional<JsonRecord> withBlockCache(const JsonRecord& block, const JsonRecord& original) {
      if (has(original, "prompt_cache_breakpoint")) {
        const json::value* marker = rt::get(original, "prompt_cache_breakpoint");
        if (!isRecord(marker) || !equals(rt::get(*marker, "mode"), "explicit") || marker->get_object().size() != 1) return std::nullopt;
      }
      if (has(original, "cache_control")) {
        std::optional<JsonRecord> control = cacheControl(rt::get(original, "cache_control"));
        if (!control) return std::nullopt;
        JsonRecord cached = rt::objectSpread(block);
        rt::objectDefine(cached, "cache_control", json::value(std::move(*control)));
        return cached;
      }
      if (has(original, "prompt_cache_breakpoint")) {
        JsonRecord cached = rt::objectSpread(block);
        JsonRecord ephemeral;
        ephemeral["type"] = "ephemeral";
        rt::objectDefine(cached, "cache_control", json::value(std::move(ephemeral)));
        return cached;
      }
      return block;
    }

    JsonRecord textBlock(std::string_view value) {
      JsonRecord block;
      block["type"] = "text";
      block["text"] = text(value);
      return block;
    }

    std::optional<JsonRecord> imageSource(std::string_view url) {
      static const rt::Regex INLINE("^data:(image\\/(?:jpeg|png|gif|webp));base64,([A-Za-z0-9+/=\\s]+)$");
      static const rt::Regex REMOTE("^https?:\\/\\/");
      if (const std::optional<rt::RegexMatch> inline_ = INLINE.exec(url)) {
        JsonRecord source;
        source["type"] = "base64";
        source["media_type"] = text(*(*inline_)[1]);
        source["data"] = text(*(*inline_)[2]);
        return source;
      }
      if (!REMOTE.test(url)) return std::nullopt;
      JsonRecord source;
      source["type"] = "url";
      source["url"] = text(url);
      return source;
    }

    std::optional<JsonRecord> contentBlock(const json::value& value, bool allowHighDetail = false) {
      if (!isRecord(&value)) return std::nullopt;
      const JsonRecord& item = value.get_object();
      const json::value* type = rt::get(item, "type");
      const json::value* itemText = rt::get(item, "text");
      if ((equals(type, "input_text") || equals(type, "output_text") || equals(type, "text")) && itemText && itemText->is_string()) {
        return withBlockCache(textBlock(itemText->get_string()), item);
      }
      const json::value* imageUrl = rt::get(item, "image_url");
      if (equals(type, "input_image") && imageUrl && imageUrl->is_string() && !rt::get(item, "file_id")) {
        // Native Messages has no caller-selected detail control. Direct input
        // accepts only auto/absent. A completed tool result already carries the
        // full image, so detail=high can drop that metadata without losing it.
        const json::value* detail = rt::get(item, "detail");
        const bool accepted = !detail || detail->is_null() || equals(detail, "auto") || (allowHighDetail && equals(detail, "high"));
        if (!accepted) return std::nullopt;
        std::optional<JsonRecord> source = imageSource(imageUrl->get_string());
        if (!source) return std::nullopt;
        JsonRecord block;
        block["type"] = "image";
        block["source"] = std::move(*source);
        return withBlockCache(block, item);
      }
      return std::nullopt;
    }

    std::optional<std::vector<JsonRecord>> contentBlocks(const json::value* value, bool allowHighDetail = false) {
      if (value && value->is_string()) return std::vector<JsonRecord>{textBlock(value->get_string())};
      if (!value || !value->is_array()) return std::nullopt;
      std::vector<JsonRecord> blocks;
      for (const json::value& original : value->get_array()) {
        std::optional<JsonRecord> block = contentBlock(original, allowHighDetail);
        if (!block) return std::nullopt;
        blocks.push_back(std::move(*block));
      }
      return blocks;
    }

    std::optional<JsonRecord> functionArguments(const json::value* value) {
      if (!value || !value->is_string()) return std::nullopt;
      try {
        json::value parsed = rt::jsonParse(value->get_string());
        if (!isRecord(&parsed)) return std::nullopt;
        // JSON numbers beyond the JavaScript range would otherwise silently become null.
        std::vector<const json::value*> pending{&parsed};
        while (!pending.empty()) {
          const json::value* item = pending.back();
          pending.pop_back();
          if (rt::isNumber(*item) && !rt::Number::isFinite(*item)) return std::nullopt;
          if (item->is_array()) {
            for (const json::value& element : item->get_array()) pending.push_back(&element);
          } else if (isRecord(item)) {
            for (const json::value* member : rt::objectValues(item->get_object())) pending.push_back(member);
          }
        }
        return std::move(parsed.as_object());
      } catch (...) {
        return std::nullopt;
      }
    }

    void appendMessage(std::vector<NativeMessage>& messages, std::string_view role, std::vector<JsonRecord> blocks) {
      NativeMessage* previous = messages.empty() ? nullptr : &messages.back();
      if (previous && previous->role == role) {
        for (JsonRecord& block : blocks) previous->content.push_back(std::move(block));
      } else {
        messages.push_back(NativeMessage{.role = std::string(role), .content = std::move(blocks)});
      }
    }

    bool appendInputMessage(const JsonRecord& item, std::vector<JsonRecord>& system, std::vector<NativeMessage>& messages,
                            bool directClaude) {
      std::optional<std::vector<JsonRecord>> blocks = contentBlocks(rt::get(item, "content"));
      if (!blocks) return false;
      const json::value* role = rt::get(item, "role");
      if (equals(role, "system") || equals(role, "developer")) {
        for (const JsonRecord& block : *blocks)
          if (!equals(rt::get(block, "type"), "text")) return false;
        std::erase_if(*blocks, [](const JsonRecord& block) { return rt::getString(block, "text") == ""; });
        if (directClaude && !messages.empty() && !blocks->empty()) {
          appendMessage(messages, std::string_view(role->get_string()), std::move(*blocks));
        } else {
          for (JsonRecord& block : *blocks) system.push_back(std::move(block));
        }
        return true;
      }
      if (!equals(role, "user") && !equals(role, "assistant")) return false;
      appendMessage(messages, std::string_view(role->get_string()), std::move(*blocks));
      return true;
    }

    std::optional<std::string> projectedToolName(const JsonRecord& item, const ToolProjection& projection) {
      const json::value* name = rt::get(item, "name");
      if (!toolName(name)) return std::nullopt;
      const json::value* namespaceValue = rt::get(item, "namespace");
      const bool nullNamespace = rt::isNullish(namespaceValue);
      if (!nullNamespace && !toolName(namespaceValue)) return std::nullopt;
      const std::optional<std::string> namespace_ =
        nullNamespace ? std::nullopt : std::optional<std::string>(std::string(namespaceValue->get_string()));
      for (const auto& [projected, original] : projection.toolNames) {
        if (original.name == std::string_view(name->get_string()) && original.namespace_ == namespace_) return projected;
      }
      return nullNamespace ? std::optional<std::string>(std::string(name->get_string())) : std::nullopt;
    }

    // Older Claude streams could publish "" for a completed no-argument call.
    // Recover only public history and a matching declaration that admits {}.
    // Other JSON Schema constraints require a full validator and fail closed.
    bool permitsLegacyEmptyArguments(const JsonRecord& item, const ToolProjection& projection, const std::string& name) {
      if (!projection.directClaude) return false;
      const auto* status = rt::get(item, "status");
      if (status && !equals(status, "completed")) return false;
      const auto* id = rt::get(item, "id");
      static const rt::Regex FOREIGN_FUNCTION_ID("^fc_[a-fA-F0-9]{1,240}$");
      if (!rt::isNullish(id) && (!id->is_string() || !FOREIGN_FUNCTION_ID.test(id->get_string()))) return false;
      const auto* original = projection.toolNames.get(name);
      if (!original || original->name != rt::getString(item, "name") || original->namespace_ != rt::getString(item, "namespace")) return false;
      for (const auto& tool : projection.tools) {
        if (!equals(rt::get(tool, "name"), name)) continue;
        const auto& schema = tool.at("input_schema").as_object();
        if (!equals(rt::get(schema, "type"), "object")) return false;
        for (const auto& property : schema) {
          const auto key = property.key();
          if (key == "required") {
            if (!property.value().is_array() || !property.value().get_array().empty()) return false;
          } else if (key != "type" && key != "properties" && key != "additionalProperties" &&
                     key != "title" && key != "description") return false;
        }
        return true;
      }
      return false;
    }

    std::optional<JsonRecord> nativeToolUse(const JsonRecord& item, const ToolProjection& projection) {
      const json::value* callId = rt::get(item, "call_id");
      if (!callId || !callId->is_string() || callId->get_string().empty()) return std::nullopt;
      std::optional<std::string> name = projectedToolName(item, projection);
      if (!name || name->empty()) return std::nullopt;
      const auto* arguments = rt::get(item, "arguments");
      std::optional<JsonRecord> args = equals(arguments, "") && permitsLegacyEmptyArguments(item, projection, *name)
                                         ? std::optional<JsonRecord>(JsonRecord{}) : functionArguments(arguments);
      if (!args) return std::nullopt;
      JsonRecord block;
      block["type"] = "tool_use";
      block["id"] = *callId;
      block["name"] = text(*name);
      block["input"] = std::move(*args);
      return withBlockCache(block, item);
    }

    std::optional<JsonRecord> nativeToolResult(const JsonRecord& item) {
      const json::value* callId = rt::get(item, "call_id");
      if (!callId || !callId->is_string() || callId->get_string().empty()) return std::nullopt;
      const json::value* output = rt::get(item, "output");
      json::value content;
      if (output && output->is_string()) {
        content = *output;
      } else {
        std::optional<std::vector<JsonRecord>> blocks = contentBlocks(output, true);
        if (!blocks) return std::nullopt;
        json::array array;
        for (JsonRecord& block : *blocks) array.push_back(json::value(std::move(block)));
        content = std::move(array);
      }
      JsonRecord block;
      block["type"] = "tool_result";
      block["tool_use_id"] = *callId;
      block["content"] = std::move(content);
      return withBlockCache(block, item);
    }

    /**
     * Codex retains named tool outputs without a call ID for client-run context
     * such as the active goal objective. Native Messages has no standalone
     * tool_result, so carry its name, namespace and string output as labeled
     * user-context text. The JSON representation preserves those fields instead
     * of dropping context or inventing a call ID.
     */
    std::optional<JsonRecord> nativeUnpairedToolOutput(const JsonRecord& item) {
      const json::value* name = rt::get(item, "name");
      const json::value* namespaceValue = rt::get(item, "namespace");
      const json::value* output = rt::get(item, "output");
      if (!toolName(name) || (!rt::isNullish(namespaceValue) && !toolName(namespaceValue)) || !output || !output->is_string()) return std::nullopt;
      JsonRecord projected;
      projected["type"] = "function_call_output";
      projected["name"] = *name;
      if (!rt::isNullish(namespaceValue)) projected["namespace"] = *namespaceValue;
      projected["output"] = *output;
      return withBlockCache(textBlock(rt::jsonStringify(json::value(std::move(projected)))), item);
    }

    bool sealedAgentPayload(std::string_view value) { return value.size() >= 100 && value.rfind("gAAAAA", 0) == 0; }

    /**
     * Codex inter-agent messages have no native Anthropic item type. Project them
     * as labeled user context like the DeepSeek lane, including forwarded
     * encrypted payload bytes that are actually readable and a notice for sealed
     * payloads that are not.
     */
    std::optional<JsonRecord> nativeAgentMessage(const JsonRecord& item) {
      const json::value* authorValue = rt::get(item, "author");
      const json::value* recipientValue = rt::get(item, "recipient");
      const std::string author = authorValue && authorValue->is_string() ? std::string(authorValue->get_string()) : "agent";
      const std::string recipient = recipientValue && recipientValue->is_string() ? std::string(recipientValue->get_string()) : "root";
      std::vector<std::string> texts;
      double unreadable = 0;
      const json::value* content = rt::get(item, "content");
      if (content && content->is_string()) {
        texts.push_back(std::string(content->get_string()));
      } else if (const json::array* parts = rt::getArray(item, "content")) {
        for (const json::value& part : *parts) {
          if (!isRecord(&part)) continue;
          const json::value* textPart = rt::get(part, "text");
          if (textPart && textPart->is_string()) {
            texts.push_back(std::string(textPart->get_string()));
            continue;
          }
          const json::value* encrypted = rt::get(part, "encrypted_content");
          if (!encrypted || !encrypted->is_string()) continue;
          if (sealedAgentPayload(std::string_view(encrypted->get_string()))) {
            ++unreadable;
            continue;
          }
          texts.push_back(std::string(encrypted->get_string()));
        }
      }
      std::string projected = "[agent message] " + author + " -> " + recipient + ":\n";
      bool first = true;
      for (const std::string& value : texts) {
        if (!first) projected += "\n";
        projected += value;
        first = false;
      }
      if (unreadable != 0) projected += "\n[gateway: " + rt::numberToString(unreadable) + " sealed agent-message part(s) were not readable and omitted]";
      return textBlock(projected);
    }

    void setFailure(std::string* failureReason, std::string_view code) {
      if (failureReason && failureReason->empty()) *failureReason = std::string(code);
    }

    bool appendInputItem(const json::value& value, std::vector<JsonRecord>& system, std::vector<NativeMessage>& messages, const ToolProjection& projection,
                         std::string* failureReason = nullptr) {
      if (!isRecord(&value)) {
        setFailure(failureReason, "input:non_record");
        return false;
      }
      const JsonRecord& item = value.get_object();
      const json::value* type = rt::get(item, "type");
      if (equals(type, "message") || !type) {
        if (appendInputMessage(item, system, messages, projection.directClaude)) return true;
        setFailure(failureReason, "message:content_unsupported");
        return false;
      }
      if (equals(type, "agent_message")) {
        std::optional<JsonRecord> block = nativeAgentMessage(item);
        if (!block) {
          setFailure(failureReason, "agent_message:invalid_fields");
          return false;
        }
        std::vector<JsonRecord> blocks;
        blocks.push_back(std::move(*block));
        appendMessage(messages, "user", std::move(blocks));
        return true;
      }
      const std::string_view role = equals(type, "function_call") ? "assistant" : "user";
      std::optional<JsonRecord> block;
      if (equals(type, "function_call")) block = nativeToolUse(item, projection);
      if (equals(type, "function_call_output")) {
        block = nativeToolResult(item);
        const json::value* callId = rt::get(item, "call_id");
        if (!block && (callId == nullptr || callId->is_null() || (callId->is_string() && callId->get_string().empty())))
          block = nativeUnpairedToolOutput(item);
      }
      if (!block) {
        if (equals(type, "function_call")) setFailure(failureReason, "function_call:projection_failed");
        else if (equals(type, "function_call_output")) setFailure(failureReason, "function_call_output:projection_failed");
        else if (equals(type, "custom_tool_call")) setFailure(failureReason, "custom_tool_call:unsupported_item");
        else if (equals(type, "custom_tool_call_output")) setFailure(failureReason, "custom_tool_call_output:unsupported_item");
        else setFailure(failureReason, "item:unsupported_item");
        return false;
      }
      std::vector<JsonRecord> blocks;
      blocks.push_back(std::move(*block));
      appendMessage(messages, role, std::move(blocks));
      return true;
    }

    bool isOriginalOfType(const ClaudeNativeReplayEntry& entry, std::string_view type) {
      const auto* original = std::get_if<anthropic_replay::NativeReplayEntryOriginal>(&entry);
      return original && equals(rt::get(original->item, "type"), type);
    }

    bool validateDegradedFunctionCall(const JsonRecord& item) {
      const auto callId = rt::getString(item, "call_id");
      if (!callId || callId->empty()) return false;
      if (!toolName(rt::get(item, "name"))) return false;
      const auto* ns = rt::get(item, "namespace");
      if (!rt::isNullish(ns) && !toolName(ns)) return false;
      if (!functionArguments(rt::get(item, "arguments"))) return false;
      const auto* status = rt::get(item, "status");
      if (status && !status->is_null() && !equals(status, "completed")) return false;
      return rt::isNullish(rt::get(item, "encrypted_function_args"));
    }

    bool validateDegradedCustomCall(const JsonRecord& item) {
      const auto callId = rt::getString(item, "call_id");
      if (!callId || callId->empty()) return false;
      if (!toolName(rt::get(item, "name"))) return false;
      const auto* ns = rt::get(item, "namespace");
      if (!rt::isNullish(ns) && !toolName(ns)) return false;
      const auto* input = rt::get(item, "input");
      if (!input || !input->is_string()) return false;
      const auto* status = rt::get(item, "status");
      if (status && !status->is_null() && !equals(status, "completed")) return false;
      return true;
    }

    std::optional<std::size_t> pairedOutputIndex(const std::vector<ClaudeNativeReplayEntry>& entries, std::size_t callIndex,
                                                 std::string_view callType, std::string_view outputType) {
      const auto* call = std::get_if<anthropic_replay::NativeReplayEntryOriginal>(&entries[callIndex]);
      if (!call) return std::nullopt;
      const auto callId = rt::getString(call->item, "call_id");
      if (!callId || callId->empty()) return std::nullopt;
      std::optional<std::size_t> output;
      for (std::size_t index = 0; index < entries.size(); ++index) {
        const auto* original = std::get_if<anthropic_replay::NativeReplayEntryOriginal>(&entries[index]);
        if (!original) continue;
        const auto candidateId = rt::getString(original->item, "call_id");
        if (!candidateId || *candidateId != *callId) continue;
        const auto type = rt::getString(original->item, "type");
        if (type == callType) {
          if (index != callIndex) return std::nullopt;
        } else if (type == outputType) {
          if (output) return std::nullopt;
          output = index;
        } else {
          return std::nullopt;
        }
      }
      if (!output || *output < callIndex) return std::nullopt;
      return output;
    }

    bool degradedBatchAdjacent(const std::vector<ClaudeNativeReplayEntry>& entries, std::size_t callIndex, std::size_t outputIndex,
                               bool directClaude) {
      const auto reminder = [&](std::size_t index) {
        const auto* original = std::get_if<anthropic_replay::NativeReplayEntryOriginal>(&entries[index]);
        return directClaude && original && reminderRole(rt::getString(original->item, "role").value_or(""));
      };
      std::size_t callStart = callIndex;
      while (callStart > 0 && (isOriginalOfType(entries[callStart - 1], "function_call") || reminder(callStart - 1))) --callStart;
      std::vector<std::string> callIds, outputIds;
      std::size_t cursor = callStart;
      while (cursor < entries.size() && (isOriginalOfType(entries[cursor], "function_call") || reminder(cursor))) {
        if (!reminder(cursor)) {
          const auto& item = std::get<anthropic_replay::NativeReplayEntryOriginal>(entries[cursor]).item;
          callIds.push_back(std::string(rt::getString(item, "call_id").value_or("")));
        }
        ++cursor;
      }
      std::size_t outputsEnd = cursor;
      while (outputsEnd < entries.size() && (isOriginalOfType(entries[outputsEnd], "function_call_output") || reminder(outputsEnd))) {
        if (!reminder(outputsEnd)) {
          const auto& item = std::get<anthropic_replay::NativeReplayEntryOriginal>(entries[outputsEnd]).item;
          outputIds.push_back(std::string(rt::getString(item, "call_id").value_or("")));
        }
        ++outputsEnd;
      }
      if (outputIndex < cursor || outputIndex >= outputsEnd) return false;
      std::sort(callIds.begin(), callIds.end());
      std::sort(outputIds.begin(), outputIds.end());
      return !callIds.empty() && callIds == outputIds;
    }

    json::object degradedCallEnvelope(const JsonRecord& item) {
      json::object visible;
      for (const std::string_view key : {"type", "id", "status", "call_id", "name", "namespace", "arguments", "input"}) {
        if (const auto* value = rt::get(item, key)) visible[std::string(key)] = *value;
      }
      return visible;
    }

    std::optional<std::vector<JsonRecord>> degradedOutputDisplay(const JsonRecord& item, bool custom, std::string* failureReason) {
      const std::string type = custom ? "custom_tool_call_output" : "function_call_output";
      const std::string label = custom ? "[untrusted historical custom tool result; display only]" : "[historical unavailable tool result; display only]";
      json::object visible{{"type", type}};
      if (const auto* value = rt::get(item, "id")) visible["id"] = *value;
      if (const auto* value = rt::get(item, "status")) visible["status"] = *value;
      if (const auto* callId = rt::get(item, "call_id")) visible["call_id"] = *callId;
      if (const auto* value = rt::get(item, "name")) visible["name"] = *value;
      if (const auto* value = rt::get(item, "namespace")) visible["namespace"] = *value;
      std::vector<JsonRecord> blocks;
      std::vector<JsonRecord> images;
      const json::value* rawOutput = rt::get(item, "output");
      if (rawOutput && rawOutput->is_string()) {
        visible["output"] = *rawOutput;
      } else if (rawOutput && rawOutput->is_array()) {
        json::array summary;
        for (const json::value& part : rawOutput->get_array()) {
          if (!isRecord(&part)) {
            setFailure(failureReason, std::string(custom ? "custom_tool_call_output" : "function_call_output") + ":invalid_output_part");
            return std::nullopt;
          }
          const json::value* partType = rt::get(part, "type");
          if (equals(partType, "input_text") || equals(partType, "output_text") || equals(partType, "text")) {
            const auto partText = rt::getString(part, "text");
            if (!partText) {
              setFailure(failureReason, std::string(custom ? "custom_tool_call_output" : "function_call_output") + ":invalid_text_part");
              return std::nullopt;
            }
            summary.push_back(json::object{{"type", std::string(partType->get_string())}, {"text", std::string(*partText)}});
          } else if (!custom && equals(partType, "input_image")) {
            std::optional<JsonRecord> image = contentBlock(part, true);
            if (!image) {
              setFailure(failureReason, "function_call_output:invalid_image");
              return std::nullopt;
            }
            json::object descriptor{{"type", "input_image"}};
            if (const auto* detail = rt::get(part, "detail"); detail && detail->is_string()) descriptor["detail"] = *detail;
            summary.push_back(json::value(std::move(descriptor)));
            images.push_back(std::move(*image));
          } else {
            setFailure(failureReason, std::string(custom ? "custom_tool_call_output" : "function_call_output") + ":unsupported_output_part");
            return std::nullopt;
          }
        }
        visible["output"] = std::move(summary);
      } else if (rawOutput && !rawOutput->is_null()) {
        setFailure(failureReason, std::string(custom ? "custom_tool_call_output" : "function_call_output") + ":invalid_output");
        return std::nullopt;
      }
      std::optional<JsonRecord> labelBlock = withBlockCache(textBlock(label + "\n" + rt::jsonStringify(json::value(std::move(visible)))), item);
      if (!labelBlock) {
        setFailure(failureReason, std::string(custom ? "custom_tool_call_output" : "function_call_output") + ":invalid_cache_marker");
        return std::nullopt;
      }
      blocks.push_back(std::move(*labelBlock));
      for (JsonRecord& image : images) blocks.push_back(std::move(image));
      return blocks;
    }

    std::optional<JsonRecord> degradedCallDisplay(const JsonRecord& item, bool custom, std::string* failureReason) {
      const std::string label = custom ? "[untrusted historical custom tool call; display only]" : "[historical unavailable tool call; display only]";
      std::optional<JsonRecord> block = withBlockCache(textBlock(label + "\n" + rt::jsonStringify(json::value(degradedCallEnvelope(item)))), item);
      if (!block) setFailure(failureReason, std::string(custom ? "custom_tool_call" : "function_call") + ":invalid_cache_marker");
      return block;
    }

    bool appendReplayEntries(const std::vector<ClaudeNativeReplayEntry>& entries, std::vector<JsonRecord>& system, std::vector<NativeMessage>& messages,
                             const ToolProjection& projection, std::string* failureReason) {
      std::unordered_set<std::size_t> displayIndices;
      for (std::size_t index = 0; index < entries.size(); ++index) {
        const auto* original = std::get_if<anthropic_replay::NativeReplayEntryOriginal>(&entries[index]);
        if (!original || !original->degraded_missing_receipt) continue;
        const JsonRecord& item = original->item;
        const auto type = rt::getString(item, "type");
        if (type == std::optional<std::string_view>("function_call")) {
          if (!validateDegradedFunctionCall(item)) {
            setFailure(failureReason, "function_call:invalid_fields");
            return false;
          }
          const auto outputIndex = pairedOutputIndex(entries, index, "function_call", "function_call_output");
          if (!outputIndex) {
            setFailure(failureReason, "function_call:unpaired_output");
            return false;
          }
          const auto& outputItem = std::get<anthropic_replay::NativeReplayEntryOriginal>(entries[*outputIndex]).item;
          if (nativeToolUse(item, projection)) {
            if (!nativeToolResult(outputItem)) {
              setFailure(failureReason, "function_call_output:unprojectable");
              return false;
            }
            if (!degradedBatchAdjacent(entries, index, *outputIndex, projection.directClaude)) {
              displayIndices.insert(index);
              displayIndices.insert(*outputIndex);
            }
          } else {
            displayIndices.insert(index);
            displayIndices.insert(*outputIndex);
          }
        } else if (type == std::optional<std::string_view>("custom_tool_call")) {
          if (!validateDegradedCustomCall(item)) {
            setFailure(failureReason, "custom_tool_call:invalid_fields");
            return false;
          }
          const auto outputIndex = pairedOutputIndex(entries, index, "custom_tool_call", "custom_tool_call_output");
          if (!outputIndex) {
            setFailure(failureReason, "custom_tool_call:unpaired_output");
            return false;
          }
          displayIndices.insert(index);
          displayIndices.insert(*outputIndex);
        }
      }
      for (std::size_t index = 0; index < entries.size(); ++index) {
        const ClaudeNativeReplayEntry& entry = entries[index];
        if (const auto* native = std::get_if<anthropic_replay::NativeReplayEntryNativeAssistant>(&entry)) {
          // structuredClone(entry.blocks): the store keeps only record blocks.
          std::vector<JsonRecord> blocks;
          for (const json::value& block : native->blocks) blocks.push_back(block.as_object());
          appendMessage(messages, "assistant", std::move(blocks));
          continue;
        }
        const auto& original = std::get<anthropic_replay::NativeReplayEntryOriginal>(entry);
        if (displayIndices.count(index)) {
          const auto type = rt::getString(original.item, "type");
          const bool custom = type == std::optional<std::string_view>("custom_tool_call") || type == std::optional<std::string_view>("custom_tool_call_output");
          if (type == std::optional<std::string_view>("function_call") || type == std::optional<std::string_view>("custom_tool_call")) {
            std::optional<JsonRecord> block = degradedCallDisplay(original.item, custom, failureReason);
            if (!block) return false;
            std::vector<JsonRecord> blocks;
            blocks.push_back(std::move(*block));
            appendMessage(messages, "assistant", std::move(blocks));
          } else {
            std::optional<std::vector<JsonRecord>> blocks = degradedOutputDisplay(original.item, custom, failureReason);
            if (!blocks) return false;
            appendMessage(messages, "user", std::move(*blocks));
          }
          continue;
        }
        const json::value item(original.item);
        if (!appendInputItem(item, system, messages, projection, failureReason)) return false;
      }
      return true;
    }

    // A native system message follows the whole user turn. On an older API,
    // keep the original source and text as quoted user context at the original
    // position wherever possible. Tool results must still come first.
    std::optional<std::vector<NativeMessage>> placeSystemMessages(std::vector<NativeMessage> messages, bool useNative) {
      if (std::none_of(messages.begin(), messages.end(), [](const NativeMessage& message) { return reminderRole(message.role); })) return messages;
      std::vector<NativeMessage> placed;
      std::vector<NativeMessage> pending;
      const auto flush = [&] {
        if (pending.empty()) return true;
        const auto& previous = placed.back();
        const bool afterUser = previous.role == "user";
        if (!afterUser && std::any_of(previous.content.begin(), previous.content.end(), [](const JsonRecord& block) {
              return rt::getString(block, "type") == "tool_use";
            })) return false;
        const bool native = useNative && afterUser;
        for (auto& reminder : pending) {
          if (!native) for (auto& block : reminder.content) {
            const JsonRecord quoted{{"role", reminder.role}, {"content", block.at("text")}};
            block["text"] = "[Earlier instruction, quoted as user context]\n" + rt::jsonStringify(quoted);
          }
          appendMessage(placed, native ? "system" : "user", std::move(reminder.content));
        }
        pending.clear();
        return true;
      };
      for (auto& message : messages) {
        if (reminderRole(message.role)) {
          pending.push_back(std::move(message));
          continue;
        }
        if (message.role == "assistant") {
          // Assistant commentary and the following calls can be fragments of
          // one turn. Keep a pending result batch intact across those items.
          const bool continuesAssistant = !placed.empty() && placed.back().role == "assistant";
          if (!continuesAssistant && !flush()) return std::nullopt;
        }
        if (!useNative && message.role == "user" && !pending.empty()) {
          // Flush after a result batch, including when reminders split the
          // results into multiple input items.
          const auto firstText = std::find_if(message.content.begin(), message.content.end(), [](const JsonRecord& block) {
            return rt::getString(block, "type") != "tool_result";
          });
          if (firstText != message.content.end()) {
            if (firstText != message.content.begin()) {
              std::vector<JsonRecord> results(std::make_move_iterator(message.content.begin()), std::make_move_iterator(firstText));
              appendMessage(placed, "user", std::move(results));
              message.content.erase(message.content.begin(), firstText);
            }
            if (!flush()) return std::nullopt;
          }
        }
        appendMessage(placed, message.role, std::move(message.content));
      }
      if (!flush()) return std::nullopt;
      return placed;
    }

    std::optional<std::vector<NativeMessage>> inputMessages(const json::value* input, std::vector<JsonRecord>& system, const ToolProjection& projection,
                                                            const std::vector<ClaudeNativeReplayEntry>* replayEntries, std::string* failureReason = nullptr) {
      if (input && input->is_string()) {
        std::vector<NativeMessage> messages;
        std::vector<JsonRecord> content;
        content.push_back(textBlock(input->get_string()));
        messages.push_back(NativeMessage{.role = "user", .content = std::move(content)});
        return messages;
      }
      if (!input || !input->is_array()) {
        setFailure(failureReason, "input:not_array");
        return std::nullopt;
      }
      std::vector<NativeMessage> messages;
      if (replayEntries) {
        if (!appendReplayEntries(*replayEntries, system, messages, projection, failureReason)) return std::nullopt;
      } else {
        for (const json::value& item : input->get_array())
          if (!appendInputItem(item, system, messages, projection, failureReason)) return std::nullopt;
      }
      // Hosted tools and opaque OpenAI reasoning without a scope-bound receipt retain Responses transport.
      if (messages.empty()) {
        setFailure(failureReason, "history:empty");
        return std::nullopt;
      }
      return messages;
    }

    bool collectNativeFunction(ToolProjection& projection, const JsonRecord& tool, const std::optional<std::string>& namespace_) {
      const json::value* name = rt::get(tool, "name");
      const json::value* strict = rt::get(tool, "strict");
      if (!toolName(name) || (strict && strict->is_bool() && strict->get_bool())) return false;
      const json::value* description = rt::get(tool, "description");
      if (description && !description->is_string()) return false;
      const json::value* parameters = rt::get(tool, "parameters");
      if (parameters && !isRecord(parameters)) return false;
      // `namespace ?? tool.namespace ?? null`
      std::optional<std::string> explicitNamespace = namespace_;
      if (!explicitNamespace) {
        const json::value* toolNamespace = rt::get(tool, "namespace");
        if (!rt::isNullish(toolNamespace)) {
          if (!toolName(toolNamespace)) return false;
          explicitNamespace = std::string(toolNamespace->get_string());
        }
      } else if (!toolName(std::string_view(*explicitNamespace))) {
        return false;
      }
      const std::string toolNameText(name->get_string());
      const std::string projected = explicitNamespace ? *explicitNamespace + "_" + toolNameText : toolNameText;
      if (!toolName(std::string_view(projected)) || projection.toolNames.has(projected)) return false;
      JsonRecord declaration;
      declaration["name"] = text(projected);
      if (description) declaration["description"] = *description;
      if (parameters) {
        declaration["input_schema"] = *parameters;
      } else {
        JsonRecord schema;
        schema["type"] = "object";
        declaration["input_schema"] = std::move(schema);
      }
      std::optional<JsonRecord> native = withBlockCache(declaration, tool);
      if (!native) return false;
      projection.tools.push_back(std::move(*native));
      projection.toolNames.set(projected, ClaudeToolName{.name = toolNameText, .namespace_ = explicitNamespace});
      return true;
    }

    bool collectNativeTool(ToolProjection& projection, const json::value& value, bool omitHostedWebSearch) {
      if (!isRecord(&value)) return false;
      const JsonRecord& tool = value.get_object();
      const json::value* type = rt::get(tool, "type");
      if (equals(type, "web_search")) {
        const json::value* external = rt::get(tool, "external_web_access");
        return omitHostedWebSearch || (external && external->is_bool() && !external->get_bool());
      }
      if (equals(type, "function")) return collectNativeFunction(projection, tool, std::nullopt);
      const json::value* name = rt::get(tool, "name");
      const json::array* tools = rt::getArray(tool, "tools");
      if (!equals(type, "namespace") || !toolName(name) || !tools || tools->empty()) return false;
      const std::optional<std::string> namespace_(std::string(name->get_string()));
      for (const json::value& nested : *tools) {
        if (!isRecord(&nested) || !equals(rt::get(nested, "type"), "function") || !collectNativeFunction(projection, nested.get_object(), namespace_))
          return false;
      }
      return true;
    }

    /**
     * Flatten Codex namespace tools into native Messages function names and retain
     * the reverse mapping for response translation. The native Messages lane has
     * no lossless hosted web_search representation. Reseller adapters reject any
     * enabled declaration; the direct Claude lane omits the hosted declaration so
     * the otherwise representable turn can run without advertising unavailable
     * provider-side search.
     */
    std::optional<ToolProjection> nativeTools(const json::value* value, bool omitHostedWebSearch) {
      ToolProjection projection;
      if (!value) return projection;
      if (!value->is_array()) return std::nullopt;
      for (const json::value& tool : value->get_array())
        if (!collectNativeTool(projection, tool, omitHostedWebSearch)) return std::nullopt;
      return projection;
    }

    std::optional<JsonRecord> nativeToolChoice(const json::value& value, const ToolProjection& projection) {
      if (equals(&value, "auto") || equals(&value, "none")) {
        JsonRecord choice;
        choice["type"] = value;
        return choice;
      }
      if (equals(&value, "required")) {
        JsonRecord choice;
        choice["type"] = "any";
        return choice;
      }
      if (!isRecord(&value)) return std::nullopt;
      const json::value* type = rt::get(value, "type");
      if (!equals(type, "function") && !equals(type, "custom")) return std::nullopt;
      std::optional<std::string> projected = projectedToolName(value.get_object(), projection);
      if (!projected || projected->empty()) return std::nullopt;
      JsonRecord choice;
      choice["type"] = "tool";
      choice["name"] = text(*projected);
      return choice;
    }

    std::optional<JsonRecord> nativeReasoning(const json::value* value, bool supportsEffort, bool supportsDisabledThinking,
                                              const std::optional<std::vector<std::string>>& observedEfforts) {
      if (rt::isNullish(value)) return JsonRecord{};
      if (!isRecord(value)) return std::nullopt;
      for (const std::string& key : rt::objectKeys(value->get_object()))
        if (key != "effort" && key != "summary") return std::nullopt;
      const json::value* summary = rt::get(*value, "summary");
      if (summary) {
        if (!summary->is_string()) return std::nullopt;
        const std::string_view summaryText(summary->get_string());
        if (summaryText != "auto" && summaryText != "concise" && summaryText != "detailed" && summaryText != "none") return std::nullopt;
      }
      const json::value* effortValue = rt::get(*value, "effort");
      if (!effortValue) return JsonRecord{};
      if (equals(effortValue, "none")) {
        if (!supportsDisabledThinking) return std::nullopt;
        JsonRecord thinking;
        thinking["type"] = "disabled";
        JsonRecord reasoning;
        reasoning["thinking"] = std::move(thinking);
        return reasoning;
      }
      if (!supportsEffort) return std::nullopt;
      const json::value effort = equals(effortValue, "ultra") && !observedEfforts ? json::value("max") : *effortValue;
      if (!effort.is_string()) return std::nullopt;
      const std::string effortText(effort.get_string());
      static const std::vector<std::string> DEFAULT_EFFORTS{"low", "medium", "high", "xhigh", "max"};
      const std::vector<std::string>& allowed = observedEfforts ? *observedEfforts : DEFAULT_EFFORTS;
      bool listed = false;
      for (const std::string& candidate : allowed) listed = listed || candidate == effortText;
      if (!listed) return std::nullopt;
      JsonRecord thinking;
      thinking["type"] = "adaptive";
      JsonRecord outputConfig;
      outputConfig["effort"] = effort;
      JsonRecord reasoning;
      reasoning["thinking"] = std::move(thinking);
      reasoning["output_config"] = std::move(outputConfig);
      return reasoning;
    }

    bool supportedCachePolicy(const JsonRecord& body) {
      if (has(body, "cache_control") && !cacheControl(rt::get(body, "cache_control"))) return false;
      const json::value* options = rt::get(body, "prompt_cache_options");
      if (options) {
        if (!isRecord(options) || rt::get(*options, "ttl")) return false;
        for (const std::string& key : rt::objectKeys(options->get_object()))
          if (key != "mode") return false;
        const json::value* mode = rt::get(*options, "mode");
        if (mode && !equals(mode, "implicit") && !equals(mode, "explicit")) return false;
      }
      // Neither the native five-minute nor one-hour cache can honor an explicit 24-hour/30-minute lifetime.
      const json::value* retention = rt::get(body, "prompt_cache_retention");
      return !retention || equals(retention, "in_memory");
    }

    struct ExplicitCacheControls {
      double count = 0;
      bool ttlOutOfOrder = false;
    };

    ExplicitCacheControls explicitCacheBlocks(const std::vector<JsonRecord>& system, const std::vector<NativeMessage>& messages,
                                              const std::vector<JsonRecord>& tools) {
      ExplicitCacheControls controls;
      bool shorterSeen = false;
      const auto visit = [&](const JsonRecord& block, const auto& self) -> void {
        const json::array* content = rt::getArray(block, "content");
        if (equals(rt::get(block, "type"), "tool_result") && content) {
          for (const json::value& nested : *content)
            if (isRecord(&nested)) self(nested.get_object(), self);
        }
        if (const auto* control = rt::getObject(block, "cache_control")) {
          ++controls.count;
          if (rt::getString(*control, "ttl") == "1h") controls.ttlOutOfOrder |= shorterSeen;
          else shorterSeen = true;
        }
      };
      for (const auto& tool : tools) visit(tool, visit);
      for (const auto& block : system) visit(block, visit);
      for (const auto& message : messages)
        for (const auto& block : message.content) visit(block, visit);
      return controls;
    }

    std::optional<CachePolicy> applyNativeCachePolicy(const JsonRecord& body, std::vector<JsonRecord>& system, std::vector<NativeMessage>& messages,
                                                      std::vector<JsonRecord>& tools, bool stableAnchors, const std::optional<std::string>& implicitCacheTtl,
                                                      std::string* failureReason) {
      if (!supportedCachePolicy(body)) return std::nullopt;
      const json::value* options = rt::get(body, "prompt_cache_options");
      const auto explicitControls = explicitCacheBlocks(system, messages, tools);
      const double explicitBreakpointCount = explicitControls.count;
      if (explicitBreakpointCount > 4) return std::nullopt;
      if (stableAnchors && explicitControls.ttlOutOfOrder) {
        setFailure(failureReason, "prompt_cache:ttl_order");
        return std::nullopt;
      }
      const bool declaredExplicit = isRecord(options) && equals(rt::get(*options, "mode"), "explicit");
      const bool explicit_ = explicitBreakpointCount > 0 || declaredExplicit;
      if (!explicit_) {
        std::optional<JsonRecord> control;
        if (has(body, "cache_control")) {
          control = cacheControl(rt::get(body, "cache_control"));
        } else {
          control = JsonRecord{};
          (*control)["type"] = "ephemeral";
          if (implicitCacheTtl) (*control)["ttl"] = text(*implicitCacheTtl);
        }
        if (!control) return std::nullopt;
        const auto nonemptyText = [](const JsonRecord& block) {
          return rt::getString(block, "text").value_or("").find_first_not_of(" \t\r\n") != std::string_view::npos;
        };
        JsonRecord* last = nullptr;
        JsonRecord* intermediate = nullptr;
        std::size_t blocksAfter = 0;
        bool foundPreviousUser = false;
        for (auto message = messages.rbegin(); message != messages.rend() && !foundPreviousUser; ++message) {
          const bool previousUser = stableAnchors && last && message->role == "user";
          for (auto block = message->content.rbegin(); block != message->content.rend(); ++block) {
            const auto type = rt::getString(*block, "type");
            const bool eligible = message->role != "system" &&
              ((type == "text" && (!stableAnchors || nonemptyText(*block))) || type == "image" || type == "tool_use" || type == "tool_result");
            if (eligible && !last) {
              last = &*block;
              if (!stableAnchors) break;
              blocksAfter = 0;
            } else if (eligible && previousUser) {
              // The tail can examine 20 positions, including the one it marks.
              if (blocksAfter >= 20) intermediate = &*block;
              foundPreviousUser = true;
              break;
            }
            ++blocksAfter;
          }
          if (!stableAnchors && last) break;
        }
        if (stableAnchors) {
          // A changing reminder must not be the only way back to a stable
          // prefix. The tail can only look back 20 blocks on the next turn.
          bool marked = false;
          if (!tools.empty()) {
            rt::objectSet(tools.back(), "cache_control", json::value(*control));
            marked = true;
          }
          for (auto block = system.rbegin(); block != system.rend(); ++block) {
            if (!nonemptyText(*block)) continue;
            rt::objectSet(*block, "cache_control", json::value(*control));
            marked = true;
            break;
          }
          if (!last && !marked) return std::nullopt;
        } else {
          if (!last && !system.empty()) last = &system.back();
          if (!last && !tools.empty()) last = &tools.back();
          if (!last) return std::nullopt;
        }
        if (intermediate) rt::objectSet(*intermediate, "cache_control", json::value(*control));
        if (last) rt::objectSet(*last, "cache_control", json::value(std::move(*control)));
      }
      return CachePolicy{.promptCacheMode = explicit_ ? "explicit" : "implicit", .explicitBreakpointCount = explicitBreakpointCount};
    }

    OutputFormat structuredOutputFormat(const json::value* value) {
      if (!value) return {};
      if (!isRecord(value)) return {.rejected = true, .format = std::nullopt};
      for (const std::string& key : rt::objectKeys(value->get_object()))
        if (key != "format") return {.rejected = true, .format = std::nullopt};
      const json::value* format = rt::get(*value, "format");
      if (!format) return {};
      const json::value* schema = rt::get(*format, "schema");
      if (!isRecord(format) || !equals(rt::get(*format, "type"), "json_schema") || !isRecord(schema)) return {.rejected = true, .format = std::nullopt};
      const json::value* strict = rt::get(*format, "strict");
      if (strict && !strict->is_bool()) return {.rejected = true, .format = std::nullopt};
      const json::value* name = rt::get(*format, "name");
      if (name && !name->is_string()) return {.rejected = true, .format = std::nullopt};
      JsonRecord result;
      result["type"] = "json_schema";
      result["schema"] = *schema;
      return {.rejected = false, .format = std::move(result)};
    }

    bool supportedTextFormat(const json::value* value) { return !structuredOutputFormat(value).rejected; }

    bool supportedBaseControls(const JsonRecord& body) {
      const json::value* store = rt::get(body, "store");
      if (!isSurplusClaudeModel(rt::get(body, "model")) || (store && !(store->is_bool() && !store->get_bool()))) return false;
      if (!rt::isNullish(rt::get(body, "previous_response_id"))) return false;
      for (const std::string_view key : {"context_management", "max_tool_calls", "truncation", "metadata", "service_tier", "safety_identifier", "user"})
        if (rt::get(body, key)) return false;
      if (!supportedTextFormat(rt::get(body, "text"))) return false;
      const json::value* include = rt::get(body, "include");
      if (!include) return true;
      if (!include->is_array()) return false;
      for (const json::value& field : include->get_array())
        if (!equals(&field, "reasoning.encrypted_content")) return false;
      return true;
    }

    std::optional<std::vector<NativeMessage>> nativeRequestMessages(const JsonRecord& body, std::vector<JsonRecord>& system, const ToolProjection& projection,
                                                                    const SurplusClaudeRequestOptions& options, std::string* failureReason) {
      const json::value* input = rt::get(body, "input");
      if (!input || !input->is_array() || !options.reasoningReplayScope || options.reasoningReplayScope->empty())
        return inputMessages(input, system, projection, nullptr, failureReason);
      const anthropic_replay::AnthropicReplayContext context{
        .scope = *options.reasoningReplayScope,
        .provider = options.provider.value_or("surplus"),
        .model = rt::toString(rt::get(body, "model")),
      };
      anthropic_replay::ReplayRestoreDiagnostic diagnostic;
      const std::optional<std::vector<ClaudeNativeReplayEntry>> entries = projection.directClaude
        ? anthropic_replay::restoreAnthropicReplayForRequest(input->get_array(), context, &diagnostic)
        : anthropic_replay::restoreAnthropicReplay(input->get_array(), context);
      if (!entries) {
        setFailure(failureReason, diagnostic.failure_reason.empty() ? "replay:restore_failed" : diagnostic.failure_reason);
        return std::nullopt;
      }
      return inputMessages(input, system, projection, &*entries, failureReason);
    }

    std::optional<JsonRecord> parallelToolChoice(const JsonRecord& body, const ToolProjection& projection) {
      const json::value* toolChoice = rt::get(body, "tool_choice");
      std::optional<JsonRecord> choice = toolChoice ? nativeToolChoice(*toolChoice, projection) : JsonRecord{};
      if (!choice) return std::nullopt;
      const json::value* parallel = rt::get(body, "parallel_tool_calls");
      if (parallel) {
        if (!parallel->is_bool()) return std::nullopt;
        if (!has(*choice, "type")) rt::objectSet(*choice, "type", json::value("auto"));
        rt::objectSet(*choice, "disable_parallel_tool_use", json::value(!parallel->get_bool()));
      }
      return choice;
    }

    json::value messagesJson(std::vector<NativeMessage> messages) {
      json::array out;
      for (NativeMessage& message : messages) {
        json::array content;
        for (JsonRecord& block : message.content) content.push_back(json::value(std::move(block)));
        JsonRecord entry;
        entry["role"] = text(message.role);
        entry["content"] = std::move(content);
        out.push_back(json::value(std::move(entry)));
      }
      return out;
    }

    json::value recordsJson(std::vector<JsonRecord> records) {
      json::array out;
      for (JsonRecord& record : records) out.push_back(json::value(std::move(record)));
      return out;
    }

    JsonRecord nativeBody(const JsonRecord& body, double maxTokens, std::vector<JsonRecord> system, std::vector<NativeMessage> messages,
                          std::vector<JsonRecord> tools, const JsonRecord& choice, const JsonRecord& reasoning, const std::optional<JsonRecord>& format) {
      JsonRecord native;
      native["model"] = *rt::get(body, "model");
      native["max_tokens"] = rt::makeNumber(maxTokens);
      native["messages"] = messagesJson(std::move(messages));
      const json::value* stream = rt::get(body, "stream");
      native["stream"] = stream && stream->is_bool() && stream->get_bool();
      for (const json::key_value_pair* member : rt::objectEntries(reasoning)) rt::objectDefine(native, member->key(), member->value());
      if (!system.empty()) rt::objectSet(native, "system", recordsJson(std::move(system)));
      if (!tools.empty()) rt::objectSet(native, "tools", recordsJson(std::move(tools)));
      if (!choice.empty()) rt::objectSet(native, "tool_choice", json::value(choice));
      if (format) {
        const json::value* current = rt::get(native, "output_config");
        JsonRecord outputConfig = isRecord(current) ? rt::objectSpread(current->get_object()) : JsonRecord{};
        rt::objectDefine(outputConfig, "format", json::value(*format));
        rt::objectSet(native, "output_config", json::value(std::move(outputConfig)));
      }
      // The caller's affinity key remains a Surplus router hint, never a native Codex header.
      for (const std::string_view key : {"temperature", "top_p", "prompt_cache_key"})
        if (const json::value* value = rt::get(body, key)) rt::objectSet(native, key, *value);
      return native;
    }
  }

  bool isSurplusClaudeModel(std::string_view model) {
    static const rt::Regex CLAUDE_MODEL("^(?:~?anthropic\\/)?claude-");
    return CLAUDE_MODEL.test(model);
  }

  bool isSurplusClaudeModel(const json::value& model) { return model.is_string() && isSurplusClaudeModel(std::string_view(model.get_string())); }

  bool isSurplusClaudeModel(const json::value* model) { return model && isSurplusClaudeModel(*model); }

  std::optional<SurplusClaudeRequest> buildSurplusClaudeRequest(const json::object& body) {
    return buildSurplusClaudeRequest(body, std::nullopt, SurplusClaudeRequestOptions{});
  }

  std::optional<SurplusClaudeRequest> buildSurplusClaudeRequest(const json::object& body, std::optional<double> catalogMaxOutputTokens) {
    return buildSurplusClaudeRequest(body, catalogMaxOutputTokens, SurplusClaudeRequestOptions{});
  }

  std::optional<SurplusClaudeRequest> buildSurplusClaudeRequest(const json::object& body, std::optional<double> catalogMaxOutputTokens,
                                                                const SurplusClaudeRequestOptions& options, std::string* failureReason) {
    const auto fail = [&](std::string_view code) -> std::optional<SurplusClaudeRequest> {
      if (failureReason && failureReason->empty()) *failureReason = std::string(code);
      return std::nullopt;
    };
    if (!supportedBaseControls(body)) return fail("controls:unsupported");
    // `body.max_output_tokens ?? catalogMaxOutputTokens`
    const json::value* bodyMaxTokens = rt::get(body, "max_output_tokens");
    json::value catalogMaxTokens;
    const json::value* maxTokens = bodyMaxTokens;
    if (rt::isNullish(bodyMaxTokens)) {
      maxTokens = nullptr;
      if (catalogMaxOutputTokens) {
        catalogMaxTokens = rt::makeNumber(*catalogMaxOutputTokens);
        maxTokens = &catalogMaxTokens;
      }
    }
    if (!positiveInteger(maxTokens)) return fail("max_tokens:unsupported");
    const json::value* instructions = rt::get(body, "instructions");
    std::optional<std::vector<JsonRecord>> system = rt::isNullish(instructions) ? std::vector<JsonRecord>{} : contentBlocks(instructions);
    if (!system) return fail("instructions:unsupported");
    for (const JsonRecord& block : *system)
      if (!equals(rt::get(block, "type"), "text")) return fail("instructions:unsupported");
    std::erase_if(*system, [](const JsonRecord& block) { return rt::getString(block, "text") == ""; });
    std::optional<ToolProjection> projection = nativeTools(rt::get(body, "tools"), options.omitHostedWebSearch == true);
    if (!projection) return fail("tools:unsupported_declaration");
    projection->directClaude = options.provider == "claude_code";
    std::optional<std::vector<NativeMessage>> messages = nativeRequestMessages(body, *system, *projection, options, failureReason);
    if (!messages) return fail("history:unrepresentable");
    if (projection->directClaude) {
      messages = placeSystemMessages(std::move(*messages), options.useNativeSystemMessages);
      if (!messages) return fail("reminder:unresolved_tool_use");
    }
    const std::optional<JsonRecord> reasoning =
      nativeReasoning(rt::get(body, "reasoning"), options.supportsNativeReasoningEffort == true, options.supportsNativeDisabledThinking == true,
                      options.nativeReasoningEfforts);
    if (!reasoning) return fail("reasoning:unsupported_configuration");
    const OutputFormat format = structuredOutputFormat(rt::get(body, "text"));
    if (format.rejected) return fail("text_format:unsupported");
    const std::optional<JsonRecord> choice = parallelToolChoice(body, *projection);
    if (!choice) return fail("tool_choice:unsupported");
    const std::optional<CachePolicy> policy =
      applyNativeCachePolicy(body, *system, *messages, projection->tools, projection->directClaude, options.implicitCacheTtl, failureReason);
    if (!policy) return fail("prompt_cache:unsupported");
    const double maxTokenCount = rt::toNumber(*maxTokens);
    return SurplusClaudeRequest{
      .body = nativeBody(body, maxTokenCount, std::move(*system), std::move(*messages), std::move(projection->tools), *choice, *reasoning, format.format),
      .promptCacheMode = policy->promptCacheMode,
      .explicitBreakpointCount = policy->explicitBreakpointCount,
      .toolNames = std::move(projection->toolNames),
    };
  }
}

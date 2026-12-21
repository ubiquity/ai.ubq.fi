#include "uos/provider/venice.hpp"

#include "uos/bounded_response_body.hpp"
#include "uos/rt/clock.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/string.hpp"
#include "uos/rt/text_codec.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace uos::provider::venice {
  namespace {
    constexpr std::string_view MODELS_URL = "https://api.venice.ai/api/v1/models?type=text";
    constexpr double MODELS_TIMEOUT_MS = 10'000;
    constexpr double MODELS_MAX_BYTES = 2 * 1024 * 1024;
    constexpr double MODELS_TTL_MS = 5 * 60'000;
    constexpr double MODELS_RETRY_MS = 30'000;

    std::shared_ptr<const ModelsSnapshot> snapshot;
    std::optional<rt::Promise<std::shared_ptr<const ModelsSnapshot>>> inFlight;
    double retryAfterMs = 0;

    std::optional<double> positiveTokenCount(std::optional<double> value) {
      return value && rt::Number::isSafeInteger(*value) && *value > 0 ? value : std::nullopt;
    }

    std::optional<std::string> reasoningEffort(const json::value& value) {
      if (value.is_null()) return std::string("none");
      if (value.is_string() && !value.as_string().empty()) return std::string(value.as_string());
      return std::nullopt;
    }

    std::vector<TextModel> textModels(const json::array& data) {
      std::vector<TextModel> models;
      std::unordered_set<std::string> ids;
      for (const auto& row : data) {
        if (rt::getString(row, "type") != "text") continue;
        const auto id = rt::getString(row, "id");
        if (!id || id->empty() || id->starts_with("e2ee-") ||
            !std::all_of(id->begin(), id->end(), [](char c) { return c > ' ' && c <= '~'; })) continue;
        const auto* spec = rt::getObject(row, "model_spec");
        if (!spec || rt::getBool(*spec, "offline") == true || rt::getString(*spec, "privacy") == "e2ee") continue;
        const auto* capabilities = rt::getObject(*spec, "capabilities");
        if (capabilities && rt::getBool(*capabilities, "supportsE2EE") == true) continue;
        std::string gatewayId = std::string(MODEL_PREFIX) + std::string(*id);
        if (!ids.insert(gatewayId).second) continue;

        auto contextWindow = positiveTokenCount(rt::getNumber(row, "context_length"));
        if (!contextWindow) contextWindow = positiveTokenCount(rt::getNumber(*spec, "availableContextTokens"));
        const auto created = rt::getNumber(row, "created").value_or(0);
        TextModel model{
          .id = std::move(gatewayId),
          .name = std::string(rt::getString(*spec, "name").value_or(*id)),
          .description = std::string(rt::getString(*spec, "description").value_or("")),
          .created = rt::Number::isSafeInteger(created) && created >= 0 ? created : 0,
          .contextWindow = contextWindow,
          .maxOutputTokens = positiveTokenCount(rt::getNumber(*spec, "maxCompletionTokens")),
          .supportsTools = capabilities && rt::getBool(*capabilities, "supportsFunctionCalling") == true,
          .supportsStructuredOutput = capabilities && rt::getBool(*capabilities, "supportsResponseSchema") == true,
          .reasoningEfforts = {},
          .defaultReasoningEffort = std::nullopt,
        };
        if (capabilities) {
          if (const auto* options = rt::getArray(*capabilities, "reasoningEffortOptions")) {
            for (const auto& option : *options) {
              if (auto effort = reasoningEffort(option)) model.reasoningEfforts.push_back(std::move(*effort));
            }
          }
          if (const auto* effort = rt::get(*capabilities, "defaultReasoningEffort")) model.defaultReasoningEffort = reasoningEffort(*effort);
        }
        models.push_back(std::move(model));
      }
      return models;
    }

    rt::Task<std::shared_ptr<const ModelsSnapshot>> requestTextModels() {
      try {
        const auto signal = rt::AbortSignal::timeout(MODELS_TIMEOUT_MS);
        rt::RequestInit init{
          .headers = rt::Headers{{"Accept", "application/json"}},
          .signal = signal,
          .redirect = "error",
        };
        const rt::Promise<rt::Response> pending(rt::fetch(std::string(MODELS_URL), init));
        const auto response = co_await pending.wait();
        if (response.ok()) {
          bounded_response_body::ReadBoundedResponseBodyOptions options{
            .signal = signal,
            .maxBytes = MODELS_MAX_BYTES,
            .timeoutMs = MODELS_TIMEOUT_MS,
            .cancellationReason = "Venice model discovery was incomplete",
          };
          auto reading = bounded_response_body::readBoundedResponseBody(response, options);
          const auto captured = co_await std::move(reading);
          if (captured.complete) {
            const auto payload = rt::jsonParse(rt::decodeUtf8(captured.bytes));
            if (const auto* data = rt::getArray(payload, "data")) {
              snapshot = std::make_shared<ModelsSnapshot>(ModelsSnapshot{textModels(*data), rt::dateNow()});
              retryAfterMs = 0;
              co_return snapshot;
            }
          }
        } else if (const auto body = response.body()) {
          (void)body->cancelPromise().catch_(rt::ignoreRejection);
        }
      } catch (...) {
      }
      retryAfterMs = rt::dateNow() + MODELS_RETRY_MS;
      co_return snapshot;
    }
  }

  std::optional<std::string> readApiKey() {
    const auto value = rt::env::get("VENICE_API_KEY");
    const auto key = rt::trim(value.value_or(""));
    return key.empty() ? std::nullopt : std::optional(key);
  }

  bool configured() { return readApiKey().has_value(); }

  bool isVeniceModel(std::string_view model) { return model.starts_with(MODEL_PREFIX); }

  rt::Task<std::shared_ptr<const ModelsSnapshot>> fetchTextModels(FetchTextModelsOptions options) {
    const double now = rt::dateNow();
    if (!options.force && ((snapshot && now < snapshot->updatedAtMs + MODELS_TTL_MS) || now < retryAfterMs)) co_return snapshot;
    if (inFlight) {
      const auto pending = *inFlight;
      co_return co_await pending.wait();
    }
    const rt::Promise<std::shared_ptr<const ModelsSnapshot>> pending(requestTextModels());
    inFlight = pending;
    const auto cleanup = rt::scopeExit([] { inFlight.reset(); });
    co_return co_await pending.wait();
  }

  std::shared_ptr<const ModelsSnapshot> cachedTextModels() { return snapshot; }

  void resetTextModelsCacheForTest() {
    snapshot.reset();
    inFlight.reset();
    retryAfterMs = 0;
  }
}

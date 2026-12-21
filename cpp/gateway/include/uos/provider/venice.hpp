#pragma once

#include "uos/rt/async.hpp"

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uos::provider::venice {
  inline constexpr std::string_view PROVIDER_ID = "venice";
  inline constexpr std::string_view MODEL_PREFIX = "venice/";

  struct TextModel {
    std::string id;
    std::string name;
    std::string description;
    double created;
    std::optional<double> contextWindow;
    std::optional<double> maxOutputTokens;
    bool supportsTools;
    bool supportsStructuredOutput;
    std::vector<std::string> reasoningEfforts;
    std::optional<std::string> defaultReasoningEffort;
  };

  struct ModelsSnapshot {
    std::vector<TextModel> models;
    double updatedAtMs;
  };

  struct FetchTextModelsOptions {
    bool force = false;
  };

  std::optional<std::string> readApiKey();
  bool configured();
  bool isVeniceModel(std::string_view model);
  rt::Task<std::shared_ptr<const ModelsSnapshot>> fetchTextModels(FetchTextModelsOptions options = {});
  std::shared_ptr<const ModelsSnapshot> cachedTextModels();
  void resetTextModelsCacheForTest();
}

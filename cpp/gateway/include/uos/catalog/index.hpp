#pragma once
// Port of src/catalog/index.ts.
#include "uos/rt/async.hpp"
#include "uos/rt/http.hpp"
#include <functional>
#include <optional>
#include <string>
namespace uos::catalog::index {
  struct CodexCatalogDependencies {
    std::function<double()> now{};
    std::function<rt::Task<bool>(double)> recordSentinelDegradation{};
  };
  struct CodexCatalogRefreshResult {
    std::string status;
    std::string client_version;
    double model_count = 0;
    std::optional<double> fetched_at_ms{};
    bool refreshed = false;
  };
  rt::Task<rt::Response> handleCodexCatalogModels(rt::Request req, std::string rawVersion);
  rt::Task<rt::Response> handleCodexCatalogModels(rt::Request req, std::string rawVersion, CodexCatalogDependencies dependencies);
  // Force the exact-version Codex catalog through an upstream fetch and update the
  // normalized snapshot used by the admin catalog and runtime defaults.
  rt::Task<CodexCatalogRefreshResult> refreshCodexCatalogNow(std::string version, bool forceSnapshot = false);
  // Exact-version Codex catalog requests revalidate upstream on demand. These helpers
  // expose the current served-catalog ETag for inference response hints without
  // performing provider or upstream network work.
  std::optional<std::string> clientVersionFromRequest(const rt::Request& req);
  rt::Task<std::optional<std::string>> currentCodexCatalogEtag(std::string version);
  rt::Task<void> attachCodexCatalogEtag(const rt::Request& req, rt::Response& response);
  std::optional<std::string> getCatalogClientVersion(const rt::Request& req);
}

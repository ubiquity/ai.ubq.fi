// Links the sources of tests/codex_auth_coverage_test.cpp.
#include "uos/codex/auth_refresh.hpp"
#include "uos/rt/memory.hpp"
#include "uos/rt/test_async.hpp"

#include <cstdint>

namespace {
  namespace rt = uos::rt;
  namespace auth_refresh = uos::codex::auth_refresh;
  using uos::types::CodexAuthState;

  constexpr int waitCount = 32;
  const CodexAuthState refreshed{
    .access_token = "fixture access token",
    .refresh_token = "fixture refresh token",
    .account_id = "fixture account",
    .updated_at_ms = 1,
  };

  std::uint64_t pendingPromiseCount() {
    const auto memory = rt::memory::snapshot(false);
    return memory.at("caches").as_object().at("runtime_pending_promises").as_object().at("entries").as_uint64();
  }
}

ASYNC_TEST("completed Codex auth refresh waits release private abort promises") {
  const auto baseline = pendingPromiseCount();
  for (int i = 0; i < waitCount; ++i) {
    const rt::AbortController caller;
    const auto refresh = rt::withResolvers<CodexAuthState>();
    const rt::Promise<CodexAuthState> waiting(auth_refresh::awaitWithoutCancellingSharedWork(refresh.promise, caller.signal()));
    refresh.resolve(refreshed);
    const auto result = co_await waiting.wait();
    EXPECT_EQ(result, refreshed);
  }
  co_await rt::microtask();
  const auto afterSuccess = pendingPromiseCount();
  EXPECT_EQ(afterSuccess, baseline);

  const auto failure = rt::makeReason(rt::JsError("refresh failed"));
  for (int i = 0; i < waitCount; ++i) {
    const rt::AbortController caller;
    const auto refresh = rt::withResolvers<CodexAuthState>();
    const rt::Promise<CodexAuthState> waiting(auth_refresh::awaitWithoutCancellingSharedWork(refresh.promise, caller.signal()));
    refresh.reject(failure);
    EXPECT_REJECTS_REASON(waiting.wait(), failure);
  }
  co_await rt::microtask();
  const auto afterRejection = pendingPromiseCount();
  EXPECT_EQ(afterRejection, baseline);
}

ASYNC_TEST("cancelled Codex auth refresh waits release private abort promises") {
  const auto baseline = pendingPromiseCount();
  const auto reason = rt::makeReason(rt::DOMException("caller cancelled", "AbortError"));
  for (int i = 0; i < waitCount; ++i) {
    const rt::AbortController caller;
    const auto refresh = rt::withResolvers<CodexAuthState>();
    const rt::Promise<CodexAuthState> waiting(auth_refresh::awaitWithoutCancellingSharedWork(refresh.promise, caller.signal()));
    caller.abort(reason);
    EXPECT_REJECTS_REASON(waiting.wait(), reason);
    EXPECT(refresh.promise.pending());
    refresh.resolve(refreshed);
  }
  co_await rt::microtask();
  EXPECT_EQ(pendingPromiseCount(), baseline);
}

#pragma once

#include "uos/rt/abort.hpp"
#include "uos/rt/stream.hpp"

namespace uos {
  inline rt::Reason streamReadAbortReason(const rt::AbortSignal& signal) {
    return rt::isError(signal.reason()) ? signal.reason() : rt::makeReason(rt::DOMException("The stream was aborted.", "AbortError"));
  }

  inline rt::Task<rt::ReadableStreamReadResult<rt::ByteChunk>> readStreamWithAbort(
    rt::ReadableStreamDefaultReader<rt::ByteChunk> reader, rt::AbortSignal signal,
    rt::Reason (*reasonForAbort)(const rt::AbortSignal&) = streamReadAbortReason) {
    using ReadResult = rt::ReadableStreamReadResult<rt::ByteChunk>;
    const auto aborted = rt::withResolvers<ReadResult>();
    const rt::EventListener onAbort([reject = aborted.reject, weakSignal = std::weak_ptr(signal.state()), reasonForAbort] {
      if (auto state = weakSignal.lock()) reject(reasonForAbort(rt::AbortSignal(state)));
    });
    const auto cleanup = rt::scopeExit([&] {
      signal.removeEventListener("abort", onAbort);
      // A completed read disarms this private promise. Release its reaction
      // and the chunk retained by the race, including on coroutine teardown.
      aborted.resolve(ReadResult{.done = true, .value = std::nullopt});
    });
    try {
      signal.addEventListener("abort", onAbort, {.once = true});
      if (signal.aborted()) onAbort();
    } catch (...) {
      aborted.reject(std::current_exception());
    }
    // A buffered read wins when both inputs have already settled.
    const auto raced = rt::race(reader.readPromise(), aborted.promise);
    auto result = co_await raced.wait();
    co_return result;
  }
}

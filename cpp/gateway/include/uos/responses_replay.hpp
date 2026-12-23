#pragma once
// Shared pull-driven replay for committed Responses streams with buffered precommit events.
#include "uos/responses_failover_stream.hpp"
#include "uos/responses_stream.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/prelude.hpp"
#include "uos/rt/text_codec.hpp"

#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uos::responses_replay {
  inline constexpr std::size_t MAX_REPLAY_REASONING_DELTA_BYTES = 8 * 1024;

  namespace detail {
    namespace rs = responses_stream;
    namespace fs = responses_failover_stream;

    inline bool nonEmptyStringField(const json::object& value, std::string_view key) {
      const auto field = rt::getString(value, key);
      return field && !field->empty();
    }

    inline std::optional<double> replaySequenceNumber(const rs::ResponsesStreamEvent& event) {
      const json::value* value = rt::get(event.value, "sequence_number");
      if (!value || !rt::isNumber(*value) || !rt::Number::isSafeInteger(*value)) return std::nullopt;
      const auto sequence = rt::getNumber(*value);
      if (!sequence || *sequence < 0) return std::nullopt;
      return *sequence;
    }

    inline bool replaySafeIndex(const json::object& value, std::string_view key) {
      const json::value* field = rt::get(value, key);
      return field && rt::isNumber(*field) && rt::Number::isSafeInteger(*field) && *rt::getNumber(*field) >= 0;
    }

    inline std::optional<std::string> replayExplicitResponseId(const rs::ResponsesStreamEvent& event) {
      if (!rt::hasOwn(event.value, "response_id")) return std::nullopt;
      const auto id = rt::getString(event.value, "response_id");
      if (!id || id->empty()) return std::nullopt;
      return std::string(*id);
    }

    inline std::optional<std::string> replayResponseId(const rs::ResponsesStreamEvent& event) {
      if (const auto explicitId = replayExplicitResponseId(event)) return explicitId;
      if (const auto* response = rt::getObject(event.value, "response")) {
        if (const auto id = rt::getString(*response, "id"); id && !id->empty()) return std::string(*id);
      }
      return std::nullopt;
    }

    inline bool mergeableReasoningSummaryDelta(const rs::ResponsesStreamEvent& event, const std::optional<std::string>& responseId) {
      if (event.type != "response.reasoning_summary_text.delta" || !responseId) return false;
      if (!nonEmptyStringField(event.value, "delta") || !nonEmptyStringField(event.value, "item_id")) return false;
      if (!replaySafeIndex(event.value, "output_index") || !replaySafeIndex(event.value, "summary_index")) return false;
      return true;
    }

    inline bool identicalReasoningDeltaMetadata(const rs::ResponsesStreamEvent& first, const rs::ResponsesStreamEvent& next) {
      if (first.type != next.type) return false;
      const auto ignored = [](std::string_view key) { return key == "delta" || key == "sequence_number"; };
      std::size_t firstFields = 0;
      for (const auto& [key, value] : first.value) {
        if (ignored(key)) continue;
        ++firstFields;
        const json::value* candidate = rt::get(next.value, key);
        if (!candidate || !rt::deepEqual(value, *candidate)) return false;
      }
      std::size_t nextFields = 0;
      for (const auto& [key, value] : next.value) {
        (void)value;
        if (!ignored(key)) ++nextFields;
      }
      return firstFields == nextFields;
    }

    struct BufferedReplayPlan {
      std::vector<std::string> frames;
      bool restamp = false;
      std::optional<double> nextSequence;
    };

    inline void releaseReplayFrames(BufferedReplayPlan& plan) {
      std::vector<std::string>().swap(plan.frames);
    }

    inline BufferedReplayPlan planBufferedReplay(std::vector<rs::ResponsesStreamEvent> buffered) {
      struct ActiveRun {
        bool active = false;
        rs::ResponsesStreamEvent first;
        std::string text;
        std::size_t count = 0;
        std::optional<std::string> responseId;
      };
      std::vector<rs::ResponsesStreamEvent> events;
      events.reserve(buffered.size());
      std::optional<std::string> currentResponseId;
      ActiveRun run;
      bool merged = false;
      std::size_t firstMerged = 0;

      const auto flush = [&] {
        if (!run.active) return;
        if (run.count > 1) {
          json::object value = rt::objectSpread(run.first.value);
          rt::objectDefine(value, "delta", json::string(run.text));
          events.push_back(fs::responseEventFromValue(std::move(value)));
          if (!merged) {
            merged = true;
            firstMerged = events.size() - 1;
          }
        } else {
          events.push_back(std::move(run.first));
        }
        run = ActiveRun{};
      };

      for (rs::ResponsesStreamEvent& event : buffered) {
        if (const auto eventResponseId = replayResponseId(event)) {
          if (!currentResponseId || *eventResponseId != *currentResponseId) {
            flush();
            currentResponseId = *eventResponseId;
          }
        }
        const std::optional<std::string> resolvedResponseId =
          rt::hasOwn(event.value, "response_id") ? replayExplicitResponseId(event) : currentResponseId;
        if (mergeableReasoningSummaryDelta(event, resolvedResponseId)) {
          const std::string_view delta = *rt::getString(event.value, "delta");
          if (run.active && run.responseId == resolvedResponseId && identicalReasoningDeltaMetadata(run.first, event) &&
              run.text.size() + delta.size() <= MAX_REPLAY_REASONING_DELTA_BYTES) {
            run.text.append(delta);
            ++run.count;
            continue;
          }
          flush();
          run.active = true;
          run.text.assign(delta);
          run.first = std::move(event);
          run.count = 1;
          run.responseId = resolvedResponseId;
          continue;
        }
        flush();
        events.push_back(std::move(event));
      }
      flush();

      BufferedReplayPlan plan;
      plan.frames.reserve(events.size());
      if (!merged) {
        for (auto& event : events) plan.frames.push_back(std::move(event.raw));
        return plan;
      }

      plan.restamp = true;
      std::optional<double> lastSequence;
      std::size_t index = 0;
      for (; index < firstMerged; ++index) {
        auto& event = events[index];
        if (const auto sequence = replaySequenceNumber(event)) lastSequence = *sequence;
        plan.frames.push_back(std::move(event.raw));
      }
      std::optional<double> nextSequence = lastSequence ? std::optional<double>(*lastSequence + 1.0) : std::nullopt;
      for (; index < events.size(); ++index) {
        auto& event = events[index];
        if (const auto originalSequence = replaySequenceNumber(event)) {
          if (!nextSequence) nextSequence = *originalSequence;
          const double sequence = *nextSequence;
          (*nextSequence) += 1.0;
          if (sequence == *originalSequence) plan.frames.push_back(std::move(event.raw));
          else plan.frames.push_back(fs::rewriteResponsesEventSequence(event, sequence).raw);
        } else {
          plan.frames.push_back(std::move(event.raw));
        }
      }
      plan.nextSequence = nextSequence;
      return plan;
    }

    struct ReplayState {
      BufferedReplayPlan plan;
      std::size_t next = 0;
      rs::ResponsesStreamIterator iterator;
      bool closed = false;
    };

    inline rt::Task<void> replayPull(std::shared_ptr<ReplayState> state, rt::ReadableStreamDefaultController<rt::Bytes> controller) {
      if (state->closed) co_return;
      if (state->next < state->plan.frames.size()) {
        std::string frame = std::move(state->plan.frames[state->next++]);
        if (state->next == state->plan.frames.size()) releaseReplayFrames(state->plan);
        controller.enqueue(rt::encodeUtf8(frame));
        co_return;
      }
      try {
        auto next = co_await state->iterator.next();
        if (state->closed) co_return;
        if (next.done) {
          state->closed = true;
          releaseReplayFrames(state->plan);
          controller.close();
          co_return;
        }
        if (state->plan.restamp) {
          if (const auto originalSequence = replaySequenceNumber(*next.value)) {
            if (!state->plan.nextSequence) state->plan.nextSequence = *originalSequence;
            const double sequence = *state->plan.nextSequence;
            (*state->plan.nextSequence) += 1.0;
            if (sequence != *originalSequence) {
              controller.enqueue(rt::encodeUtf8(fs::rewriteResponsesEventSequence(*next.value, sequence).raw));
              co_return;
            }
          }
        }
        controller.enqueue(rt::encodeUtf8(next.value->raw));
      } catch (...) {
        if (!state->closed) {
          state->closed = true;
          releaseReplayFrames(state->plan);
          controller.error(std::current_exception());
        }
      }
    }

    inline void replayCancel(const std::shared_ptr<ReplayState>& state, rt::Reason) {
      if (state->closed) return;
      state->closed = true;
      releaseReplayFrames(state->plan);
      rt::spawn(state->iterator.return_(), rt::ignoreRejection);
    }
  }

  inline rt::Response replayPreparedResponses(rt::Response response, responses_failover_stream::PreparedResponsesStream prepared) {
    using detail::ReplayState;
    auto state = std::make_shared<ReplayState>(ReplayState{.plan = detail::planBufferedReplay(std::move(prepared.buffered)),
                                                           .next = 0,
                                                           .iterator = std::move(prepared.iterator),
                                                           .closed = false});
    rt::UnderlyingSource<rt::Bytes> source;
    source.pull = [state](rt::ReadableStreamDefaultController<rt::Bytes> controller) { return detail::replayPull(state, std::move(controller)); };
    source.cancel = [state](rt::Reason reason) { detail::replayCancel(state, std::move(reason)); };
    rt::ByteStream stream(std::move(source));
    return rt::Response(stream, {.status = response.status(), .statusText = response.statusText(), .headers = response.headers()});
  }
}

/**
 * Fixed local Sentinel replay consumer.
 *
 * Reads one decrypted capture pair (request envelope and recorded upstream
 * trace), replays the recorded attempts through the real recorded-upstream
 * transport and the real Responses SSE parser, and prints one bounded JSON
 * verdict. It performs no network, KV or write operation: the recorded
 * transport rejects any URL outside the exact recorded route set, and the
 * route set uses reserved synthetic hosts.
 *
 * Only the fixed synthetic route strings, HTTP statuses, terminal categories,
 * attempt counts and a closed verdict/class enum reach stdout or stderr. Raw
 * request bytes, upstream chunks, headers and error text never do.
 */
#include "tests/helpers/sentinel_recorded_upstream.hpp"
#include "uos/responses_stream.hpp"
#include "uos/rt/async.hpp"
#include "uos/rt/base64.hpp"
#include "uos/rt/http.hpp"
#include "uos/rt/json.hpp"
#include "uos/sentinel/upstream_capture.hpp"
#include "uos/utils.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace uos;
namespace rt = uos::rt;

namespace {
  using uos::responses_stream::ResponsesStreamError;
  using uos::sentinel::upstream_capture::SentinelUpstreamAttempt;
  using uos::sentinel::upstream_capture::SentinelUpstreamTrace;

  constexpr std::size_t REQUEST_FILE_MAX_BYTES = 50 * 1024 * 1024;
  constexpr std::size_t UPSTREAM_FILE_MAX_BYTES = 96 * 1024 * 1024;
  constexpr std::size_t EXPECTED_FILE_MAX_BYTES = 64 * 1024;

  constexpr std::string_view CODEX_ROUTE = "https://sentinel-replay.invalid/chatgpt-codex/responses";
  constexpr std::string_view SURPLUS_ROUTE = "https://sentinel-replay.invalid/surplus/v1/responses";
  constexpr std::string_view METERED_ROUTE = "https://sentinel-replay.invalid/metered/v1/responses";
  constexpr std::string_view CEREBRAS_ROUTE = "https://sentinel-replay.invalid/cerebras/v1/chat/completions";
  constexpr std::string_view DEEPSEEK_ROUTE = "https://sentinel-replay.invalid/deepseek/v1/chat/completions";
  constexpr std::string_view LITHOS_ROUTE = "https://sentinel-replay.invalid/lithos/v1/chat/completions";
  constexpr std::string_view OPENROUTER_ROUTE = "https://sentinel-replay.invalid/openrouter/v1/chat/completions";
  constexpr std::string_view CLAUDE_ROUTE = "https://sentinel-replay.invalid/claude-code/v1/messages";

  struct RequestEnvelope {
    std::string endpoint;
    std::string contentType;
    std::string body;
  };

  struct ExpectedObservation {
    std::optional<std::string> failureKind;
    std::optional<std::string> clientFailureKind;
    std::optional<std::string> terminalType;
    double status = 0;
    bool stream = false;
  };

  struct Observation {
    std::string verdict = "unavailable";
    std::string classification = "input_unavailable";
    std::string provider = "unavailable";
    std::optional<int> httpStatus;
    std::size_t attempts = 0;
    std::size_t chunksConsumed = 0;
    std::size_t chunksTotal = 0;
    bool transportFailed = false;
  };

  std::optional<std::string> readBounded(const char* path, std::size_t maximum) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return std::nullopt;
    input.seekg(0, std::ios::end);
    const std::streamoff size = input.tellg();
    if (size < 0 || static_cast<std::size_t>(size) > maximum) return std::nullopt;
    input.seekg(0, std::ios::beg);
    std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (text.size() > maximum) return std::nullopt;
    return text;
  }

  std::optional<RequestEnvelope> parseRequest(const json::value& value) {
    if (!value.is_object()) return std::nullopt;
    const auto endpoint = uos::utils::getString(uos::rt::get(value, "endpoint"));
    const auto method = uos::utils::getString(uos::rt::get(value, "method"));
    const auto contentType = uos::utils::getString(uos::rt::get(value, "contentType"));
    const auto body = uos::utils::getString(uos::rt::get(value, "body"));
    if (!endpoint || !method || *method != "POST" || !contentType || !body) return std::nullopt;
    if (*endpoint != "/v1/responses" && *endpoint != "/v1/chat/completions") return std::nullopt;
    return RequestEnvelope{.endpoint = *endpoint, .contentType = *contentType, .body = *body};
  }

  std::optional<ExpectedObservation> parseExpected(const json::value& value) {
    if (!value.is_object()) return std::nullopt;
    ExpectedObservation expected;
    expected.failureKind = uos::utils::getString(uos::rt::get(value, "failure_kind"));
    expected.clientFailureKind = uos::utils::getString(uos::rt::get(value, "client_failure_kind"));
    expected.terminalType = uos::utils::getString(uos::rt::get(value, "terminal_type"));
    const json::value* status = uos::rt::get(value, "status");
    if (!status || !status->is_number()) return std::nullopt;
    expected.status = status->is_int64() ? static_cast<double>(status->as_int64()) : status->as_double();
    const json::value* stream = uos::rt::get(value, "stream");
    expected.stream = stream && stream->is_bool() && stream->as_bool();
    return expected;
  }

  bool streamFramingExpected(const ExpectedObservation& expected) {
    const auto isStreamKind = [](const std::optional<std::string>& kind) {
      if (!kind) return false;
      return *kind == "read_error" || *kind == "premature_eof" || *kind == "missing_sse_terminal" ||
             *kind == "stream_eof_without_completion" || *kind == "stream_terminated_unexpectedly" ||
             *kind == "gateway_stream_read_error";
    };
    if (isStreamKind(expected.failureKind) || isStreamKind(expected.clientFailureKind)) return true;
    if (expected.status >= 500) return true;
    return expected.terminalType && (*expected.terminalType == "eof" || *expected.terminalType == "response.failed");
  }

  json::object routes() {
    return json::object{{"chatgpt_codex", std::string(CODEX_ROUTE)}, {"claude_code", std::string(CLAUDE_ROUTE)},
      {"surplus", std::string(SURPLUS_ROUTE)}, {"metered", std::string(METERED_ROUTE)}, {"cerebras", std::string(CEREBRAS_ROUTE)},
      {"deepseek", std::string(DEEPSEEK_ROUTE)}, {"lithos", std::string(LITHOS_ROUTE)}, {"openrouter", std::string(OPENROUTER_ROUTE)}};
  }

  std::string_view routeFor(std::string_view provider) {
    if (provider == "chatgpt_codex") return CODEX_ROUTE;
    if (provider == "claude_code") return CLAUDE_ROUTE;
    if (provider == "surplus") return SURPLUS_ROUTE;
    if (provider == "metered") return METERED_ROUTE;
    if (provider == "cerebras") return CEREBRAS_ROUTE;
    if (provider == "deepseek") return DEEPSEEK_ROUTE;
    if (provider == "lithos") return LITHOS_ROUTE;
    if (provider == "openrouter") return OPENROUTER_ROUTE;
    return {};
  }

  std::optional<std::string> safeTerminal(const SentinelUpstreamAttempt& attempt) {
    if (attempt.terminal == "eof" || attempt.terminal == "read_error" || attempt.terminal == "fetch_error" || attempt.terminal == "cancelled") {
      return attempt.terminal;
    }
    return std::nullopt;
  }

  bool bodylessStatus(int status) { return status == 204 || status == 205 || status == 304; }

  void fail(Observation& observation, std::string_view classification) {
    observation.verdict = "unavailable";
    observation.classification = std::string(classification);
  }

  rt::Task<void> drain(rt::Response& response) {
    if (!response.body()) co_return;
    try {
      auto reader = response.body()->getReader();
      for (;;) {
        const auto step = co_await reader.read();
        if (step.done) break;
      }
    } catch (...) {
      // A recorded read failure after headers is represented by the attempt
      // terminal; the classification below uses the recorded terminal.
    }
  }

  rt::Task<void> classifySse(Observation& observation, rt::Response& response, const ExpectedObservation& expected) {
    try {
      auto body = response.body();
      if (!body) {
        fail(observation, "sse_body_missing");
        co_return;
      }
      auto preflight = co_await uos::responses_stream::preflightResponsesStream(std::move(*body));
      bool terminalSeen = preflight.first.terminal;
      std::string terminalType = terminalSeen ? preflight.first.type : std::string();
      bool exhausted = false;
      try {
        for (;;) {
          const auto step = co_await preflight.iterator.next();
          if (step.done) {
            exhausted = true;
            break;
          }
          if (step.value && step.value->terminal) {
            terminalSeen = true;
            terminalType = step.value->type;
          }
        }
      } catch (const ResponsesStreamError& error) {
        if (error.kind == "premature_eof" || error.kind == "read_error") {
          observation.classification = error.kind == "premature_eof" ? "premature_eof" : "read_error";
          observation.verdict = streamFramingExpected(expected) ? "reproduced" : "not_reproduced";
          co_return;
        }
        fail(observation, "parser_other_failure");
        co_return;
      } catch (...) {
        fail(observation, "parser_unclassified_failure");
        co_return;
      }
      if (terminalSeen) {
        if (terminalType == "response.completed") {
          observation.verdict = "not_reproduced";
          observation.classification = "completed";
        } else {
          observation.verdict = "not_reproduced";
          observation.classification = "upstream_terminal";
        }
        co_return;
      }
      if (exhausted) {
        observation.classification = "premature_eof";
        observation.verdict = streamFramingExpected(expected) ? "reproduced" : "not_reproduced";
        co_return;
      }
      fail(observation, "parser_incomplete");
    } catch (...) {
      fail(observation, "parser_unavailable");
    }
  }

  rt::Task<Observation> replay(const RequestEnvelope& request, const SentinelUpstreamTrace& trace, const ExpectedObservation& expected) {
    Observation observation;
    observation.attempts = trace.attempts.size();
    if (trace.attempts.empty()) {
      fail(observation, "upstream_trace_empty");
      co_return observation;
    }
    if (trace.attempts_truncated || trace.bytes_truncated || trace.chunks_truncated) {
      fail(observation, "upstream_trace_truncated");
      co_return observation;
    }
    const std::string provider = trace.attempts.front().provider;
    if (provider != "chatgpt_codex") {
      // The fixed consumer replays the Codex Responses wire only. Other
      // provider projections are not recreated here.
      observation.verdict = "unsupported";
      observation.classification = "provider_projection_unsupported";
      observation.provider = provider;
      co_return observation;
    }
    for (const SentinelUpstreamAttempt& attempt : trace.attempts) {
      if (attempt.provider != provider || !safeTerminal(attempt)) {
        fail(observation, "upstream_attempt_unsupported");
        co_return observation;
      }
    }
    observation.provider = provider;
    uos::tests::helpers::sentinel_recorded_upstream::RecordedUpstreamReplay recorded;
    try {
      recorded = uos::tests::helpers::sentinel_recorded_upstream::createRecordedUpstreamReplay(trace, routes());
    } catch (...) {
      fail(observation, "recorded_transport_unavailable");
      co_return observation;
    }
    const std::string url(routeFor(provider));
    for (std::size_t index = 0; index < trace.attempts.size(); ++index) {
      const SentinelUpstreamAttempt& attempt = trace.attempts[index];
      const bool final = index + 1 == trace.attempts.size();
      rt::Response response;
      bool threw = false;
      try {
        rt::RequestInit init;
        init.method = "POST";
        init.headers = rt::Headers{{"Content-Type", request.contentType}};
        init.body = rt::BodyInit(rt::Bytes(request.body.begin(), request.body.end()));
        auto pending = recorded.fetch(url, std::move(init));
        response = co_await std::move(pending);
      } catch (...) {
        threw = true;
      }
      if (!final) {
        if (attempt.terminal == "fetch_error") {
          if (!threw) {
            fail(observation, "intermediate_transport_mismatch");
            co_return observation;
          }
          continue;
        }
        if (threw || !attempt.status || response.status() != *attempt.status) {
          fail(observation, "intermediate_transport_mismatch");
          co_return observation;
        }
        co_await drain(response);
        continue;
      }
      if (attempt.terminal == "fetch_error") {
        if (!threw) {
          fail(observation, "final_transport_mismatch");
          co_return observation;
        }
        observation.classification = "transport_error";
        observation.verdict = "unavailable";
        observation.transportFailed = true;
        break;
      }
      if (threw || !attempt.status || response.status() != *attempt.status) {
        fail(observation, "final_transport_mismatch");
        co_return observation;
      }
      observation.httpStatus = response.status();
      const std::optional<std::string> contentType = response.headers().get("content-type");
      if (attempt.status >= 400) {
        co_await drain(response);
        observation.classification = "replayed_http_error";
        observation.verdict = "not_reproduced";
        break;
      }
      if (bodylessStatus(response.status())) {
        co_await drain(response);
        observation.classification = "replayed_bodyless";
        observation.verdict = "not_reproduced";
        break;
      }
      if (contentType && *contentType == "text/event-stream") {
        co_await classifySse(observation, response, expected);
        break;
      }
      co_await drain(response);
      observation.classification = "replayed_body";
      observation.verdict = "not_reproduced";
      break;
    }
    if (observation.httpStatus || observation.transportFailed) {
      const auto snapshot = recorded.snapshot();
      observation.chunksConsumed = static_cast<std::size_t>(snapshot.chunksConsumed);
      observation.chunksTotal = static_cast<std::size_t>(snapshot.chunksTotal);
      if (snapshot.failed || snapshot.attemptsDispatched != static_cast<std::int64_t>(trace.attempts.size()) ||
          snapshot.chunksConsumed != snapshot.chunksTotal) {
        fail(observation, "recorded_transport_incomplete");
        observation.chunksConsumed = static_cast<std::size_t>(snapshot.chunksConsumed);
        observation.chunksTotal = static_cast<std::size_t>(snapshot.chunksTotal);
        co_return observation;
      }
      co_return observation;
    }
    fail(observation, "replay_plan_incomplete");
    co_return observation;
  }

  void emit(const Observation& observation) {
    json::object out;
    out["version"] = 1;
    out["verdict"] = observation.verdict;
    out["class"] = observation.classification;
    out["provider"] = observation.provider;
    out["attempts"] = static_cast<double>(observation.attempts);
    out["chunks_consumed"] = static_cast<double>(observation.chunksConsumed);
    out["chunks_total"] = static_cast<double>(observation.chunksTotal);
    if (observation.httpStatus) out["http_status"] = static_cast<double>(*observation.httpStatus);
    else out["http_status"] = nullptr;
    out["transport_failed"] = observation.transportFailed;
    const std::string text = uos::rt::jsonStringify(json::value(std::move(out)));
    std::fwrite(text.data(), 1, text.size(), stdout);
    std::fputc('\n', stdout);
  }

  std::optional<SentinelUpstreamTrace> syntheticTrace(bool complete) {
    SentinelUpstreamAttempt attempt;
    attempt.provider = "chatgpt_codex";
    attempt.status = 200;
    attempt.content_type = "text/event-stream";
    attempt.terminal = "eof";
    const std::string created = "event: response.created\ndata: {\"type\":\"response.created\",\"response\":{\"id\":\"resp_selftest\",\"object\":\"response\",\"status\":\"in_progress\"}}\n\n";
    const std::string completed = "event: response.completed\ndata: {\"type\":\"response.completed\",\"response\":{\"id\":\"resp_selftest\",\"object\":\"response\",\"status\":\"completed\",\"output\":[{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":\"ok\"}]}]}}\n\n";
    attempt.chunks_base64.push_back(uos::rt::btoa(created));
    if (complete) attempt.chunks_base64.push_back(uos::rt::btoa(completed));
    SentinelUpstreamTrace trace;
    trace.version = 1;
    trace.attempts.push_back(std::move(attempt));
    return trace;
  }

  int selftest() {
    RequestEnvelope request{.endpoint = "/v1/responses", .contentType = "application/json", .body = "{}"};
    ExpectedObservation expected;
    expected.failureKind = "read_error";
    expected.status = 502;
    auto truncated = syntheticTrace(false);
    auto complete = syntheticTrace(true);
    if (!truncated || !complete) return 2;
    const auto first = rt::blockOn(replay(request, *truncated, expected));
    const auto second = rt::blockOn(replay(request, *complete, expected));
    emit(first);
    emit(second);
    return first.verdict == "reproduced" && second.verdict == "not_reproduced" ? 0 : 1;
  }
}

int main(int argc, char** argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--selftest") {
    try {
      return selftest();
    } catch (...) {
      return 2;
    }
  }
  const std::optional<std::string> requestPath = argc == 7 && std::string_view(argv[1]) == "--request" ? std::optional<std::string>(argv[2]) : std::nullopt;
  const std::optional<std::string> upstreamPath = argc == 7 && std::string_view(argv[3]) == "--upstream" ? std::optional<std::string>(argv[4]) : std::nullopt;
  const std::optional<std::string> expectedPath = argc == 7 && std::string_view(argv[5]) == "--expected" ? std::optional<std::string>(argv[6]) : std::nullopt;
  if (!requestPath || !upstreamPath || !expectedPath) {
    Observation observation;
    fail(observation, "usage_invalid");
    emit(observation);
    return 2;
  }
  try {
    const auto requestText = readBounded(requestPath->c_str(), REQUEST_FILE_MAX_BYTES);
    const auto upstreamText = readBounded(upstreamPath->c_str(), UPSTREAM_FILE_MAX_BYTES);
    const auto expectedText = readBounded(expectedPath->c_str(), EXPECTED_FILE_MAX_BYTES);
    if (!requestText || !upstreamText || !expectedText) {
      Observation observation;
      fail(observation, "input_unavailable");
      emit(observation);
      return 2;
    }
    const auto request = parseRequest(uos::rt::jsonParse(*requestText));
    const auto expected = parseExpected(uos::rt::jsonParse(*expectedText));
    SentinelUpstreamTrace trace;
    try {
      trace = uos::sentinel::upstream_capture::parseSentinelUpstreamTrace(uos::rt::jsonParse(*upstreamText));
    } catch (...) {
      Observation observation;
      fail(observation, "upstream_trace_invalid");
      emit(observation);
      return 2;
    }
    if (!request || !expected) {
      Observation observation;
      fail(observation, "input_invalid");
      emit(observation);
      return 2;
    }
    const Observation observation = rt::blockOn(replay(*request, trace, *expected));
    emit(observation);
    return 0;
  } catch (...) {
    Observation observation;
    fail(observation, "internal_error");
    emit(observation);
    return 2;
  }
}

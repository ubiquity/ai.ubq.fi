// Links the sources of tests/live_calls_http_test.cpp.
#include "tests/helpers/loopback_http.hpp"
#include "tests/helpers/responses_conformance_client.hpp"
#include "uos/cache/prompt_analytics.hpp"
#include "uos/config.hpp"
#include "uos/handler/serve_handler.hpp"
#include "uos/kv.hpp"
#include "uos/provider/capacity_events.hpp"
#include "uos/provider/selection.hpp"
#include "uos/provider/venice.hpp"
#include "uos/rt/env.hpp"
#include "uos/rt/fetch.hpp"
#include "uos/rt/json.hpp"
#include "uos/rt/number.hpp"
#include "uos/rt/test_async.hpp"
#include "uos/rt/url.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {
  namespace rt = uos::rt;
  namespace json = uos::json;
  namespace wire = uos::runtime::http;
  namespace selection = uos::provider::selection;

  const std::string clientToken = "fixture-gateway-token";
  const std::string veniceToken = "fixture-venice-token";
  const std::string upstreamModel = "fixture-text";
  const std::string publicModel = "venice/fixture-text";
  const std::string modelsPath = "/api/v1/models?type=text";
  const std::string chatPath = "/api/v1/chat/completions";
  const std::string responsesPath = "/api/v1/responses";

  struct UpstreamCall {
    std::string method;
    std::string target;
    rt::Headers headers;
    json::value body;
  };

  json::value modelsReply() {
    return rt::jsonParse(R"({
      "object":"list",
      "data":[
        {"id":"fixture-text","created":1700000000,"type":"text","context_length":16384,"model_spec":{"name":"Fixture text","maxCompletionTokens":4096,"offline":false,"capabilities":{"supportsResponseSchema":true}}},
        {"id":"fixture-offline","created":1700000000,"type":"text","context_length":16384,"model_spec":{"name":"Fixture offline","offline":true}},
        {"id":"fixture-image","created":1700000000,"type":"image","model_spec":{"name":"Fixture image"}},
        {"id":"e2ee-fixture-text","created":1700000000,"type":"text","model_spec":{"name":"Fixture encrypted","privacy":"e2ee"}}
      ]
    })");
  }

  json::value chatReply() {
    return rt::jsonParse(R"({
      "id":"chatcmpl_venice_fixture","object":"chat.completion","created":1700000000,"model":"fixture-text",
      "choices":[{"index":0,"message":{"role":"assistant","content":"Venice chat fixture"},"finish_reason":"stop"}],
      "usage":{"prompt_tokens":3,"completion_tokens":2,"total_tokens":5}
    })");
  }

  json::value responsesReply() {
    return rt::jsonParse(R"({
      "id":"resp_venice_fixture","object":"response","created_at":1700000000,"model":"fixture-text","status":"completed",
      "output":[{"id":"msg_fixture","type":"message","status":"completed","role":"assistant","content":[{"type":"output_text","text":"Venice Responses fixture","annotations":[]}]}],
      "usage":{"input_tokens":3,"output_tokens":2,"total_tokens":5}
    })");
  }

  rt::Response streamReply(bool chat) {
    std::string stream;
    if (chat) {
      stream = "data: {\"id\":\"chatcmpl_venice_fixture\",\"object\":\"chat.completion.chunk\",\"created\":1700000000,\"model\":\"fixture-text\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"Venice chat fixture\"},\"finish_reason\":null}]}\n\n"
               "data: {\"id\":\"chatcmpl_venice_fixture\",\"object\":\"chat.completion.chunk\",\"created\":1700000000,\"model\":\"fixture-text\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n";
    } else {
      stream = "event: response.created\ndata: {\"type\":\"response.created\",\"sequence_number\":0,\"response\":{\"id\":\"resp_venice_fixture\",\"object\":\"response\",\"model\":\"fixture-text\",\"status\":\"in_progress\",\"output\":[]}}\n\n"
               "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"sequence_number\":1,\"item_id\":\"msg_fixture\",\"output_index\":0,\"content_index\":0,\"delta\":\"Venice Responses fixture\"}\n\n"
               "event: response.completed\ndata: {\"type\":\"response.completed\",\"sequence_number\":2,\"response\":"
               + rt::jsonStringify(responsesReply()) + "}\n\n";
    }
    stream += "data: [DONE]\n\n";
    rt::ResponseInit init{.headers = rt::Headers{{"content-type", "text/event-stream"}}};
    return rt::Response(std::move(stream), init);
  }

  std::string fetchUrl(const rt::RequestInfo& input) {
    if (const auto* url = std::get_if<std::string>(&input)) return *url;
    if (const auto* url = std::get_if<rt::URL>(&input)) return url->href();
    return std::get<rt::Request>(input).url();
  }

  struct Fixture {
    uos::config::Config saved = uos::config::config;
    rt::env::ScopedOverride credential{{"VENICE_API_KEY", veniceToken}};
    uos::tests::helpers::loopback_http::ScopedLoopbackFetch network;
    std::shared_ptr<rt::MemoryKv> kv = std::make_shared<rt::MemoryKv>(rt::dateNow);
    std::vector<UpstreamCall> calls;
    std::vector<std::string> destinations;
    std::optional<wire::HttpServer> upstream;
    std::optional<wire::HttpServer> gateway;
    std::unique_ptr<rt::GlobalFetchOverride> fetch;
    std::string upstreamOrigin;
    std::string gatewayOrigin;
    bool failInference = false;

    Fixture() {
      uos::provider::venice::resetTextModelsCacheForTest();
      uos::tests::helpers::responses_conformance_client::stageGatewayAssets();
      uos::config::config.isDeploy = true;
      uos::config::config.authTokens = {clientToken};
      uos::config::config.adminTokens.clear();
      uos::config::config.codexAuthJsonB64.clear();
      uos::kv::setKvForTest(kv);
      selection::resetProviderSelectionCacheForTest();
      uos::provider::capacity_events::setProviderCapacitySampleTriggerForTest([](const auto&) {});
    }

    ~Fixture() {
      uos::provider::capacity_events::setProviderCapacitySampleTriggerForTest({});
      selection::resetProviderSelectionCacheForTest();
      uos::kv::setKvForTest(nullptr);
      uos::provider::venice::resetTextModelsCacheForTest();
      uos::config::config = std::move(saved);
    }

    rt::Task<void> start() {
      wire::ServeHttpOptions options;
      options.hostname = "127.0.0.1";
      options.port = 0;
      options.onListen = [](const auto&) {};
      upstream = wire::serveHttp(options, [this](rt::Request req, wire::ServeHandlerInfo) {
        return reply(std::move(req));
      });
      const auto upstreamAddress = co_await upstream->ready.wait();
      upstreamOrigin = "http://127.0.0.1:" + rt::numberToString(upstreamAddress.port);
      gateway = wire::serveHttp(options, uos::handler::serve_handler::createServeHandler());
      const auto gatewayAddress = co_await gateway->ready.wait();
      gatewayOrigin = "http://127.0.0.1:" + rt::numberToString(gatewayAddress.port);
      fetch = std::make_unique<rt::GlobalFetchOverride>(rt::Fetch([this](rt::RequestInfo input, rt::RequestInit init) {
        const auto url = fetchUrl(input);
        destinations.push_back(url);
        for (const auto* target : {&modelsPath, &chatPath, &responsesPath}) {
          if (url == "https://api.venice.ai" + *target) {
            return rt::defaultFetch()(upstreamOrigin + *target, std::move(init));
          }
        }
        throw rt::JsError("Unmapped outbound URL in Venice fixture");
      }));
    }

    rt::Task<rt::Response> reply(rt::Request req) {
      const rt::URL url(req.url());
      const auto target = url.pathname() + url.search();
      json::value body;
      if (req.method() == "POST") body = co_await req.json();
      calls.push_back({req.method(), target, req.headers(), body});
      if (target == modelsPath) co_return rt::Response::json(modelsReply());
      if (failInference) {
        const auto error = rt::jsonParse(R"({"error":{"message":"Fixture Venice outage","code":"unavailable"}})");
        co_return rt::Response::json(error, rt::ResponseInit{.status = 503});
      }
      const bool chat = target == chatPath;
      if (rt::getBool(body, "stream") == true) co_return streamReply(chat);
      co_return rt::Response::json(chat ? chatReply() : responsesReply());
    }

    rt::Task<rt::Response> request(std::string path, std::optional<json::object> body = std::nullopt, bool authorized = true) {
      rt::RequestInit init;
      init.headers = rt::Headers{};
      if (authorized) init.headers->set("authorization", "Bearer " + clientToken);
      if (body) {
        init.method = "POST";
        init.headers->set("content-type", "application/json");
        init.body = rt::jsonStringify(*body);
      }
      return rt::defaultFetch()(gatewayOrigin + path, std::move(init));
    }

    rt::Task<void> stop() {
      const auto stopGateway = gateway->shutdown();
      const auto stopUpstream = upstream->shutdown();
      co_await stopGateway.wait();
      co_await stopUpstream.wait();
      gateway.reset();
      upstream.reset();
      co_await uos::cache::prompt_analytics::closeOptionalPromptCacheAnalytics();
    }

    std::size_t inferenceCalls() const {
      return static_cast<std::size_t>(std::count_if(calls.begin(), calls.end(), [](const auto& call) {
        return call.method == "POST";
      }));
    }
  };

  json::object inferenceBody(bool chat, bool stream, std::string model = publicModel) {
    json::object body{{"model", std::move(model)}, {"stream", stream}};
    if (chat) {
      body["messages"] = json::array{json::object{{"role", "user"}, {"content", "fixture prompt"}}};
      body["max_completion_tokens"] = 64;
      body["reasoning_effort"] = stream ? "ultra" : "none";
    } else {
      body["input"] = "fixture prompt";
    }
    return body;
  }

  rt::Task<void> expectCode(rt::Response response, int status, std::string_view code) {
    EXPECT_EQ(response.status(), status);
    const auto body = co_await response.json();
    const auto* error = rt::getObject(body, "error");
    ASSERT(error);
    EXPECT_EQ(rt::getString(*error, "code"), std::optional(code));
  }

  rt::Task<void> checkGateway(Fixture& fixture) {
    const auto unauthorized = co_await fixture.request("/v1/responses", inferenceBody(false, false), false);
    EXPECT_EQ(unauthorized.status(), 401);
    (void)co_await unauthorized.text();
    EXPECT(fixture.calls.empty());

    const auto catalog = co_await fixture.request("/v1/models");
    ASSERT_EQ(catalog.status(), 200);
    const auto payload = co_await catalog.json();
    EXPECT_EQ(rt::getString(payload, "object"), std::optional<std::string_view>("list"));
    const auto* rows = rt::getArray(payload, "data");
    ASSERT(rows);
    const auto model = std::find_if(rows->begin(), rows->end(), [](const auto& row) {
      return rt::getString(row, "id") == publicModel;
    });
    ASSERT(model != rows->end());
    EXPECT_EQ(rt::getString(*model, "object"), std::optional<std::string_view>("model"));
    EXPECT_EQ(rt::getString(*model, "owned_by"), std::optional<std::string_view>("venice"));
    for (const auto& row : *rows) {
      const auto id = rt::getString(row, "id").value_or("");
      if (id.starts_with("venice/")) EXPECT_EQ(id, std::string_view(publicModel));
    }
    ASSERT(!fixture.calls.empty());
    const auto& discovery = fixture.calls.front();
    EXPECT_EQ(discovery.method, "GET");
    EXPECT_EQ(discovery.target, modelsPath);
    EXPECT(!discovery.headers.has("authorization"));

    for (bool chat : {true, false}) {
      const std::string path = chat ? "/v1/chat/completions" : "/v1/responses";
      for (bool stream : {false, true}) {
        const auto outgoing = inferenceBody(chat, stream);
        const auto response = co_await fixture.request(path, outgoing);
        EXPECT_EQ(response.status(), 200);
        EXPECT_EQ(response.headers().get("x-uos-upstream"), std::optional<std::string>("venice"));
        ASSERT(!fixture.calls.empty());
        const auto& call = fixture.calls.back();
        EXPECT_EQ(call.method, "POST");
        EXPECT_EQ(call.target, chat ? chatPath : responsesPath);
        EXPECT_EQ(call.headers.get("authorization"), std::optional<std::string>("Bearer " + veniceToken));
        EXPECT_EQ(call.headers.get("content-type"), std::optional<std::string>("application/json"));
        EXPECT_EQ(rt::getString(call.body, "model"), std::optional<std::string_view>(upstreamModel));
        EXPECT_EQ(rt::getBool(call.body, "stream"), std::optional(stream));
        if (chat) {
          EXPECT_EQ(rt::getNumber(call.body, "max_completion_tokens"), std::optional<double>(64));
          EXPECT_EQ(rt::getString(call.body, "reasoning_effort"), std::optional<std::string_view>(stream ? "max" : "none"));
        }
        const auto inputField = chat ? "messages" : "input";
        const auto* forwardedInput = rt::get(call.body, inputField);
        ASSERT(forwardedInput);
        EXPECT_EQ(*forwardedInput, outgoing.at(inputField));
        const auto text = chat ? "Venice chat fixture" : "Venice Responses fixture";
        const auto wireBody = co_await response.text();
        EXPECT(wireBody.find(text) != std::string::npos);
        if (stream) {
          EXPECT(response.headers().get("content-type").value_or("").starts_with("text/event-stream"));
          EXPECT(wireBody.find("\"model\":\"venice/fixture-text\"") != std::string::npos);
          EXPECT(wireBody.find("\"model\":\"fixture-text\"") == std::string::npos);
          EXPECT(wireBody.find(chat ? "data: [DONE]" : "response.completed") != std::string::npos);
        } else {
          const auto parsed = rt::jsonParse(wireBody);
          EXPECT_EQ(rt::getString(parsed, "model"), std::optional<std::string_view>(publicModel));
          EXPECT_EQ(rt::getString(parsed, "object"), std::optional<std::string_view>(chat ? "chat.completion" : "response"));
          const auto* usage = rt::getObject(parsed, "usage");
          ASSERT(usage);
          EXPECT_EQ(rt::getNumber(*usage, "total_tokens"), std::optional<double>(5));
        }
      }
    }
    EXPECT_EQ(fixture.inferenceCalls(), 4U);

    for (const std::string denied : {"venice/fixture-offline", "venice/e2ee-fixture-text", "venice/unknown"}) {
      const auto response = co_await fixture.request("/v1/responses", inferenceBody(false, false, denied));
      co_await expectCode(response, 404, "model_not_found");
    }
    EXPECT_EQ(fixture.inferenceCalls(), 4U);

    fixture.failInference = true;
    const auto outage = co_await fixture.request("/v1/responses", inferenceBody(false, false));
    EXPECT(outage.status() >= 500);
    const auto failed = co_await outage.json();
    EXPECT(rt::getObject(failed, "error"));
    EXPECT_EQ(fixture.inferenceCalls(), 5U);

    const std::vector<std::string> otherProviders{"codex"};
    const auto selected = co_await selection::storeProviderSelection(fixture.kv, otherProviders);
    ASSERT(selected);
    const auto disabled = co_await fixture.request("/v1/responses", inferenceBody(false, false));
    co_await expectCode(disabled, 503, "provider_disabled");
    EXPECT_EQ(fixture.inferenceCalls(), 5U);

    const std::vector<std::string> veniceProviders{"venice"};
    const auto restored = co_await selection::storeProviderSelection(fixture.kv, veniceProviders);
    ASSERT(restored && restored->provider_ids == veniceProviders);
    rt::env::remove("VENICE_API_KEY");
    const auto unconfigured = co_await fixture.request("/v1/chat/completions", inferenceBody(true, false));
    co_await expectCode(unconfigured, 503, "venice_api_key_missing");
    EXPECT_EQ(fixture.inferenceCalls(), 5U);
    const auto forceCallsBefore = fixture.calls.size();
    auto forceTask = uos::provider::venice::fetchTextModels({.force = true});
    const auto forced = co_await std::move(forceTask);
    ASSERT(forced);
    ASSERT_EQ(forced->models.size(), 1u);
    EXPECT_EQ(fixture.calls.size(), forceCallsBefore + 1);
    EXPECT_EQ(fixture.calls.back().method, "GET");
    EXPECT_EQ(fixture.calls.back().target, modelsPath);
    EXPECT(!fixture.calls.back().headers.has("authorization"));
    EXPECT_EQ(fixture.destinations.size(), fixture.calls.size());
  }
}

ASYNC_TEST("Venice serves the OpenAI catalog and both inference wires through the native gateway") {
  Fixture fixture;
  const std::vector<std::string> veniceProviders{"venice"};
  const auto selected = co_await selection::storeProviderSelection(fixture.kv, veniceProviders);
  ASSERT(selected && selected->provider_ids == veniceProviders);
  co_await fixture.start();
  rt::Reason failure;
  try {
    co_await checkGateway(fixture);
  } catch (...) {
    failure = std::current_exception();
  }
  co_await fixture.stop();
  if (failure) std::rethrow_exception(failure);
}

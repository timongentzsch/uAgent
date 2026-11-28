// Copyright 2026 Timon Gentzsch

#include "include/api/wire.h"

#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "include/api/client.h"
#include "include/api/stream.h"
#include "include/core/config.h"
#include "include/core/env.h"
#include "include/core/limits.h"
#include "include/core/runtime_config.h"
#include "tests/unit/test_support.h"

namespace uagent {
namespace {

json FunctionSchema(const std::string& name) {
  return {{"type", "function"},
          {"function",
           {{"name", name},
            {"description", "test tool"},
            {"parameters",
             {{"type", "object"},
              {"properties", {{"path", {{"type", "string"}}}}},
              {"required", json::array({"path"})}}}}}};
}

size_t ItemsOfType(const json& values, std::string_view type) {
  if (!values.is_array()) return 0;
  size_t count = 0;
  for (const json& value : values) {
    if (JsonValue(value, "type", "") == type) ++count;
  }
  return count;
}

}  // namespace

TEST_CASE(TestWireAdapters) {
  json schemas =
      json::array({FunctionSchema("web_search"), FunctionSchema("read_path")});
  json messages = json::array(
      {{{"role", "system"}, {"content", "baseline"}},
       {{"role", "user"},
        {"content",
         json::array(
             {{{"type", "text"}, {"text", "inspect"}},
              {{"type", "image_url"},
               {"image_url",
                {{"url", "data:image/png;base64,AA=="}, {"detail", "low"}}}},
              {{"type", "file"},
               {"file",
                {{"filename", "note.pdf"},
                 {"file_data", "data:application/pdf;base64,JVBERg=="}}}}})}},
       {{"role", "assistant"},
        {"content", "calling"},
        {"tool_calls",
         json::array({{{"id", "call-1"},
                       {"type", "function"},
                       {"function",
                        {{"name", "read_path"},
                         {"arguments", R"({"path":"README.md"})"}}}}})},
        {kWireReplayField,
         {{"wire_api", "responses"},
          {"items", json::array({{{"type", "reasoning"},
                                  {"encrypted_content", "opaque"}}})}}}},
       {{"role", "tool"},
        {"tool_call_id", "call-1"},
        {"content", "contents"}}});

  WireRequest responses_request{.model = "gpt-test",
                                .messages = messages,
                                .tool_schemas = schemas,
                                .reasoning_effort = "high",
                                .max_output_tokens = 4096};
  CHECK(!EncodeWireRequest(WireApi::kResponses, responses_request)["reasoning"]
             .contains("summary"));
  responses_request.reasoning_summary = true;
  json responses = EncodeWireRequest(WireApi::kResponses, responses_request);
  CHECK(responses["reasoning"]["summary"] == "auto");
  CHECK(responses["model"] == "gpt-test");
  CHECK(responses["store"] == false);
  CHECK(responses["max_output_tokens"] == 4096);
  CHECK(responses["reasoning"]["effort"] == "high");
  CHECK(ItemsOfType(responses["input"], "reasoning") == 1);
  CHECK(ItemsOfType(responses["input"], "function_call") == 1);
  CHECK(ItemsOfType(responses["input"], "function_call_output") == 1);
  CHECK(ItemsOfType(responses["tools"], "web_search") == 0);
  CHECK(ItemsOfType(responses["tools"], "function") == 2);
  CHECK(responses["tools"][0]["name"] == "web_search");
  CHECK(responses["parallel_tool_calls"] == true);
  CHECK(responses["include"] == json::array({"reasoning.encrypted_content"}));
  CHECK(responses["input"][1]["content"][1]["type"] == "input_image");
  CHECK(responses["input"][1]["content"][2]["type"] == "input_file");
  CHECK(WireEndpoint(WireApi::kResponses) == "/responses");

  json anthropic_messages = messages;
  anthropic_messages[2][kWireReplayField] = {
      {"wire_api", "anthropic_messages"},
      {"content", json::array({{{"type", "thinking"},
                                {"thinking", "consider"},
                                {"signature", "signed"}},
                               {{"type", "tool_use"},
                                {"id", "call-1"},
                                {"name", "read_path"},
                                {"input", {{"path", "README.md"}}}}})}};
  WireRequest anthropic_request{.model = "claude-test",
                                .messages = anthropic_messages,
                                .tool_schemas = schemas,
                                .reasoning_effort = "high",
                                .max_output_tokens = 2048};
  anthropic_request.adaptive_thinking = true;
  anthropic_request.reasoning_summary = true;
  json anthropic =
      EncodeWireRequest(WireApi::kAnthropicMessages, anthropic_request);
  CHECK(anthropic["system"][0]["text"] == "baseline");
  CHECK(anthropic["system"][0]["cache_control"]["type"] == "ephemeral");
  CHECK(anthropic["max_tokens"] == 2048);
  CHECK(anthropic["cache_control"]["type"] == "ephemeral");
  CHECK(anthropic["thinking"]["type"] == "adaptive");
  CHECK(anthropic["thinking"]["display"] == "summarized");
  anthropic_request.adaptive_thinking = false;
  CHECK(!EncodeWireRequest(WireApi::kAnthropicMessages, anthropic_request)
             .contains("thinking"));
  CHECK(anthropic["output_config"]["effort"] == "high");
  CHECK(anthropic["messages"][0]["content"][1]["type"] == "image");
  CHECK(anthropic["messages"][0]["content"][2]["type"] == "document");
  CHECK(anthropic["messages"][1]["content"].size() == 2);
  CHECK(anthropic["messages"][1]["content"][0]["signature"] == "signed");
  CHECK(anthropic["messages"][2]["content"][0]["type"] == "tool_result");
  CHECK(ItemsOfType(anthropic["tools"], "web_search_20250305") == 0);
  CHECK(anthropic["tools"].size() == 2);
  CHECK(WireEndpoint(WireApi::kAnthropicMessages) == "/messages");

  WireRequest chat_request{.model = "chat-test",
                           .messages = messages,
                           .tool_schemas = schemas,
                           .reasoning_effort = "",
                           .stream_usage = true};
  json chat = EncodeWireRequest(WireApi::kChatCompletions, chat_request);
  CHECK(chat.contains("messages"));
  CHECK(!chat["messages"][2].contains(kWireReplayField));
  CHECK(chat["tools"].size() == 2);
  CHECK(chat["stream_options"]["include_usage"] == true);
  CHECK(WireEndpoint(WireApi::kChatCompletions) == "/chat/completions");

  // Declaring search changes no conversation request: the model gets the
  // function, and only a search's own side request carries the endpoint's tool.
  Api api{RuntimeConfig{}};
  api.model = "m";
  UseEndpoint(api, "https://provider.test/v1", WireApi::kResponses, true);
  json conversation = api.BuildRequestBody(json::array(), schemas);
  CHECK(ItemsOfType(conversation["tools"], "web_search") == 0);
  CHECK(ItemsOfType(conversation["tools"], "function") == 2);
  // A request that offers no tools (a title) gets no hosted search either.
  CHECK(!api.BuildRequestBody(json::array(), json::array()).contains("tools"));
  api.native_web_search = true;
  CHECK(api.BuildRequestBody(json::array(), json::array())["tools"] ==
        json::array({{{"type", "web_search"}}}));
}

TEST_CASE(TestWireStreams) {
  ChatResult responses_result;
  std::map<int, ToolCall> responses_calls;
  WireStreamState responses_state;
  std::string answer;
  std::string reasoning;
  auto responses_event = [&](const json& value) {
    WireStreamDelta delta = DecodeWireStreamEvent(
        WireApi::kResponses, JsonDump(value), responses_result, responses_calls,
        responses_state);
    answer += delta.content;
    reasoning += delta.reasoning;
  };
  responses_event(
      {{"type", "response.reasoning_text.delta"}, {"delta", "think"}});
  responses_event(
      {{"type", "response.output_item.done"},
       {"output_index", 0},
       {"item", {{"type", "reasoning"}, {"encrypted_content", "encrypted"}}}});
  responses_event({{"type", "response.output_item.done"},
                   {"output_index", 1},
                   {"item",
                    {{"type", "web_search_call"},
                     {"id", "search-1"},
                     {"status", "completed"}}}});
  responses_event({{"type", "response.output_item.added"},
                   {"output_index", 2},
                   {"item",
                    {{"type", "function_call"},
                     {"call_id", "call-1"},
                     {"name", "read_path"},
                     {"arguments", ""}}}});
  responses_event({{"type", "response.function_call_arguments.delta"},
                   {"output_index", 2},
                   {"call_id", "call-1"},
                   {"delta", R"({"path":)"}});
  responses_event({{"type", "response.function_call_arguments.done"},
                   {"output_index", 2},
                   {"call_id", "call-1"},
                   {"arguments", R"({"path":"README.md"})"}});
  responses_event({{"type", "response.output_item.done"},
                   {"output_index", 2},
                   {"item",
                    {{"type", "function_call"},
                     {"call_id", "call-1"},
                     {"name", "read_path"},
                     {"arguments", R"({"path":"README.md"})"}}}});
  responses_event(
      {{"type", "response.output_text.delta"}, {"delta", "answer"}});
  responses_event({{"type", "response.output_text.annotation.added"},
                   {"annotation",
                    {{"type", "url_citation"},
                     {"url", "https://example.test/source"},
                     {"title", "Source"}}}});
  responses_event(
      {{"type", "response.completed"},
       {"response",
        {{"status", "completed"},
         {"usage", {{"input_tokens", 10}, {"output_tokens", 4}}}}}});
  CHECK(answer == "answer");
  CHECK(reasoning == "think");
  CHECK(responses_result.reasoning_field);
  CHECK(responses_result.finish_reason == "completed");
  CHECK(responses_result.annotations.size() == 1);
  CHECK(responses_result.replay["items"].size() == 3);
  CHECK(responses_result
            .usage["server_tool_use_details"]["web_search_requests"] == 1);
  CollectToolCalls(responses_calls, responses_result);
  CHECK(responses_result.tool_calls.size() == 1);
  CHECK(responses_result.tool_calls[0].name == "read_path");
  CHECK(responses_result.tool_calls[0].args == R"({"path":"README.md"})");

  // An incomplete Responses turn is a typed stop, not a transport failure.
  // Complete calls remain executable so an output-token cutoff does not
  // repeat an already formed side effect.
  ChatResult incomplete_result;
  std::map<int, ToolCall> incomplete_calls;
  WireStreamState incomplete_state;
  auto incomplete_event = [&](const json& value) {
    return DecodeWireStreamEvent(WireApi::kResponses, JsonDump(value),
                                 incomplete_result, incomplete_calls,
                                 incomplete_state);
  };
  incomplete_event({{"type", "response.output_item.done"},
                    {"output_index", 0},
                    {"item",
                     {{"type", "function_call"},
                      {"call_id", "cutoff-call"},
                      {"name", "read_path"},
                      {"arguments", R"({"path":"README.md"})"}}}});
  incomplete_event(
      {{"type", "response.incomplete"},
       {"response",
        {{"incomplete_details", {{"reason", "max_output_tokens"}}},
         {"usage", {{"input_tokens", 4}, {"output_tokens", 2}}}}}});
  CHECK(incomplete_result.error.empty());
  CHECK(incomplete_result.incomplete);
  CHECK(incomplete_result.stop_cause == ResponseStopCause::kLength);
  CHECK(incomplete_result.stop_details["reason"] == "max_output_tokens");
  CollectToolCalls(incomplete_calls, incomplete_result);
  CHECK(incomplete_result.tool_calls.size() == 1);
  CHECK(incomplete_result.tool_calls[0].id == "cutoff-call");

  ChatResult anthropic_result;
  std::map<int, ToolCall> anthropic_calls;
  WireStreamState anthropic_state;
  std::string anthropic_answer;
  std::string anthropic_reasoning;
  auto anthropic_event = [&](const json& value) {
    WireStreamDelta delta = DecodeWireStreamEvent(
        WireApi::kAnthropicMessages, JsonDump(value), anthropic_result,
        anthropic_calls, anthropic_state);
    anthropic_answer += delta.content;
    anthropic_reasoning += delta.reasoning;
  };
  anthropic_event(
      {{"type", "message_start"},
       {"message",
        {{"usage", {{"input_tokens", 7}, {"cache_read_input_tokens", 3}}}}}});
  anthropic_event(
      {{"type", "content_block_start"},
       {"index", 0},
       {"content_block", {{"type", "thinking"}, {"thinking", ""}}}});
  anthropic_event(
      {{"type", "content_block_delta"},
       {"index", 0},
       {"delta", {{"type", "thinking_delta"}, {"thinking", "consider"}}}});
  anthropic_event(
      {{"type", "content_block_delta"},
       {"index", 0},
       {"delta", {{"type", "signature_delta"}, {"signature", "signed"}}}});
  anthropic_event({{"type", "content_block_start"},
                   {"index", 1},
                   {"content_block",
                    {{"type", "server_tool_use"},
                     {"id", "search-call"},
                     {"name", "web_search"},
                     {"input", {{"query", "C++20"}}}}}});
  anthropic_event(
      {{"type", "content_block_start"},
       {"index", 2},
       {"content_block",
        {{"type", "web_search_tool_result"},
         {"tool_use_id", "search-call"},
         {"content", json::array({{{"type", "web_search_result"},
                                   {"url", "https://example.test/cpp"},
                                   {"title", "C++"},
                                   {"encrypted_content", "opaque"}}})}}}});
  anthropic_event({{"type", "content_block_start"},
                   {"index", 3},
                   {"content_block", {{"type", "text"}, {"text", ""}}}});
  anthropic_event({{"type", "content_block_delta"},
                   {"index", 3},
                   {"delta",
                    {{"type", "citations_delta"},
                     {"citation",
                      {{"type", "web_search_result_location"},
                       {"url", "https://example.test/cpp"},
                       {"title", "C++"},
                       {"cited_text", "source text"}}}}}});
  anthropic_event({{"type", "content_block_delta"},
                   {"index", 3},
                   {"delta", {{"type", "text_delta"}, {"text", "result"}}}});
  anthropic_event({{"type", "content_block_start"},
                   {"index", 4},
                   {"content_block",
                    {{"type", "tool_use"},
                     {"id", "tool-1"},
                     {"name", "read_path"},
                     {"input", json::object()}}}});
  anthropic_event(
      {{"type", "content_block_delta"},
       {"index", 4},
       {"delta",
        {{"type", "input_json_delta"}, {"partial_json", R"({"path":"x"})"}}}});
  anthropic_event({{"type", "content_block_stop"}, {"index", 4}});
  anthropic_event({{"type", "message_delta"},
                   {"delta", {{"stop_reason", "pause_turn"}}},
                   {"usage", {{"output_tokens", 5}}}});
  anthropic_event({{"type", "message_stop"}});
  CHECK(anthropic_answer == "result");
  CHECK(anthropic_reasoning == "consider");
  CHECK(anthropic_result.stop_cause == ResponseStopCause::kPause);
  CHECK(anthropic_result.finish_reason == "pause_turn");
  CHECK(anthropic_result.annotations.size() == 1);
  CHECK(anthropic_result.replay["content"].size() == 5);
  CHECK(anthropic_result.replay["content"][0]["signature"] == "signed");
  CHECK(anthropic_result.replay["content"][2]["content"][0]
                               ["encrypted_content"] == "opaque");
  CHECK(anthropic_result.usage["server_tool_use"]["web_search_requests"] == 1);
  CollectToolCalls(anthropic_calls, anthropic_result);
  CHECK(anthropic_result.tool_calls.size() == 1);
  CHECK(anthropic_result.tool_calls[0].args == R"({"path":"x"})");
}

// A search the provider runs is visible progress, not a round this agent owes
// a result for: it reaches a presenter and never the tool loop.
TEST_CASE(TestWireStreamHostedSearch) {
  ChatResult result;
  std::map<int, ToolCall> calls;
  WireStreamState state;
  std::vector<std::pair<std::string, std::string>> steps;
  auto responses_event = [&](const json& value) {
    WireStreamDelta delta = DecodeWireStreamEvent(
        WireApi::kResponses, JsonDump(value), result, calls, state);
    CHECK(delta.activity);
    if (delta.hosted_tool) {
      json payload = HostedToolJson(*delta.hosted_tool);
      CHECK(payload["tool"] == "web_search");
      steps.emplace_back(payload["id"], payload["phase"]);
    }
  };
  responses_event({{"type", "response.output_item.added"},
                   {"output_index", 0},
                   {"item",
                    {{"type", "web_search_call"},
                     {"id", "ws_1"},
                     {"status", "in_progress"}}}});
  responses_event({{"type", "response.web_search_call.in_progress"},
                   {"output_index", 0},
                   {"item_id", "ws_1"}});
  responses_event({{"type", "response.web_search_call.searching"},
                   {"output_index", 0},
                   {"item_id", "ws_1"}});
  responses_event({{"type", "response.web_search_call.completed"},
                   {"output_index", 0},
                   {"item_id", "ws_1"}});
  // Responses reports the same finished search a second time as an output
  // item; a duplicate step would restart a spinner the row already left.
  responses_event(
      {{"type", "response.output_item.done"},
       {"output_index", 0},
       {"item",
        {{"type", "web_search_call"},
         {"id", "ws_1"},
         {"status", "completed"},
         {"action",
          {{"sources", json::array({{{"url", "https://a.test"}},
                                    {{"url", "https://b.test"}}})}}}}}});
  responses_event(
      {{"type", "response.completed"},
       {"response", {{"status", "completed"}, {"usage", json::object()}}}});
  const decltype(steps) expected_steps = {
      {"ws_1", "started"}, {"ws_1", "searching"}, {"ws_1", "completed"}};
  CHECK(steps == expected_steps);
  CHECK(result.usage["server_tool_use_details"]["web_search_requests"] == 1);
  CollectToolCalls(calls, result);
  CHECK(result.tool_calls.empty());

  // A second search is its own lifecycle, not a continuation of the first.
  responses_event({{"type", "response.output_item.added"},
                   {"output_index", 1},
                   {"item", {{"type", "web_search_call"}, {"id", "ws_2"}}}});
  CHECK(steps.size() == 4);
  CHECK(steps.back() ==
        std::make_pair(std::string("ws_2"), std::string("started")));

  // A search item the provider marks failed is a failure, not an empty result.
  ChatResult failed_result;
  std::map<int, ToolCall> failed_calls;
  WireStreamState failed_state;
  WireStreamDelta failed =
      DecodeWireStreamEvent(WireApi::kResponses,
                            JsonDump(json{{"type", "response.output_item.done"},
                                          {"output_index", 0},
                                          {"item",
                                           {{"type", "web_search_call"},
                                            {"id", "ws_9"},
                                            {"status", "failed"}}}}),
                            failed_result, failed_calls, failed_state);
  REQUIRE(failed.hosted_tool.has_value());
  CHECK(failed.hosted_tool->phase == HostedToolPhase::kFailed);

  ChatResult anthropic_result;
  std::map<int, ToolCall> anthropic_calls;
  WireStreamState anthropic_state;
  std::vector<std::pair<std::string, std::string>> anthropic_steps;
  auto anthropic_event = [&](const json& value) {
    WireStreamDelta delta = DecodeWireStreamEvent(
        WireApi::kAnthropicMessages, JsonDump(value), anthropic_result,
        anthropic_calls, anthropic_state);
    if (!delta.hosted_tool) return;
    json payload = HostedToolJson(*delta.hosted_tool);
    anthropic_steps.emplace_back(payload["id"], payload["phase"]);
  };
  anthropic_event({{"type", "content_block_start"},
                   {"index", 0},
                   {"content_block",
                    {{"type", "server_tool_use"},
                     {"id", "srvtoolu_1"},
                     {"name", "web_search"},
                     {"input", {{"query", "C++26"}}}}}});
  anthropic_event(
      {{"type", "content_block_start"},
       {"index", 1},
       {"content_block",
        {{"type", "web_search_tool_result"},
         {"tool_use_id", "srvtoolu_1"},
         {"content", json::array({{{"type", "web_search_result"},
                                   {"url", "https://example.test/cpp"}}})}}}});
  anthropic_event({{"type", "content_block_start"},
                   {"index", 2},
                   {"content_block",
                    {{"type", "tool_use"},
                     {"id", "tool-1"},
                     {"name", "read_path"},
                     {"input", json::object()}}}});
  anthropic_event({{"type", "content_block_stop"}, {"index", 2}});
  anthropic_event({{"type", "message_stop"}});
  const decltype(anthropic_steps) expected_anthropic = {
      {"srvtoolu_1", "searching"}, {"srvtoolu_1", "completed"}};
  CHECK(anthropic_steps == expected_anthropic);
  // One search, counted once, though it is named by both of its blocks.
  CHECK(anthropic_result.usage["server_tool_use"]["web_search_requests"] == 1);
  // The ordinary call still executes; only the hosted one is held back.
  CollectToolCalls(anthropic_calls, anthropic_result);
  CHECK(anthropic_result.tool_calls.size() == 1);
  CHECK(anthropic_result.tool_calls[0].name == "read_path");
  // Both server-tool blocks stay in the replay a pause_turn resends.
  CHECK(anthropic_result.replay["content"].size() == 3);
  CHECK(anthropic_result.replay["content"][0]["type"] == "server_tool_use");
  CHECK(anthropic_result.replay["content"][1]["type"] ==
        "web_search_tool_result");

  // A reply cut inside a call keeps the calls before it; the cut one is in
  // neither the calls nor the replay, where no result would answer it.
  ChatResult cut_result;
  std::map<int, ToolCall> cut_calls;
  WireStreamState cut_state;
  auto cut_event = [&](const json& value) {
    DecodeWireStreamEvent(WireApi::kAnthropicMessages, JsonDump(value),
                          cut_result, cut_calls, cut_state);
  };
  for (const auto& [index, id, input] :
       {std::tuple{0, "whole", R"({"path":"a"})"},
        std::tuple{1, "cut", R"({"path":)"}}) {
    cut_event({{"type", "content_block_start"},
               {"index", index},
               {"content_block",
                {{"type", "tool_use"},
                 {"id", id},
                 {"name", "read_path"},
                 {"input", json::object()}}}});
    cut_event(
        {{"type", "content_block_delta"},
         {"index", index},
         {"delta", {{"type", "input_json_delta"}, {"partial_json", input}}}});
    cut_event({{"type", "content_block_stop"}, {"index", index}});
  }
  cut_event(
      {{"type", "message_delta"}, {"delta", {{"stop_reason", "max_tokens"}}}});
  cut_event({{"type", "message_stop"}});
  CollectToolCalls(cut_calls, cut_result);
  CHECK(cut_result.stop_cause == ResponseStopCause::kLength);
  REQUIRE(cut_result.tool_calls.size() == 1);
  CHECK(cut_result.tool_calls[0].id == "whole");
  REQUIRE(cut_result.replay["content"].size() == 1);
  CHECK(cut_result.replay["content"][0]["id"] == "whole");

  // An error record in place of results is a failed search.
  ChatResult error_result;
  std::map<int, ToolCall> error_calls;
  WireStreamState error_state;
  WireStreamDelta error_delta = DecodeWireStreamEvent(
      WireApi::kAnthropicMessages,
      JsonDump(json{{"type", "content_block_start"},
                    {"index", 0},
                    {"content_block",
                     {{"type", "web_search_tool_result"},
                      {"tool_use_id", "srvtoolu_2"},
                      {"content",
                       {{"type", "web_search_tool_result_error"},
                        {"error_code", "unavailable"}}}}}}),
      error_result, error_calls, error_state);
  REQUIRE(error_delta.hosted_tool.has_value());
  CHECK(error_delta.hosted_tool->phase == HostedToolPhase::kFailed);
  CHECK(HostedToolJson(*error_delta.hosted_tool).contains("source_count") ==
        false);
}

// A tool the provider runs, defined in `hosted_tools`, is sent as written and
// kept for replay; its streamed input is never a call to run here.
TEST_CASE(TestWireHostedToolDefinitions) {
  Api api(RuntimeConfig{});
  api.model = "hosted-test";
  const json code = {{"type", "code_execution_20250825"},
                     {"name", "code_execution"}};
  api.hosted_tools = json::array({code});
  json messages = json::array({{{"role", "user"}, {"content", "compute"}}});
  json schemas = json::array({FunctionSchema("read_path")});
  for (WireApi wire : {WireApi::kResponses, WireApi::kAnthropicMessages,
                       WireApi::kChatCompletions}) {
    api.wire_api = wire;
    json body = api.BuildRequestBody(messages, schemas, "session");
    REQUIRE(body["tools"].is_array());
    CHECK(body["tools"].back() == code);
    // The cached encoding follows a change of definitions, too.
    CHECK(api.ChatPayload(messages, schemas, "session") == JsonDump(body));
    api.hosted_tools = json::array();
    CHECK(api.ChatPayload(messages, schemas, "session") ==
          JsonDump(api.BuildRequestBody(messages, schemas, "session")));
    api.hosted_tools = json::array({code});
    // A request offering no tools of its own (a title) carries none.
    CHECK(!api.BuildRequestBody(messages, json::array(), "session")
               .contains("tools"));
    // One named like an agent's own tool takes its place.
    api.hosted_tools =
        json::array({{{"type", "web_fetch_20250910"}, {"name", "read_path"}}});
    json replaced = api.BuildRequestBody(messages, schemas, "session");
    CHECK(replaced["tools"].size() == 1);
    CHECK(replaced["tools"][0] == api.hosted_tools[0]);
    api.hosted_tools = json::array({code});
  }

  ChatResult result;
  std::map<int, ToolCall> calls;
  WireStreamState state;
  std::vector<std::string> steps;
  auto event = [&](const json& value) {
    WireStreamDelta delta = DecodeWireStreamEvent(
        WireApi::kAnthropicMessages, JsonDump(value), result, calls, state);
    if (!delta.hosted_tool) return;
    json payload = HostedToolJson(*delta.hosted_tool);
    steps.push_back(payload["tool"].get<std::string>() + " " +
                    payload["phase"].get<std::string>());
  };
  event({{"type", "content_block_start"},
         {"index", 0},
         {"content_block",
          {{"type", "server_tool_use"},
           {"id", "srvtoolu_1"},
           {"name", "code_execution"},
           {"input", json::object()}}}});
  event({{"type", "content_block_delta"},
         {"index", 0},
         {"delta",
          {{"type", "input_json_delta"}, {"partial_json", "{\"code\":"}}}});
  event(
      {{"type", "content_block_delta"},
       {"index", 0},
       {"delta",
        {{"type", "input_json_delta"}, {"partial_json", "\"print(6*7)\"}"}}}});
  event({{"type", "content_block_stop"}, {"index", 0}});
  event({{"type", "content_block_start"},
         {"index", 1},
         {"content_block",
          {{"type", "code_execution_tool_result"},
           {"tool_use_id", "srvtoolu_1"},
           {"content",
            {{"type", "code_execution_result"}, {"stdout", "42\n"}}}}}});
  event({{"type", "content_block_stop"}, {"index", 1}});
  event({{"type", "message_stop"}});
  const std::vector<std::string> expected = {"code_execution started",
                                             "code_execution completed"};
  CHECK(steps == expected);
  CollectToolCalls(calls, result);
  CHECK(result.tool_calls.empty());
  CHECK(result.nameless_tool_calls == 0);
  CHECK(result.replay["content"][0]["input"]["code"] == "print(6*7)");
  // Searches stay out: the answer carries what they found.
  CHECK(ReplayHoldsHostedTool(result.replay));
  CHECK(!ReplayHoldsHostedTool(
      {{"wire_api", "responses"},
       {"items",
        json::array({{{"type", "web_search_call"}}, {{"type", "message"}}})}}));
  CHECK(ReplayHoldsHostedTool(
      {{"wire_api", "responses"},
       {"items", json::array({{{"type", "code_interpreter_call"}}})}}));

  ChatResult responses;
  std::map<int, ToolCall> responses_calls;
  WireStreamState responses_state;
  WireStreamDelta added = DecodeWireStreamEvent(
      WireApi::kResponses,
      JsonDump(
          json{{"type", "response.output_item.added"},
               {"output_index", 0},
               {"item", {{"type", "code_interpreter_call"}, {"id", "ci_1"}}}}),
      responses, responses_calls, responses_state);
  REQUIRE(added.hosted_tool.has_value());
  CHECK(added.hosted_tool->tool == "code_interpreter");
  CHECK(added.hosted_tool->phase == HostedToolPhase::kStarted);
}

// Usage and citation payloads are provider-controlled, and under
// -fno-exceptions an operator[] chain through a scalar aborts the process.
TEST_CASE(TestWireStreamMalformedValues) {
  ChatResult responses_result;
  std::map<int, ToolCall> responses_calls;
  WireStreamState responses_state;
  auto responses_event = [&](const json& value) {
    DecodeWireStreamEvent(WireApi::kResponses, JsonDump(value),
                          responses_result, responses_calls, responses_state);
  };
  responses_event(
      {{"type", "response.output_item.done"},
       {"output_index", 0},
       {"item", {{"type", "web_search_call"}, {"id", "search-1"}}}});
  responses_event({{"type", "response.completed"},
                   {"response",
                    {{"status", "completed"},
                     {"usage",
                      {{"input_tokens", 3},
                       {"server_tool_use_details", "not-an-object"}}}}}});
  CHECK(responses_result
            .usage["server_tool_use_details"]["web_search_requests"] == 1);
  CHECK(responses_result.usage["input_tokens"] == 3);

  // A scalar usage object is replaced wholesale rather than indexed into.
  ChatResult scalar_result;
  std::map<int, ToolCall> scalar_calls;
  WireStreamState scalar_state;
  auto scalar_event = [&](const json& value) {
    DecodeWireStreamEvent(WireApi::kResponses, JsonDump(value), scalar_result,
                          scalar_calls, scalar_state);
  };
  scalar_event({{"type", "response.output_item.done"},
                {"output_index", 0},
                {"item", {{"type", "web_search_call"}, {"id", "search-1"}}}});
  scalar_event({{"type", "response.completed"},
                {"response", {{"status", "completed"}, {"usage", "none"}}}});
  CHECK(scalar_result.usage["server_tool_use_details"]["web_search_requests"] ==
        1);

  ChatResult anthropic_result;
  std::map<int, ToolCall> anthropic_calls;
  WireStreamState anthropic_state;
  std::string anthropic_answer;
  auto anthropic_event = [&](const json& value) {
    anthropic_answer += DecodeWireStreamEvent(WireApi::kAnthropicMessages,
                                              JsonDump(value), anthropic_result,
                                              anthropic_calls, anthropic_state)
                            .content;
  };
  anthropic_event(
      {{"type", "message_start"},
       {"message",
        {{"usage",
          {{"input_tokens", 5}, {"server_tool_use", "not-an-object"}}}}}});
  anthropic_event({{"type", "content_block_start"},
                   {"index", 0},
                   {"content_block",
                    {{"type", "server_tool_use"}, {"name", "web_search"}}}});
  anthropic_event(
      {{"type", "content_block_start"},
       {"index", 1},
       {"content_block",
        {{"type", "text"}, {"text", ""}, {"citations", "not-an-array"}}}});
  // A wrong-typed citations field is left alone; a scalar citation is dropped.
  anthropic_event({{"type", "content_block_delta"},
                   {"index", 1},
                   {"delta",
                    {{"type", "citations_delta"},
                     {"citation",
                      {{"type", "web_search_result_location"},
                       {"url", "https://example.test/cpp"},
                       {"cited_text", "source"}}}}}});
  anthropic_event(
      {{"type", "content_block_delta"},
       {"index", 1},
       {"delta", {{"type", "citations_delta"}, {"citation", "scalar"}}}});
  anthropic_event({{"type", "content_block_delta"},
                   {"index", 1},
                   {"delta", {{"type", "text_delta"}, {"text", "answer"}}}});
  anthropic_event({{"type", "message_stop"}});
  CHECK(anthropic_answer == "answer");
  CHECK(anthropic_result.usage["server_tool_use"]["web_search_requests"] == 1);
  CHECK(anthropic_result.usage["input_tokens"] == 5);
  CHECK(anthropic_result.annotations.size() == 1);
  const json* content = JsonArray(anthropic_result.replay, "content");
  CHECK(content != nullptr && content->size() == 2);
  if (content && content->size() == 2) {
    CHECK((*content)[1]["citations"] == "not-an-array");
  }

  // A citations field the provider left absent still collects normally.
  ChatResult fresh_result;
  std::map<int, ToolCall> fresh_calls;
  WireStreamState fresh_state;
  auto fresh_event = [&](const json& value) {
    DecodeWireStreamEvent(WireApi::kAnthropicMessages, JsonDump(value),
                          fresh_result, fresh_calls, fresh_state);
  };
  fresh_event({{"type", "content_block_start"},
               {"index", 0},
               {"content_block", {{"type", "text"}, {"text", ""}}}});
  fresh_event(
      {{"type", "content_block_delta"},
       {"index", 0},
       {"delta",
        {{"type", "citations_delta"},
         {"citation",
          {{"url", "https://example.test/cpp"}, {"cited_text", "source"}}}}}});
  fresh_event({{"type", "message_stop"}});
  const json* fresh_content = JsonArray(fresh_result.replay, "content");
  CHECK(fresh_content != nullptr && fresh_content->size() == 1);
  if (fresh_content && !fresh_content->empty()) {
    CHECK((*fresh_content)[0]["citations"].size() == 1);
  }
}

TEST_CASE(TestWireCacheParity) {
  Api switched(RuntimeConfig{});
  switched.model = "cache-test";
  json messages = json::array({{{"role", "system"}, {"content", "base"}},
                               {{"role", "user"}, {"content", "question"}},
                               {{"role", "assistant"}, {"content", "answer"}},
                               {{"role", "user"}, {"content", "follow-up"}}});
  json schemas = json::array({FunctionSchema("read_path")});
  // Cache reuse must preserve exact bytes through role merging, edits,
  // shrinking history, tool changes, and switches between wire dialects.
  for (WireApi wire : {WireApi::kResponses, WireApi::kAnthropicMessages,
                       WireApi::kChatCompletions}) {
    switched.wire_api = wire;
    json history = messages;
    history[3][kReadRangeField] = {"README.md", 1, 10};
    json tools = schemas;
    std::string session = "session";
    auto parity = [&] {
      CHECK(switched.ChatPayload(history, tools, session) ==
            JsonDump(switched.BuildRequestBody(history, tools, session)));
      CHECK(
          switched.ChatPayload(history, tools, session).find(kReadRangeField) ==
          std::string::npos);
    };
    parity();
    parity();
    history.push_back({{"role", "tool"},
                       {"tool_call_id", "call-2"},
                       {"content", "second output"}});
    parity();
    history.push_back({{"role", "user"}, {"content", "same role group"}});
    parity();
    history[0]["content"] = "updated system";
    history[1]["content"] = "changed before the cached tail";
    parity();
    tools[0]["function"]["description"] = "new description";
    parity();
    history.erase(history.begin() + 3, history.end());
    parity();
    switched.capabilities.parallel_tools = false;
    parity();
    switched.capabilities.parallel_tools = true;
    switched.features.Add(Feature::kHostedSearch);
    parity();
    switched.config.web_search_backend = "off";
    parity();
    switched.config.web_search_backend = "auto";
    switched.features.Remove(Feature::kHostedSearch);
    history[2][kWireReplayField] = {
        {"wire_api", "responses"},
        {"items", json::array({{{"type", "reasoning"},
                                {"encrypted_content", "changed replay"}}})}};
    parity();
    history.push_back(nullptr);
    parity();
    history = json::array();
    parity();
    history.push_back({{"role", "user"}, {"content", "héllo \"quoted\"\n\t"}});
    parity();
    history.insert(history.begin(),
                   {{"role", "user"}, {"content", "prepended"}});
    parity();
    history.back()["content"] = "rewritten tail";
    parity();
    session = "another-session";
    parity();
  }
}

bool Lacks(const json& body, const char* text) {
  return body.dump().find(text) == std::string::npos;
}

TEST_CASE(TestWireHarnessNotes) {
  json history = json::array({{{"role", "system"}, {"content", "base"}},
                              {{"role", "user"}, {"content", "question"}},
                              {{"role", "assistant"}, {"content", "answer"}}});
  json noted = history;
  noted.push_back({{"role", "system"}, {"content", "background finished"}});
  json schemas = json::array({FunctionSchema("read_path")});
  auto encode = [&](WireApi wire, const json& messages) {
    return EncodeWireRequest(
        wire, WireRequest{
                  .model = "m", .messages = messages, .tool_schemas = schemas});
  };

  // The cached prefix on Anthropic is tools, system, then messages: a note
  // added later must leave the first two and the earlier messages alone.
  json plain = encode(WireApi::kAnthropicMessages, history);
  json with_note = encode(WireApi::kAnthropicMessages, noted);
  CHECK(with_note["system"] == plain["system"]);
  CHECK(with_note["system"][0]["text"] == "base");
  CHECK(with_note["tools"] == plain["tools"]);
  CHECK(with_note["messages"].size() == 3);
  CHECK(with_note["messages"][0] == plain["messages"][0]);
  CHECK(with_note["messages"][1] == plain["messages"][1]);
  CHECK(with_note["messages"][2]["role"] == "user");
  CHECK(with_note["messages"][2]["content"][0]["text"] ==
        "[harness note, not a user message] background finished");

  // Next to a user message the note joins it, so roles still alternate.
  json after_tool = history;
  after_tool.push_back(
      {{"role", "tool"}, {"tool_call_id", "call-1"}, {"content", "output"}});
  after_tool.push_back({{"role", "system"}, {"content", "note"}});
  json merged = encode(WireApi::kAnthropicMessages, after_tool)["messages"];
  CHECK(merged.size() == 3);
  CHECK(merged[2]["content"].size() == 2);
  CHECK(merged[2]["content"][0]["type"] == "tool_result");
  CHECK(merged[2]["content"][1]["type"] == "text");

  // Leading system and developer messages still make the system prompt.
  json leading = json::array({{{"role", "system"}, {"content", "one"}},
                              {{"role", "developer"}, {"content", "two"}},
                              {{"role", "user"}, {"content", "hi"}}});
  CHECK(encode(WireApi::kAnthropicMessages, leading)["system"][0]["text"] ==
        "one\n\ntwo");

  // The other wires take a system message anywhere, so the note stays one.
  CHECK(encode(WireApi::kChatCompletions, noted)["messages"][3]["role"] ==
        "system");
  CHECK(encode(WireApi::kResponses, noted)["input"][3]["role"] == "system");

  // The memoized encoder agrees byte for byte, and notices a message that
  // stops being leading.
  Api api(RuntimeConfig{});
  api.model = "m";
  api.wire_api = WireApi::kAnthropicMessages;
  for (const json& messages : {history, noted, history, noted}) {
    CHECK(api.ChatPayload(messages, schemas, "s") ==
          JsonDump(api.BuildRequestBody(messages, schemas, "s")));
  }
  json reordered = json::array({{{"role", "user"}, {"content", "first"}},
                                {{"role", "system"}, {"content", "late"}}});
  json leading_again = json::array({{{"role", "system"}, {"content", "late"}},
                                    {{"role", "user"}, {"content", "first"}}});
  for (const json& messages : {leading_again, reordered, leading_again}) {
    CHECK(api.ChatPayload(messages, schemas, "s") ==
          JsonDump(api.BuildRequestBody(messages, schemas, "s")));
  }
}

TEST_CASE(TestWireCacheBreakpoint) {
  json history = json::array({{{"role", "system"}, {"content", "base"}},
                              {{"role", "user"}, {"content", "question"}},
                              {{"role", "assistant"}, {"content", "answer"}}});
  json tailed = history;
  tailed.back()[kCacheBreakpointField] = true;
  tailed.push_back({{"role", "user"}, {"content", "volatile context"}});
  auto encode = [&](WireApi wire, bool cache_control = false) {
    return EncodeWireRequest(
        wire, WireRequest{.model = "m",
                          .messages = tailed,
                          .tool_schemas = json::array(),
                          .prompt_cache_control = cache_control});
  };

  json anthropic = encode(WireApi::kAnthropicMessages);
  CHECK(anthropic["messages"][1]["content"][0]["cache_control"]["type"] ==
        "ephemeral");
  CHECK(!anthropic["messages"][0]["content"][0].contains("cache_control"));
  CHECK(!anthropic["messages"][2]["content"][0].contains("cache_control"));
  CHECK(Lacks(anthropic, kCacheBreakpointField));

  json chat = encode(WireApi::kChatCompletions, true);
  CHECK(chat["messages"][2]["content"][0]["text"] == "answer");
  CHECK(chat["messages"][2]["content"][0]["cache_control"]["type"] ==
        "ephemeral");
  CHECK(chat["messages"][3]["content"] == "volatile context");
  // An endpoint that does not declare the field never sees it.
  json plain_chat = encode(WireApi::kChatCompletions);
  CHECK(plain_chat["messages"][2]["content"] == "answer");
  CHECK(Lacks(plain_chat, kCacheBreakpointField));
  CHECK(Lacks(encode(WireApi::kResponses), kCacheBreakpointField));

  // A thinking block cannot carry one.
  json thinking = tailed;
  thinking[2][kWireReplayField] = {
      {"wire_api", "anthropic_messages"},
      {"content",
       json::array(
           {{{"type", "thinking"}, {"thinking", "t"}, {"signature", "s"}}})}};
  WireRequest request{
      .model = "m", .messages = thinking, .tool_schemas = json::array()};
  CHECK(!EncodeWireRequest(WireApi::kAnthropicMessages,
                           request)["messages"][1]["content"][0]
             .contains("cache_control"));

  // The memoized encoder writes the same bytes.
  Api api(RuntimeConfig{});
  api.model = "m";
  api.features.Add(Feature::kPromptCacheControl);
  for (WireApi wire :
       {WireApi::kAnthropicMessages, WireApi::kChatCompletions}) {
    api.wire_api = wire;
    for (const json& messages : {history, tailed, history}) {
      CHECK(api.ChatPayload(messages, json::array(), "s") ==
            JsonDump(api.BuildRequestBody(messages, json::array(), "s")));
    }
  }
}

TEST_CASE(TestWireSideRequestKnobs) {
  json messages = json::array({{{"role", "user"}, {"content", "hi"}}});
  json schemas = json::array({FunctionSchema("read_path")});
  auto encode = [&](WireApi wire, bool forbid) {
    return EncodeWireRequest(wire, WireRequest{.model = "m",
                                               .messages = messages,
                                               .tool_schemas = schemas,
                                               .forbid_tool_calls = forbid});
  };
  // Tools stay offered. Anthropic keeps its default choice, which would
  // otherwise drop the cached messages.
  for (WireApi wire : {WireApi::kChatCompletions, WireApi::kResponses}) {
    CHECK(encode(wire, true)["tool_choice"] == "none");
    CHECK(encode(wire, true)["tools"].size() == 1);
    CHECK(!encode(wire, false).contains("tool_choice"));
  }
  CHECK(!encode(WireApi::kAnthropicMessages, true).contains("tool_choice"));
  CHECK(encode(WireApi::kAnthropicMessages, true)["tools"].size() == 1);

  const json no_tools = json::array();
  WireRequest searching{.model = "m",
                        .messages = messages,
                        .tool_schemas = no_tools,
                        .native_web_search = true};
  json tools =
      EncodeWireRequest(WireApi::kAnthropicMessages, searching)["tools"];
  CHECK(tools.size() == 1);
  CHECK(tools.back()["type"] == "web_search_20250305");
  CHECK(tools.back()["max_uses"] == WebSearchMaxUses());
  // A defined tool does not ride along on a search.
  searching.hosted_tools = json::array({{{"type", "code_execution"}}});
  CHECK(EncodeWireRequest(WireApi::kResponses, searching)["tools"] ==
        json::array({{{"type", "web_search"}}}));

  Api api(RuntimeConfig{});
  api.model = "m";
  api.max_output_tokens = 64;
  api.wire_api = WireApi::kChatCompletions;
  CHECK(api.BuildRequestBody(messages, json::array())["max_tokens"] == 64);
  api.wire_api = WireApi::kAnthropicMessages;
  CHECK(api.BuildRequestBody(messages, json::array())["max_tokens"] == 64);
  // The Messages wire requires a cap: unset, it is the most the model writes,
  // and a fixed one only where nothing states that.
  api.max_output_tokens = 0;
  CHECK(api.BuildRequestBody(messages, json::array())["max_tokens"] == 8192);
  api.capabilities.SetModelFeatures({{"max_output_tokens", 64000}});
  CHECK(api.BuildRequestBody(messages, json::array())["max_tokens"] == 64000);
  api.wire_api = WireApi::kChatCompletions;
  CHECK(!api.BuildRequestBody(messages, json::array()).contains("max_tokens"));
}

// A request over the cap is refused before anything is sent.
TEST_CASE(TestWireOversizedRequestIsRefused) {
  Api api{RuntimeConfig{}};
  api.model = "m";
  UseEndpoint(api, "http://127.0.0.1:1/v1");
  const json messages = json::array(
      {{{"role", "user"}, {"content", std::string(kRequestBytes, 'x')}}});
  const ChatResult result = api.Chat(messages, json::array());
  CHECK(result.error.find("exceeds") != std::string::npos);
  CHECK(result.http_status == 0);
}

}  // namespace uagent

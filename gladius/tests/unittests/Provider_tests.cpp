#include "agent/CredentialStore.h"
#include "agent/providers/AnthropicProvider.h"
#include "agent/providers/ModelDiscovery.h"
#include "agent/providers/FallbackProvider.h"
#include "agent/providers/OpenAiProvider.h"
#include "agent/providers/ProviderError.h"
#include "agent/providers/ProviderProfile.h"

#include <gtest/gtest.h>
#include <chrono>
#include <queue>
#include <utility>
#include <vector>

namespace gladius::agent::tests
{
    namespace
    {
        class MockHttpTransport final : public IHttpTransport
        {
          public:
            std::vector<std::pair<std::string, std::string>> sseEvents;
            std::queue<HttpResponse> getResponses;
            HttpResponse nextResponse{200, "{}", "", false};
            HttpRequest lastRequest;
            std::vector<HttpRequest> getRequests;
            bool asyncGetCalled = false;

            HttpResponse getJson(HttpRequest const & request,
                                 io::CancellationToken const & /*cancellation*/) override
            {
                lastRequest = request;
                getRequests.push_back(request);
                if (!getResponses.empty())
                {
                    HttpResponse response = std::move(getResponses.front());
                    getResponses.pop();
                    return response;
                }
                return nextResponse;
            }

            coro::task<HttpResponse> getJsonAsync(
              HttpRequest const & request,
              io::CancellationToken const & /*cancellation*/) override
            {
                lastRequest = request;
                getRequests.push_back(request);
                asyncGetCalled = true;
                if (!getResponses.empty())
                {
                    HttpResponse response = std::move(getResponses.front());
                    getResponses.pop();
                    co_return response;
                }
                co_return nextResponse;
            }

            HttpResponse postJson(HttpRequest const & request,
                                  io::CancellationToken const & /*cancellation*/) override
            {
                lastRequest = request;
                return nextResponse;
            }

            HttpResponse postSse(HttpRequest const & request,
                                 SseEventCallback onEvent,
                                 io::CancellationToken const & /*cancellation*/) override
            {
                lastRequest = request;
                for (auto const & [ev, data] : sseEvents)
                {
                    onEvent(ev, data);
                }
                return nextResponse;
            }
        };

        /// @brief Provider stub that answers from a script and counts its calls
        class ScriptedProvider final : public IAiProvider
        {
          public:
            std::queue<CompletionResponse> responses;
            std::size_t calls = 0;

            std::string name() const override
            {
                return "scripted";
            }

            coro::task<CompletionResponse>
            complete(CompletionRequest const &,
                     TextDeltaCallback,
                     io::CancellationToken const &) override
            {
                ++calls;
                if (responses.empty())
                {
                    co_return CompletionResponse{
                      {}, {}, "", false, "HTTP 503: no answer",
                      classifyHttpError(503, "no answer", false)};
                }
                auto resp = std::move(responses.front());
                responses.pop();
                co_return resp;
            }
        };
    } // namespace

    TEST(SseStreamParser, Feed_ChunkedEvents_ParsesEventAndData)
    {
        // Arrange
        std::vector<std::pair<std::string, std::string>> received;
        SseStreamParser parser([&](std::string const & ev, std::string const & data) {
            received.emplace_back(ev, data);
        });

        // Act
        parser.feed("event: content_block_delta\ndata: {\"a\":");
        parser.feed("1}\n\n: keepalive\n\ndata: [DONE]\n\n");
        parser.finish();

        // Assert
        ASSERT_EQ(received.size(), 2u);
        EXPECT_EQ(received[0].first, "content_block_delta");
        EXPECT_EQ(received[0].second, "{\"a\":1}");
        EXPECT_EQ(received[1].first, "");
        EXPECT_EQ(received[1].second, "[DONE]");
    }

    TEST(OpenAiProvider, Complete_StreamingToolCallAndText_AssemblesResponse)
    {
        // Arrange
        auto mock = std::make_shared<MockHttpTransport>();
        mock->sseEvents = {
            {"", R"({"choices":[{"delta":{"content":"Hello "}}]})"},
            {"", R"({"choices":[{"delta":{"content":"world"}}]})"},
            {"", R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_1","function":{"name":"get_bbox","arguments":"{\"id\":"}}]}}]})"},
            {"", R"({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"7}"}}]},"finish_reason":"tool_calls"}]})"},
            {"", "[DONE]"}
        };

        ProviderConfig cfg;
        cfg.model = "gpt-test";
        cfg.apiKey = "sk-test";
        cfg.stream = true;
        OpenAiProvider provider(cfg, mock);

        CompletionRequest req;
        req.systemPrompt = "You are a designer.";
        req.messages.push_back(Message{MessageRole::User, {TextContent{"Inspect"}}});

        std::string streamed;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(
          provider.complete(req, [&](std::string const & d) { streamed += d; }, cancel));

        // Assert
        EXPECT_TRUE(res.success);
        EXPECT_EQ(res.text, "Hello world");
        EXPECT_EQ(streamed, "Hello world");
        EXPECT_EQ(res.stopReason, "tool_calls");
        ASSERT_EQ(res.toolCalls.size(), 1u);
        EXPECT_EQ(res.toolCalls[0].id, "call_1");
        EXPECT_EQ(res.toolCalls[0].name, "get_bbox");
        EXPECT_EQ(res.toolCalls[0].arguments.value("id", 0), 7);
    }

    TEST(AnthropicProvider, Complete_StreamingTextAndToolUse_AssemblesResponse)
    {
        // Arrange
        auto mock = std::make_shared<MockHttpTransport>();
        mock->sseEvents = {
            {"content_block_start", R"({"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}})"},
            {"content_block_delta", R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Thinking..."}})"},
            {"content_block_start", R"({"type":"content_block_start","index":1,"content_block":{"type":"tool_use","id":"toolu_1","name":"validate_model"}})"},
            {"content_block_delta", R"({"type":"content_block_delta","index":1,"delta":{"type":"input_json_delta","partial_json":"{\"strict\":true}"}})"},
            {"message_delta", R"({"type":"message_delta","delta":{"stop_reason":"tool_use"}})"}
        };

        ProviderConfig cfg;
        cfg.model = "claude-test";
        cfg.apiKey = "ant-test";
        cfg.stream = true;
        AnthropicProvider provider(cfg, mock);

        CompletionRequest req;
        req.systemPrompt = "System prompt";
        req.messages.push_back(Message{MessageRole::User, {TextContent{"Validate"}}});

        std::string streamed;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(
          provider.complete(req, [&](std::string const & d) { streamed += d; }, cancel));

        // Assert
        EXPECT_TRUE(res.success);
        EXPECT_EQ(res.text, "Thinking...");
        EXPECT_EQ(streamed, "Thinking...");
        EXPECT_EQ(res.stopReason, "tool_use");
        ASSERT_EQ(res.toolCalls.size(), 1u);
        EXPECT_EQ(res.toolCalls[0].id, "toolu_1");
        EXPECT_EQ(res.toolCalls[0].name, "validate_model");
        EXPECT_TRUE(res.toolCalls[0].arguments.value("strict", false));
    }

    TEST(AnthropicProvider, BuildPayload_WithTools_AnnotatesOnlyLastToolWithCacheControl)
    {
        // Arrange
        AnthropicProvider provider({"", "", "claude-test"}, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        request.systemPrompt = "stable instructions";
        request.tools = {
            tools::ToolDefinition{"create_function", "Create", nlohmann::json{{"type", "object"}}},
            tools::ToolDefinition{"capture_viewport", "Capture", nlohmann::json{{"type", "object"}}},
        };

        // Act
        auto const payload = provider.buildPayload(request);

        // Assert: one breakpoint caches system prompt plus all tool schemas
        EXPECT_EQ(payload["tools"].size(), 2u);
        EXPECT_FALSE(payload["tools"][0].contains("cache_control"));
        ASSERT_TRUE(payload["tools"][1].contains("cache_control"));
        EXPECT_EQ(payload["tools"][1]["cache_control"]["type"], "ephemeral");
    }

    TEST(AnthropicProvider, BuildPayload_ConversationEndBreakpoint_MarksHistoryNotLiveBlock)
    {
        // Arrange: the request tail is regenerated live state, so a breakpoint there is a cache
        // write every turn that is never read back.
        ProviderConfig cfg;
        cfg.model = "claude-test";
        cfg.cacheBreakpoints = CacheBreakpointPlacement::ConversationEnd;
        AnthropicProvider provider(cfg, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        request.tools = {
          tools::ToolDefinition{"create_function", "Create", nlohmann::json{{"type", "object"}}},
        };
        request.messages.push_back(Message{MessageRole::User, {TextContent{"Design a lamp"}}});
        request.messages.push_back(Message{MessageRole::Assistant, {TextContent{"Built it"}}});
        request.conversationMessages = 2;
        request.messages.push_back(Message{MessageRole::User, {TextContent{"CURRENT STATE..."}}});

        // Act
        auto const payload = provider.buildPayload(request);

        // Assert
        ASSERT_EQ(payload["messages"].size(), 3u);
        EXPECT_TRUE(payload["messages"][1]["content"].back().contains("cache_control"));
        EXPECT_FALSE(payload["messages"][0]["content"].back().contains("cache_control"));
        EXPECT_FALSE(payload["messages"][2]["content"].back().contains("cache_control"));
        // The tool breakpoint stays, so system prompt plus schemas remain cached as well.
        EXPECT_TRUE(payload["tools"][0].contains("cache_control"));
    }

    TEST(AnthropicProvider, BuildPayload_ConversationEndWithoutHistory_SkipsMessageBreakpoint)
    {
        // Arrange
        ProviderConfig cfg;
        cfg.model = "claude-test";
        cfg.cacheBreakpoints = CacheBreakpointPlacement::ConversationEnd;
        AnthropicProvider provider(cfg, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        request.messages.push_back(Message{MessageRole::User, {TextContent{"CURRENT STATE..."}}});
        request.conversationMessages = 0;

        // Act
        auto const payload = provider.buildPayload(request);

        // Assert: marking the volatile block would cost a cache write for nothing
        ASSERT_EQ(payload["messages"].size(), 1u);
        EXPECT_FALSE(payload["messages"][0]["content"].back().contains("cache_control"));
    }

    TEST(AnthropicProvider, BuildPayload_CacheAllStillMarksNewestBlock)
    {
        // Arrange: the explicit "all" mode keeps its old behaviour for comparison runs
        ProviderConfig cfg;
        cfg.model = "claude-test";
        cfg.cacheBreakpoints = CacheBreakpointPlacement::CacheAll;
        AnthropicProvider provider(cfg, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        request.messages.push_back(Message{MessageRole::User, {TextContent{"Design a lamp"}}});
        request.conversationMessages = 1;
        request.messages.push_back(Message{MessageRole::User, {TextContent{"CURRENT STATE..."}}});

        // Act
        auto const payload = provider.buildPayload(request);

        // Assert
        EXPECT_TRUE(payload["messages"][1]["content"].back().contains("cache_control"));
        EXPECT_FALSE(payload["messages"][0]["content"].back().contains("cache_control"));
    }

    TEST(AnthropicProvider, BuildPayload_ConversationEndSkipsSystemRoleMessages)
    {
        // Arrange: request indices and payload indices differ once a system message is filtered out
        ProviderConfig cfg;
        cfg.model = "claude-test";
        cfg.cacheBreakpoints = CacheBreakpointPlacement::ConversationEnd;
        AnthropicProvider provider(cfg, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        request.messages.push_back(Message{MessageRole::System, {TextContent{"stale system msg"}}});
        request.messages.push_back(Message{MessageRole::User, {TextContent{"Design a lamp"}}});
        request.conversationMessages = 2;
        request.messages.push_back(Message{MessageRole::User, {TextContent{"CURRENT STATE..."}}});

        // Act
        auto const payload = provider.buildPayload(request);

        // Assert
        ASSERT_EQ(payload["messages"].size(), 2u);
        EXPECT_TRUE(payload["messages"][0]["content"].back().contains("cache_control"));
        EXPECT_FALSE(payload["messages"][1]["content"].back().contains("cache_control"));
    }

    TEST(AnthropicProvider, BuildPayload_WithThinkingBudget_AnthropicThinkingBlock)
    {
        // Arrange
        AnthropicProvider provider({"", "", "claude-test", 4096, 1024},
                                   std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert: reasoning is capped, not left to the model
        EXPECT_EQ(payload["thinking"]["type"], "enabled");
        EXPECT_EQ(payload["thinking"]["budget_tokens"], 1024);
    }

    TEST(AnthropicProvider, BuildPayload_BudgetNotBelowMaxTokens_OmitsThinkingBlock)
    {
        // Arrange: a budget that leaves no room for the visible reply is a configuration mistake
        AnthropicProvider noBudget({"", "", "claude-test"}, std::make_shared<MockHttpTransport>());
        AnthropicProvider oversized({"", "", "claude-test", 1024, 1024},
                                    std::make_shared<MockHttpTransport>());

        // Act
        auto const unset = noBudget.buildPayload(CompletionRequest{});
        auto const clamped = oversized.buildPayload(CompletionRequest{});

        // Assert: silently clamping the oversized budget would change behaviour invisibly
        EXPECT_FALSE(unset.contains("thinking"));
        EXPECT_FALSE(clamped.contains("thinking"));
    }

    TEST(AnthropicProvider, BuildPayload_WithEffortAndNoBudget_DerivesThinkingBlock)
    {
        // Arrange: effort only, the slider at 0, so the provider has to translate the effort
        AnthropicProvider low({"", "", "claude-test", 8192, 0, ReasoningEffort::Low},
                              std::make_shared<MockHttpTransport>());
        AnthropicProvider autoEffort({"", "", "claude-test", 8192, 0},
                                     std::make_shared<MockHttpTransport>());

        // Act
        auto const lowPayload = low.buildPayload(CompletionRequest{});
        auto const autoPayload = autoEffort.buildPayload(CompletionRequest{});

        // Assert: a word becomes a budget, `Auto` keeps the legacy no-thinking behaviour
        EXPECT_EQ(lowPayload["thinking"]["budget_tokens"], 1024);
        EXPECT_FALSE(autoPayload.contains("thinking"));
    }

    TEST(AnthropicProvider, BuildPayload_EffortNone_OmitsThinkingBlock)
    {
        // Arrange: a budget plus an explicit "off" effort - the effort is what the user chose last
        AnthropicProvider provider({"", "", "claude-test", 8192, 0, ReasoningEffort::None},
                                   std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_FALSE(payload.contains("thinking"));
    }

    TEST(AnthropicProvider, BuildPayload_ExplicitBudgetWinsOverEffort)
    {
        // Arrange
        AnthropicProvider provider({"", "", "claude-test", 8192, 512, ReasoningEffort::High},
                                   std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert: the numeric cap is an explicit user setting and overrides the effort mapping
        EXPECT_EQ(payload["thinking"]["budget_tokens"], 512);
    }

    TEST(AnthropicProvider, BuildPayload_EffortMax_CappedBelowMaxTokens)
    {
        // Arrange
        AnthropicProvider provider({"", "", "claude-test", 2048, 0, ReasoningEffort::Max},
                                   std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert: Anthropic requires the budget to be strictly below `max_tokens`
        EXPECT_EQ(payload["thinking"]["budget_tokens"], 2047);
    }

    TEST(ReasoningEffort, RoundTrip_KnownValuesAndXhighAlias)
    {
        // Act / Assert: the wire vocabulary is what gateways accept
        EXPECT_STREQ(toString(ReasoningEffort::None), "none");
        EXPECT_STREQ(toString(ReasoningEffort::Low), "low");
        EXPECT_STREQ(toString(ReasoningEffort::Medium), "medium");
        EXPECT_STREQ(toString(ReasoningEffort::High), "high");
        EXPECT_STREQ(toString(ReasoningEffort::Max), "max");
        EXPECT_STREQ(toString(ReasoningEffort::Auto), "");

        EXPECT_EQ(reasoningEffortFromString("none"), ReasoningEffort::None);
        EXPECT_EQ(reasoningEffortFromString("high"), ReasoningEffort::High);
        EXPECT_EQ(reasoningEffortFromString("xhigh"), ReasoningEffort::Max);
        EXPECT_EQ(reasoningEffortFromString(""), ReasoningEffort::Auto);
        EXPECT_EQ(reasoningEffortFromString("nonsense"), ReasoningEffort::Auto);
    }

    TEST(ModelMetadata, SupportedReasoningEfforts_JsonRoundTripAndUnknownAllowsAll)
    {
        // Arrange
        ModelMetadata meta;
        meta.id = "strata/gyro-gyro-m";
        meta.supportedReasoningEfforts = {ReasoningEffort::None, ReasoningEffort::Low, ReasoningEffort::Medium, ReasoningEffort::High};

        // Act
        auto const roundTripped = ModelMetadata::fromJson(meta.toJson());
        ModelMetadata unknown;
        unknown.id = "local-model";

        // Assert
        ASSERT_EQ(roundTripped.supportedReasoningEfforts.size(), 4u);
        EXPECT_TRUE(roundTripped.supportsReasoningEffort(ReasoningEffort::Medium));
        EXPECT_FALSE(roundTripped.supportsReasoningEffort(ReasoningEffort::Max));
        EXPECT_TRUE(roundTripped.supportsReasoningEffort(ReasoningEffort::Auto));
        // Silence from the endpoint is not evidence of rejection
        EXPECT_TRUE(unknown.supportsReasoningEffort(ReasoningEffort::Max));
    }

    TEST(ModelMetadata, ModelSupportsVision_UnknownCapabilityFailsClosedAndOverrideTakesPrecedence)
    {
        // Arrange
        ProviderProfile profile{
          "local", "Local", ApiType::OpenAiCompatible, "http://localhost:11434/v1", {"text-model"}};
        ModelMetadata unknown;
        unknown.id = "text-model";
        profile.modelMetadata["text-model"] = unknown;

        // Unknown and absent metadata both disable image inputs by default.
        EXPECT_FALSE(modelSupportsVision(profile, "unlisted-model"));
        EXPECT_FALSE(modelSupportsVision(profile, "text-model"));

        // A known negative disables images; a positive legacy value stays compatible.
        profile.modelMetadata["text-model"].visionKnown = true;
        profile.modelMetadata["text-model"].supportsVision = false;
        EXPECT_FALSE(modelSupportsVision(profile, "text-model"));
        profile.modelMetadata["text-model"].supportsVision = true;
        EXPECT_TRUE(modelSupportsVision(profile, "text-model"));

        // A manual choice takes precedence over endpoint metadata.
        profile.modelMetadata["text-model"].visionKnown = true;
        profile.modelMetadata["text-model"].supportsVision = false;
        profile.modelMetadata["text-model"].visionOverride = true;
        EXPECT_TRUE(modelSupportsVision(profile, "text-model"));
        profile.modelMetadata["text-model"].visionOverride = false;
        EXPECT_FALSE(modelSupportsVision(profile, "text-model"));
    }

    TEST(ModelMetadata, VisionOverride_JsonRoundTripAndDiscoveryMergePreserveUserChoice)
    {
        ModelMetadata current;
        current.id = "model";
        current.visionOverride = true;
        auto const roundTripped = ModelMetadata::fromJson(current.toJson());

        ModelMetadata discovered;
        discovered.id = "model";
        discovered.visionKnown = true;
        discovered.supportsVision = false;
        auto const merged = mergeDiscoveredModelMetadata(roundTripped, discovered);

        EXPECT_TRUE(roundTripped.visionOverride.has_value());
        EXPECT_TRUE(*roundTripped.visionOverride);
        EXPECT_TRUE(merged.visionOverride.has_value());
        EXPECT_TRUE(*merged.visionOverride);
        EXPECT_TRUE(merged.visionKnown);
        EXPECT_FALSE(merged.supportsVision);
    }

    TEST(ModelDiscovery, FetchModels_EndpointAdvertisesReasoningEfforts_ParsedFromEntry)
    {
        // Arrange
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          200,
          R"({"data":[{"id":"strata/gyro-gyro-m","supportsReasoningEffort":["none","low","medium","high"]},
                     {"id":"plain-model"}]})",
          "",
          false};
        ProviderProfile prof{"local", "Local", ApiType::OpenAiCompatible, "http://localhost:11434/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, "", mock, cancel, false);

        // Assert
        ASSERT_TRUE(res.success);
        ASSERT_EQ(res.metadata.size(), 2u);
        ASSERT_EQ(res.metadata[0].supportedReasoningEfforts.size(), 4u);
        EXPECT_TRUE(res.metadata[0].supportsReasoningEffort(ReasoningEffort::High));
        EXPECT_FALSE(res.metadata[0].supportsReasoningEffort(ReasoningEffort::Max));
        EXPECT_TRUE(res.metadata[1].supportedReasoningEfforts.empty());
    }

    TEST(OpenAiProvider, BuildPayload_WithEffort_SendsReasoningEffort)
    {
        // Arrange
        OpenAiProvider autoProvider({"", "", "gpt-test"}, std::make_shared<MockHttpTransport>());
        OpenAiProvider maxProvider({"", "", "gpt-test", 4096, 0, ReasoningEffort::Max},
                                   std::make_shared<MockHttpTransport>());

        // Act
        auto const autoPayload = autoProvider.buildPayload(CompletionRequest{});
        auto const maxPayload = maxProvider.buildPayload(CompletionRequest{});

        // Assert: `Auto` must not be sent, or servers without the field would reject the request
        EXPECT_FALSE(autoPayload.contains("reasoning_effort"));
        EXPECT_EQ(maxPayload["reasoning_effort"], "max");
    }

    TEST(OpenAiProvider, BuildPayload_WithTools_LeavesThemUntouched)
    {
        // Arrange
        OpenAiProvider provider({"", "", "gpt-test"}, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        request.tools = {
            tools::ToolDefinition{"create_function", "Create", nlohmann::json{{"type", "object"}}},
        };

        // Act
        auto const payload = provider.buildPayload(request);

        // Assert: cache_control is an Anthropic-only convention
        EXPECT_EQ(payload["tools"].dump().find("cache_control"), std::string::npos);
    }

    TEST(OpenAiProvider, BuildPayload_OpenRouterWithSessionId_IncludesSessionId)
    {
        // Arrange: OpenRouter uses the key for sticky provider routing, which keeps the KV cache
        ProviderConfig cfg;
        cfg.endpoint = "https://openrouter.ai/api/v1";
        cfg.model = "openai/gpt-test";
        cfg.sessionId = "design-session-42";
        OpenAiProvider provider(cfg, std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_EQ(payload.value("session_id", ""), "design-session-42");
    }

    TEST(OpenAiProvider, BuildPayload_NonOpenRouterEndpoint_OmitsSessionId)
    {
        // Arrange: the field is OpenRouter-specific
        ProviderConfig cfg;
        cfg.endpoint = "https://api.openai.com/v1";
        cfg.model = "gpt-test";
        cfg.sessionId = "design-session-42";
        OpenAiProvider provider(cfg, std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_FALSE(payload.contains("session_id"));
    }

    TEST(OpenAiProvider, BuildPayload_OpenRouterWithoutSessionId_OmitsSessionId)
    {
        // Arrange: no key configured means OpenRouter keeps its own hash-based routing
        ProviderConfig cfg;
        cfg.endpoint = "https://openrouter.ai/api/v1";
        cfg.model = "openai/gpt-test";
        OpenAiProvider provider(cfg, std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_FALSE(payload.contains("session_id"));
    }

    TEST(OpenAiProvider, BuildPayload_SubQModel_UsesFixedTemperature)
    {
        // Arrange: SubQ Chat Completions rejects every temperature except 1
        ProviderConfig cfg;
        cfg.endpoint = "https://api.subq.ai/v1";
        cfg.model = "subq-savant-1.5";
        cfg.temperature = 0.2;
        OpenAiProvider provider(cfg, std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_DOUBLE_EQ(payload.value("temperature", 0.0), 1.0);
    }

    TEST(OpenAiProvider, BuildPayload_VendorPrefixedSubQModel_UsesFixedTemperature)
    {
        // Arrange: the OpenRouter listing prefixes the vendor and appends a context suffix
        ProviderConfig cfg;
        cfg.endpoint = "https://openrouter.ai/api/v1";
        cfg.model = "anthropic/subquadratic/subq-savant-1.5[1m]";
        cfg.temperature = 0.2;
        OpenAiProvider provider(cfg, std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_DOUBLE_EQ(payload.value("temperature", 0.0), 1.0);
    }

    TEST(OpenAiProvider, BuildPayload_OtherModel_KeepsConfiguredTemperature)
    {
        // Arrange
        ProviderConfig cfg;
        cfg.endpoint = "https://api.openai.com/v1";
        cfg.model = "gpt-test";
        cfg.temperature = 0.2;
        OpenAiProvider provider(cfg, std::make_shared<MockHttpTransport>());

        // Act
        auto const payload = provider.buildPayload(CompletionRequest{});

        // Assert
        EXPECT_DOUBLE_EQ(payload.value("temperature", 0.0), 0.2);
    }

    TEST(OpenAiProvider, BuildPayload_WithJpegImage_IncludesJpegDataUrl)
    {
        OpenAiProvider provider({"", "", "gpt-test"}, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        Message msg;
        msg.role = MessageRole::User;
        msg.parts.emplace_back(TextContent{"Describe this part"});
        msg.parts.emplace_back(
          ImageContent{{std::byte{0xff}, std::byte{0xd8}, std::byte{0xff}}, "image/jpeg"});
        request.messages.push_back(std::move(msg));

        auto const payload = provider.buildPayload(request);

        ASSERT_EQ(payload["messages"].size(), 1u);
        auto const & content = payload["messages"][0]["content"];
        ASSERT_TRUE(content.is_array());
        ASSERT_EQ(content.size(), 2u);
        EXPECT_EQ(content[1]["type"], "image_url");
        std::string const url = content[1]["image_url"]["url"].get<std::string>();
        EXPECT_EQ(url.rfind("data:image/jpeg;base64,", 0), 0u);
    }

    TEST(AnthropicProvider, BuildPayload_WithJpegImage_IncludesJpegMediaType)
    {
        AnthropicProvider provider({"", "", "claude-test"}, std::make_shared<MockHttpTransport>());
        CompletionRequest request;
        Message msg;
        msg.role = MessageRole::User;
        msg.parts.emplace_back(TextContent{"Describe this part"});
        msg.parts.emplace_back(
          ImageContent{{std::byte{0xff}, std::byte{0xd8}, std::byte{0xff}}, "image/jpeg"});
        request.messages.push_back(std::move(msg));

        auto const payload = provider.buildPayload(request);

        ASSERT_EQ(payload["messages"].size(), 1u);
        auto const & content = payload["messages"][0]["content"];
        ASSERT_TRUE(content.is_array());
        ASSERT_EQ(content.size(), 2u);
        EXPECT_EQ(content[1]["type"], "image");
        EXPECT_EQ(content[1]["source"]["type"], "base64");
        EXPECT_EQ(content[1]["source"]["media_type"], "image/jpeg");
        EXPECT_FALSE(content[1]["source"]["data"].get<std::string>().empty());
    }

    TEST(ModelDiscovery, FetchModels_OpenRouterWithoutApiKey_ReturnsOnlyFreeModels)
    {
        // Arrange
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          200,
          R"({"data":[
                {"id":"openai/gpt-4o","pricing":{"prompt":"0.000005","completion":"0.000015"}},
                {"id":"meta-llama/llama-3.3-70b-instruct:free","pricing":{"prompt":"0","completion":"0"}},
                {"id":"google/gemma-3-27b-it:free","pricing":{"prompt":"0","completion":"0"}}
              ]})",
          "",
          false};

        ProviderProfile prof{
          "or", "OpenRouter", ApiType::OpenAiCompatible, "https://openrouter.ai/api/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert
        EXPECT_TRUE(res.success);
        ASSERT_EQ(res.models.size(), 2u);
        EXPECT_EQ(res.models[0], "meta-llama/llama-3.3-70b-instruct:free");
        EXPECT_EQ(res.models[1], "google/gemma-3-27b-it:free");
    }

    TEST(ModelDiscovery, FetchModelsAsync_OpenRouterWithoutApiKey_ReturnsOnlyFreeModels)
    {
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          200,
          R"({"data":[
                {"id":"openai/gpt-4o","pricing":{"prompt":"0.000005","completion":"0.000015"}},
                {"id":"meta-llama/llama-3.3-70b-instruct:free","pricing":{"prompt":"0","completion":"0"}}
              ]})",
          "",
          false};
        ProviderProfile profile{
          "or", "OpenRouter", ApiType::OpenAiCompatible, "https://openrouter.ai/api/v1", {}};
        io::CancellationToken cancel;

        auto const result =
          coro::sync_wait(ModelDiscovery::fetchModelsAsync(profile, {}, mock, cancel));

        EXPECT_TRUE(mock.asyncGetCalled);
        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.models.size(), 1u);
        EXPECT_EQ(result.models.front(), "meta-llama/llama-3.3-70b-instruct:free");
    }

    TEST(ModelDiscovery, FetchModels_OpenRouterWithApiKeyAndFreeOnly_ExcludesPaidModelsAndParsesMetadata)
    {
        // Arrange
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{200,
                                         R"({"data":[
                {"id":"openai/gpt-4o","context_length":128000,
                 "top_provider":{"max_completion_tokens":16384},
                 "architecture":{"input_modalities":["text","image"]},
                 "pricing":{"prompt":"0.0000025","completion":"0.00001"}},
                {"id":"google/gemma-3-27b-it:free","context_length":96000,
                 "architecture":{"input_modalities":["text","image"]},
                 "pricing":{"prompt":"0","completion":"0"}}
              ]})",
                                         "",
                                         false};

        ProviderProfile prof{
          "or", "OpenRouter", ApiType::OpenAiCompatible, "https://openrouter.ai/api/v1", {}};
        io::CancellationToken cancel;

        // Act: the credential is an argument, not part of the settings object
        auto const freeRes = ModelDiscovery::fetchModels(prof, "sk-or-test", mock, cancel, true);
        auto const allRes = ModelDiscovery::fetchModels(prof, "sk-or-test", mock, cancel, false);

        // Assert
        ASSERT_TRUE(freeRes.success);
        ASSERT_EQ(freeRes.models.size(), 1u);
        EXPECT_EQ(freeRes.models[0], "google/gemma-3-27b-it:free");
        EXPECT_TRUE(freeRes.metadata[0].isFree);
        EXPECT_TRUE(freeRes.metadata[0].supportsVision);
        EXPECT_EQ(freeRes.metadata[0].contextLength, 96000);

        ASSERT_TRUE(allRes.success);
        ASSERT_EQ(allRes.models.size(), 2u);
        EXPECT_NEAR(allRes.metadata[0].promptPricePerMillion, 2.5, 1e-6);
        EXPECT_NEAR(allRes.metadata[0].completionPricePerMillion, 10.0, 1e-6);
        EXPECT_EQ(allRes.metadata[0].maxOutputTokens, 16384);
        EXPECT_TRUE(allRes.metadata[0].supportsVision);
    }

    TEST(ModelDiscovery, FetchModels_NullTypedMetadataFields_AreIgnoredWithoutThrowing)
    {
        // Arrange: OpenRouter publishes null for some top_provider limits and modalities
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{200,
                                         R"({"data":[
                {"id":"openrouter/auto","name":null,"context_length":null,
                 "top_provider":{"max_completion_tokens":null},
                 "architecture":{"modality":null},
                 "pricing":{"prompt":null,"completion":null}}]})",
                                         "",
                                         false};
        ProviderProfile prof{
          "or", "OpenRouter", ApiType::OpenAiCompatible, "https://openrouter.ai/api/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, "sk-or-test", mock, cancel);

        // Assert
        ASSERT_TRUE(res.success);
        ASSERT_EQ(res.models.size(), 1u);
        EXPECT_EQ(res.metadata[0].id, "openrouter/auto");
        EXPECT_EQ(res.metadata[0].name, "openrouter/auto");
        EXPECT_EQ(res.metadata[0].contextLength, 0);
        EXPECT_EQ(res.metadata[0].maxOutputTokens, 0);
        EXPECT_FALSE(res.metadata[0].supportsVision);
        EXPECT_FALSE(res.metadata[0].visionKnown);
        EXPECT_FALSE(res.visionCapabilityWarning.empty());
    }

    TEST(ModelDiscovery, FetchModels_AnthropicProtocolMissingVision_UsesAlternateCatalogAndMapsAlias)
    {
        MockHttpTransport mock;
        mock.getResponses.push(HttpResponse{
          200,
          R"({"data":[{"id":"anthropic/claude-sonnet-5.6[1m]",
                       "display_name":"Claude Sonnet 5.6",
                       "max_input_tokens":1000000,"max_tokens":128000,
                       "capabilities":null}]})",
          "",
          false});
        mock.getResponses.push(HttpResponse{
          200,
          R"({"data":[{"id":"anthropic/claude-sonnet-5.6",
                       "architecture":{"input_modalities":["text","image"]}}]})",
          "",
          false});
        ProviderProfile profile{"anthropic",
                                "Anthropic-compatible",
                                ApiType::Anthropic,
                                "https://provider.example/api/v1",
                                {}};
        io::CancellationToken cancellation;

        auto const result =
          ModelDiscovery::fetchModels(profile, "test-key", mock, cancellation);

        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.models.size(), 1u);
        ASSERT_EQ(result.metadata.size(), 1u);
        EXPECT_EQ(result.models[0], "anthropic/claude-sonnet-5.6[1m]");
        EXPECT_EQ(result.metadata[0].id, result.models[0]);
        EXPECT_EQ(result.metadata[0].name, "Claude Sonnet 5.6");
        EXPECT_EQ(result.metadata[0].contextLength, 1000000);
        EXPECT_EQ(result.metadata[0].maxOutputTokens, 128000);
        EXPECT_TRUE(result.metadata[0].visionKnown);
        EXPECT_TRUE(result.metadata[0].supportsVision);
        ASSERT_EQ(mock.getRequests.size(), 2u);
        EXPECT_EQ(mock.getRequests[0].url,
                  "https://provider.example/api/v1/models?limit=1000");
        EXPECT_EQ(mock.getRequests[1].url, "https://provider.example/api/v1/models");
        EXPECT_TRUE(result.visionCapabilityWarning.empty());
    }

    TEST(ModelDiscovery, FetchModels_OpenAiProtocolMissingVision_UsesAnthropicFallbackForAlias)
    {
        MockHttpTransport mock;
        mock.getResponses.push(HttpResponse{
          200, R"({"data":[{"id":"vendor/model"}]})", "", false});
        mock.getResponses.push(HttpResponse{
          200,
          R"({"data":[{"id":"anthropic/vendor/model[1m]",
                       "architecture":{"input_modalities":["text"]}}]})",
          "",
          false});
        ProviderProfile profile{"custom",
                                "Custom",
                                ApiType::OpenAiCompatible,
                                "https://provider.example/v1",
                                {}};
        io::CancellationToken cancellation;

        auto const result =
          ModelDiscovery::fetchModels(profile, "test-key", mock, cancellation);

        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.metadata.size(), 1u);
        EXPECT_TRUE(result.metadata[0].visionKnown);
        EXPECT_FALSE(result.metadata[0].supportsVision);
        ASSERT_EQ(mock.getRequests.size(), 2u);
        EXPECT_EQ(mock.getRequests[0].url, "https://provider.example/v1/models");
        EXPECT_EQ(mock.getRequests[1].url,
                  "https://provider.example/v1/models?limit=1000");
        EXPECT_TRUE(result.visionCapabilityWarning.empty());
    }

    TEST(ModelDiscovery, FetchModels_ExplicitTextOnlyCapability_DoesNotUseFallback)
    {
        MockHttpTransport mock;
        mock.getResponses.push(HttpResponse{
          200,
          R"({"data":[{"id":"text-model",
                       "architecture":{"input_modalities":["text"]}}]})",
          "",
          false});
        mock.getResponses.push(HttpResponse{
          200,
          R"({"data":[{"id":"text-model",
                       "architecture":{"input_modalities":["text","image"]}}]})",
          "",
          false});
        ProviderProfile profile{"custom",
                                "Custom",
                                ApiType::OpenAiCompatible,
                                "https://provider.example/v1",
                                {}};
        io::CancellationToken cancellation;

        auto const result =
          ModelDiscovery::fetchModels(profile, "test-key", mock, cancellation);

        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.metadata.size(), 1u);
        EXPECT_TRUE(result.metadata[0].visionKnown);
        EXPECT_FALSE(result.metadata[0].supportsVision);
        ASSERT_EQ(mock.getRequests.size(), 1u);
        EXPECT_TRUE(result.visionCapabilityWarning.empty());
    }

    TEST(ModelDiscovery, FetchModels_AlternateProtocolFails_PreservesModelsAndDisablesUnknownVision)
    {
        MockHttpTransport mock;
        mock.getResponses.push(HttpResponse{
          200, R"({"data":[{"id":"model-with-unknown-vision"}]})", "", false});
        mock.getResponses.push(HttpResponse{404, R"({"error":"unsupported protocol"})", "", false});
        ProviderProfile profile{"custom",
                                "Custom",
                                ApiType::OpenAiCompatible,
                                "https://provider.example/v1",
                                {}};
        io::CancellationToken cancellation;

        auto const result =
          ModelDiscovery::fetchModels(profile, "test-key", mock, cancellation);

        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.models.size(), 1u);
        ASSERT_EQ(result.metadata.size(), 1u);
        EXPECT_FALSE(result.metadata[0].visionKnown);
        EXPECT_FALSE(result.metadata[0].supportsVision);
        EXPECT_FALSE(result.visionCapabilityWarning.empty());
        profile.modelMetadata[result.metadata[0].id] = result.metadata[0];
        EXPECT_FALSE(modelSupportsVision(profile, result.metadata[0].id));
    }

    TEST(ModelDiscovery, FetchModels_SubQListingWithoutModalities_UsesKnownVisionCapability)
    {
        // Arrange: SubQ's Models API returns only ids, names and ownership
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          200,
          R"({"object":"list","data":[
                {"id":"subq-savant-1.5","name":"subq-savant-1.5","object":"model","created":0,"owned_by":"subquadratic"},
                {"id":"subq-snap-latest","name":"SubQ Snap Latest","object":"model","created":0,"owned_by":"subquadratic"}
              ]})",
          "",
          false};
        ProviderProfile profile{
          "subq", "SubQ", ApiType::OpenAiCompatible, "https://api.subq.ai/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const result = ModelDiscovery::fetchModels(profile, "sk-test", mock, cancel);

        // Assert: both SubQ families accept image input even though the listing omits modalities
        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.metadata.size(), 2u);
        EXPECT_TRUE(result.metadata[0].visionKnown);
        EXPECT_TRUE(result.metadata[0].supportsVision);
        EXPECT_TRUE(result.metadata[1].visionKnown);
        EXPECT_TRUE(result.metadata[1].supportsVision);
        EXPECT_TRUE(result.visionCapabilityWarning.empty());
        EXPECT_EQ(mock.getRequests.size(), 1u);
    }

    TEST(ModelDiscovery, FetchModels_VendorPrefixedSubQModel_UsesKnownVisionCapability)
    {
        // Arrange: OpenRouter-style prefixed id on an endpoint without modality metadata
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          200,
          R"({"data":[{"id":"anthropic/subquadratic/subq-savant-1.5[1m]"}]})", "", false};
        ProviderProfile profile{
          "proxy", "Proxy", ApiType::OpenAiCompatible, "https://provider.example/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const result = ModelDiscovery::fetchModels(profile, "sk-test", mock, cancel);

        // Assert
        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.metadata.size(), 1u);
        EXPECT_TRUE(result.metadata[0].visionKnown);
        EXPECT_TRUE(result.metadata[0].supportsVision);
        EXPECT_TRUE(result.visionCapabilityWarning.empty());
    }

    TEST(ModelDiscovery, FetchModelsAsync_UnknownVision_UsesAlternateProtocol)
    {
        MockHttpTransport mock;
        mock.getResponses.push(
          HttpResponse{200, R"({"data":[{"id":"model"}]})", "", false});
        mock.getResponses.push(HttpResponse{
          200,
          R"({"data":[{"id":"model","architecture":{"input_modalities":["image"]}}]})",
          "",
          false});
        ProviderProfile profile{"custom",
                                "Custom",
                                ApiType::OpenAiCompatible,
                                "https://provider.example/v1",
                                {}};
        io::CancellationToken cancellation;

        auto const result =
          coro::sync_wait(ModelDiscovery::fetchModelsAsync(profile, "test-key", mock, cancellation));

        EXPECT_TRUE(mock.asyncGetCalled);
        ASSERT_TRUE(result.success);
        ASSERT_EQ(result.metadata.size(), 1u);
        EXPECT_TRUE(result.metadata[0].visionKnown);
        EXPECT_TRUE(result.metadata[0].supportsVision);
        EXPECT_EQ(mock.getRequests.size(), 2u);
    }

    TEST(ModelDiscovery, FetchModels_EndpointRejected401_CarriesFriendlyError)
    {
        // Arrange
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          401, R"({"error":{"message":"No valid provider available for the requested model"}})", "", false};

        ProviderProfile prof{
          "or", "OpenRouter", ApiType::OpenAiCompatible, "https://openrouter.ai/api/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert: the raw body stays for diagnostics, the user gets an actionable line
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.errorInfo.kind, ProviderErrorKind::MissingApiKey);
        EXPECT_NE(res.errorInfo.message.find("API key"), std::string::npos);
        EXPECT_TRUE(res.errorInfo.isSettingsFixable());
    }

    TEST(ModelDiscovery, FetchModels_EmptyEndpoint_ReportsNotConfigured)
    {
        // Arrange
        MockHttpTransport mock;
        ProviderProfile prof{"p", "Local", ApiType::OpenAiCompatible, "", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.errorInfo.kind, ProviderErrorKind::NotConfigured);
    }

    TEST(ModelDiscovery, FetchModels_LocalAnthropicWithoutKey_QueriesV1ModelsEndpoint)
    {
        // Arrange
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{
          200, R"({"data":[{"id":"gyro-gyro-m"}]})", "", false};
        ProviderProfile prof{"strata", "Strata", ApiType::Anthropic, "http://127.0.0.1:47831/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert
        ASSERT_TRUE(res.success);
        ASSERT_EQ(res.models.size(), 1u);
        EXPECT_EQ(res.models[0], "gyro-gyro-m");
        EXPECT_EQ(res.metadata[0].isFree, true);
        ASSERT_FALSE(mock.getRequests.empty());
        EXPECT_EQ(mock.getRequests.front().url, "http://127.0.0.1:47831/v1/models?limit=1000");
    }

    TEST(ModelDiscovery, FetchModels_AnthropicMessagesEndpoint_RediscoversOnRoot)
    {
        // Arrange
        MockHttpTransport mock;
        mock.nextResponse = HttpResponse{200, R"({"data":[{"id":"m"}]})", "", false};
        ProviderProfile prof{"strata", "Strata", ApiType::Anthropic, "http://127.0.0.1:47831/v1/messages", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert
        ASSERT_TRUE(res.success);
        ASSERT_FALSE(mock.getRequests.empty());
        EXPECT_EQ(mock.getRequests.front().url, "http://127.0.0.1:47831/v1/models?limit=1000");
    }

    TEST(ModelDiscovery, FetchModels_RemoteAnthropicWithoutKey_ReportsMissingApiKey)
    {
        // Arrange
        MockHttpTransport mock;
        ProviderProfile prof{"anthropic", "Anthropic", ApiType::Anthropic, "https://api.anthropic.com/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert
        EXPECT_FALSE(res.success);
        EXPECT_NE(res.error.find("API key"), std::string::npos);
    }

    TEST(OpenAiProvider, Complete_Http401WithoutKey_ClassifiesMissingApiKey)
    {
        // Arrange
        auto mock = std::make_shared<MockHttpTransport>();
        mock->nextResponse = HttpResponse{
          401, R"({"error":{"message":"You didn't provide an API key."}})", "", false};

        ProviderConfig cfg;
        cfg.endpoint = "https://api.openai.com/v1";
        cfg.model = "gpt-test";
        cfg.stream = false;
        OpenAiProvider provider(cfg, mock);

        CompletionRequest req;
        req.messages.push_back(Message{MessageRole::User, {TextContent{"Inspect"}}});
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.errorInfo.kind, ProviderErrorKind::MissingApiKey);
    }

    TEST(FallbackProvider, Complete_NoCandidates_ReportsNotConfigured)
    {
        // Arrange
        FallbackProvider provider({});
        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.errorInfo.kind, ProviderErrorKind::NotConfigured);
    }

    TEST(FallbackProvider, Complete_NetworkErrorThenSuccess_RetriesSameProvider)
    {
        // Arrange
        auto first = std::make_unique<ScriptedProvider>();
        ScriptedProvider * firstSeen = first.get();
        firstSeen->responses.push(
          CompletionResponse{{}, {}, "", false, "HTTP 503: upstream unavailable"});
        firstSeen->responses.push(CompletionResponse{"Answer", {}, "stop", true, ""});
        auto second = std::make_unique<ScriptedProvider>();
        ScriptedProvider * secondSeen = second.get();

        std::vector<FallbackProvider::Candidate> cands;
        cands.push_back({"primary", std::move(first)});
        cands.push_back({"backup", std::move(second)});
        FallbackProvider provider(std::move(cands),
                                  RetryPolicy{3, std::chrono::milliseconds(0)});
        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_TRUE(res.success);
        EXPECT_EQ(res.text, "Answer");
        EXPECT_EQ(firstSeen->calls, 2);
        EXPECT_EQ(secondSeen->calls, 0);
    }

    TEST(FallbackProvider, Complete_NonRetryableError_MovesToNextCandidate)
    {
        // Arrange
        auto first = std::make_unique<ScriptedProvider>();
        ScriptedProvider * firstSeen = first.get();
        firstSeen->responses.push(
          CompletionResponse{{}, {}, "", false, "HTTP 401: Incorrect API key provided"});
        auto second = std::make_unique<ScriptedProvider>();
        ScriptedProvider * secondSeen = second.get();
        secondSeen->responses.push(CompletionResponse{"Saved", {}, "stop", true, ""});

        std::vector<FallbackProvider::Candidate> cands;
        cands.push_back({"primary", std::move(first)});
        cands.push_back({"backup", std::move(second)});
        FallbackProvider provider(std::move(cands),
                                  RetryPolicy{3, std::chrono::milliseconds(0)});
        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_TRUE(res.success);
        EXPECT_EQ(res.text, "Saved");
        EXPECT_EQ(firstSeen->calls, 1);
        EXPECT_EQ(secondSeen->calls, 1);
    }

    TEST(FallbackProvider, Complete_RetriesExhausted_ReportsEveryCandidateWithAttempts)
    {
        // Arrange
        auto first = std::make_unique<ScriptedProvider>();
        ScriptedProvider * firstSeen = first.get();
        auto second = std::make_unique<ScriptedProvider>();
        ScriptedProvider * secondSeen = second.get();

        std::vector<FallbackProvider::Candidate> cands;
        cands.push_back({"primary", std::move(first)});
        cands.push_back({"backup", std::move(second)});
        FallbackProvider provider(std::move(cands),
                                  RetryPolicy{2, std::chrono::milliseconds(0)});
        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_FALSE(res.success);
        EXPECT_EQ(firstSeen->calls, 2);
        EXPECT_EQ(secondSeen->calls, 2);
        EXPECT_NE(res.error.find("primary: HTTP 503: no answer (after 2 attempts)"),
                  std::string::npos);
        EXPECT_NE(res.error.find("backup: HTTP 503: no answer (after 2 attempts)"),
                  std::string::npos);
        EXPECT_EQ(res.errorInfo.kind, ProviderErrorKind::Network);
    }

    TEST(FallbackProvider, Complete_RetryDisabled_MakesOneAttemptPerCandidate)
    {
        // Arrange
        auto first = std::make_unique<ScriptedProvider>();
        ScriptedProvider * firstSeen = first.get();
        auto second = std::make_unique<ScriptedProvider>();
        ScriptedProvider * secondSeen = second.get();

        std::vector<FallbackProvider::Candidate> cands;
        cands.push_back({"primary", std::move(first)});
        cands.push_back({"backup", std::move(second)});
        FallbackProvider provider(std::move(cands),
                                  RetryPolicy{1, std::chrono::milliseconds(0)});
        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_FALSE(res.success);
        EXPECT_EQ(firstSeen->calls, 1);
        EXPECT_EQ(secondSeen->calls, 1);
        EXPECT_EQ(res.error.find("attempts"), std::string::npos);
    }

    TEST(FallbackProvider, Complete_RetryNotice_ReportsAttemptAndProvider)
    {
        // Arrange
        auto first = std::make_unique<ScriptedProvider>();
        std::vector<RetryNotice> notices;
        std::vector<FallbackProvider::Candidate> cands;
        cands.push_back({"primary", std::move(first)});
        FallbackProvider provider(std::move(cands),
                                  RetryPolicy{3, std::chrono::milliseconds(0)},
                                  [&notices](RetryNotice const & notice) {
                                      notices.push_back(notice);
                                  });
        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const res = coro::sync_wait(provider.complete(req, nullptr, cancel));

        // Assert
        EXPECT_FALSE(res.success);
        ASSERT_EQ(notices.size(), 2u);
        EXPECT_EQ(notices[0].providerLabel, "primary");
        EXPECT_EQ(notices[0].attempt, 2u);
        EXPECT_EQ(notices[0].maxAttempts, 3u);
        EXPECT_EQ(notices[0].error.kind, ProviderErrorKind::Network);
        EXPECT_EQ(notices[1].attempt, 3u);
    }

    TEST(RetryPolicy, IsRetryableError_TransientKindsOnly)
    {
        // Assert
        EXPECT_TRUE(isRetryableError(ProviderErrorKind::Network));
        EXPECT_TRUE(isRetryableError(ProviderErrorKind::Timeout));
        EXPECT_TRUE(isRetryableError(ProviderErrorKind::RateLimited));
        EXPECT_FALSE(isRetryableError(ProviderErrorKind::InvalidApiKey));
        EXPECT_FALSE(isRetryableError(ProviderErrorKind::ModelNotFound));
        EXPECT_FALSE(isRetryableError(ProviderErrorKind::ContextLengthExceeded));
        EXPECT_FALSE(isRetryableError(ProviderErrorKind::None));
        EXPECT_FALSE(isRetryableError(ProviderError{}));
        // A gateway failure has to be retryable through the classifier the providers use.
        EXPECT_TRUE(isRetryableError(classifyHttpError(503, "upstream down", false)));
        EXPECT_TRUE(isRetryableError(classifyHttpError(429, "slow down", false)));
        EXPECT_FALSE(isRetryableError(classifyHttpError(401, "bad key", false)));
    }

    TEST(ProviderProfile, IsModelAvailable_LocalAndApiKeyAndFreeOpenRouter_FiltersCorrectly)
    {
        // Arrange
        ProviderProfile local{
          "loc", "Local", ApiType::OpenAiCompatible, "http://localhost:11434/v1", {"qwen2.5"}};
        ProviderProfile remoteNoKey{
          "rem", "Remote", ApiType::OpenAiCompatible, "https://api.openai.com/v1", {"gpt-4o"}};
        ProviderProfile orNoKey{
          "or", "OpenRouter", ApiType::OpenAiCompatible, "https://openrouter.ai/api/v1", {}};

        // Assert
        EXPECT_TRUE(local.isModelAvailable("qwen2.5", false));
        EXPECT_FALSE(remoteNoKey.isModelAvailable("gpt-4o", false));
        EXPECT_TRUE(remoteNoKey.isModelAvailable("gpt-4o", true));
        EXPECT_TRUE(orNoKey.isModelAvailable("google/gemma-3-27b-it:free", false));
        EXPECT_FALSE(orNoKey.isModelAvailable("openai/gpt-4o", false));
    }

    TEST(ProviderProfile, HasModel_ModelRemovedFromProfile_IsFalseDespiteCredential)
    {
        // Arrange
        ProviderProfile local{
          "loc", "Local", ApiType::OpenAiCompatible, "http://localhost:11434/v1", {"qwen2.5"}};

        // Assert: a stale selection naming an unlisted model must not be called even though the
        // endpoint is local and would otherwise be usable.
        EXPECT_TRUE(local.hasModel("qwen2.5"));
        EXPECT_FALSE(local.hasModel("llama3-deleted"));
        EXPECT_FALSE(local.hasModel(""));
    }

    TEST(ProviderProfile, MakeUniqueProfileName_DuplicateExistingName_AppendsNumericSuffix)
    {
        // Arrange
        std::vector<ProviderProfile> const profiles{
          {"p1", "OpenRouter", ApiType::OpenAiCompatible, "", {}},
          {"p2", "OpenRouter 2", ApiType::OpenAiCompatible, "", {}}};

        // Act & Assert
        EXPECT_EQ(makeUniqueProfileName(profiles, "OpenRouter"), "OpenRouter 3");
        EXPECT_EQ(makeUniqueProfileName(profiles, "Anthropic"), "Anthropic");
    }

    TEST(ProviderProfile, MakeUniqueProfileName_OwnNameWhileRenaming_IsKept)
    {
        // Arrange
        std::vector<ProviderProfile> const profiles{
          {"p1", "OpenRouter", ApiType::OpenAiCompatible, "", {}}};

        // Act & Assert: the profile being renamed must not be pushed to "OpenRouter 2".
        EXPECT_EQ(makeUniqueProfileName(profiles, "OpenRouter", "p1"), "OpenRouter");
    }

    TEST(ProviderProfile, MakeUniqueProfileName_EmptyName_FallsBackToProvider)
    {
        // Arrange
        std::vector<ProviderProfile> const profiles{
          {"p1", "Provider", ApiType::OpenAiCompatible, "", {}}};

        // Act & Assert
        EXPECT_EQ(makeUniqueProfileName(profiles, ""), "Provider 2");
    }

    TEST(ProviderProfile, MakeUniqueProfileId_IdTaken_UsesUnderscoreSuffix)
    {
        // Arrange
        std::vector<ProviderProfile> const profiles{
          {"openrouter", "A", ApiType::OpenAiCompatible, "", {}},
          {"openrouter_2", "B", ApiType::OpenAiCompatible, "", {}}};

        // Act & Assert
        EXPECT_EQ(makeUniqueProfileId(profiles, "openrouter"), "openrouter_3");
        EXPECT_EQ(makeUniqueProfileId(profiles, "anthropic"), "anthropic");
    }

    TEST(OsCredentialStore, StoreLoadDelete_RoundTripsSecret)
    {
        // Arrange
        OsCredentialStore store;
        std::string const service = "gladius.unittest";
        std::string const account = "test_openrouter_key";
        std::string const secret = "sk-or-v1-test-secret-12345";

        // Act
        ASSERT_TRUE(store.storeSecret(service, account, secret));
        auto const loaded = store.loadSecret(service, account);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(*loaded, secret);

        // Cleanup & verify delete
        EXPECT_TRUE(store.deleteSecret(service, account));
        EXPECT_FALSE(store.loadSecret(service, account).has_value());
    }
} // namespace gladius::agent::tests

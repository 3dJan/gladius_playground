#include "agent/HistoryCompactor.h"
#include "agent/trace/AgentTrace.h"

#include <algorithm>
#include <gtest/gtest.h>
#include <queue>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent::tests
{
    namespace
    {
        class ScriptCompactorProvider final : public IAiProvider
        {
          public:
            std::queue<CompletionResponse> responses;
            std::vector<CompletionRequest> capturedRequests;

            std::string name() const override
            {
                return "script-compactor";
            }

            coro::task<CompletionResponse>
            complete(CompletionRequest const & request, TextDeltaCallback, io::CancellationToken const &)
                override
            {
                capturedRequests.push_back(request);
                if (responses.empty())
                {
                    co_return CompletionResponse{"fallback answer", {}, "stop", true, ""};
                }
                auto resp = std::move(responses.front());
                responses.pop();
                co_return resp;
            }
        };

        [[nodiscard]] std::string joinUserText(CompletionRequest const & request)
        {
            std::string text;
            for (auto const & message : request.messages)
            {
                for (auto const & part : message.parts)
                {
                    if (auto const * content = std::get_if<TextContent>(&part))
                    {
                        text += content->text;
                        text += "\n";
                    }
                }
            }
            return text;
        }

        [[nodiscard]] std::size_t countImages(CompletionRequest const & request)
        {
            std::size_t count = 0;
            for (auto const & message : request.messages)
            {
                for (auto const & part : message.parts)
                {
                    if (std::holds_alternative<ImageContent>(part))
                    {
                        ++count;
                    }
                }
            }
            return count;
        }

        [[nodiscard]] Message makeTextMessage(MessageRole role, std::string text)
        {
            Message message;
            message.role = role;
            message.parts.push_back(TextContent{std::move(text)});
            return message;
        }
    } // namespace

    TEST(HistoryCompactor, Compact_NormalWindow_ReturnsTrimmedSummary)
    {
        // Arrange
        ScriptCompactorProvider provider;
        provider.responses.push(
          CompletionResponse{"  Decisions: chose 20 mm wall.\nUnfinished: validate vents. \n\n",
                             {},
                             "stop",
                             true,
                             ""});
        HistoryCompactor compactor{provider};
        std::vector<Message> dropped{makeTextMessage(MessageRole::User, "Design a fan grille"),
                                     makeTextMessage(MessageRole::Assistant, "Using 20 mm walls")};

        // Act
        auto const result =
          coro::sync_wait(compactor.compact("", dropped, 8000, false, io::CancellationToken{}));

        // Assert
        EXPECT_TRUE(result.ok);
        EXPECT_EQ(result.summary, "Decisions: chose 20 mm wall.\nUnfinished: validate vents.");
        EXPECT_EQ(result.summarizedMessages, 2u);
        EXPECT_TRUE(result.error.empty());
        ASSERT_EQ(provider.capturedRequests.size(), 1u);
        auto const & request = provider.capturedRequests[0];
        EXPECT_FALSE(request.systemPrompt.empty());
        EXPECT_TRUE(request.tools.empty());
        auto const prompt = joinUserText(request);
        EXPECT_NE(prompt.find("Design a fan grille"), std::string::npos);
        EXPECT_NE(prompt.find("Using 20 mm walls"), std::string::npos);
        EXPECT_NE(prompt.find("at most 8000 characters"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_ProviderFailure_ReturnsNotOk)
    {
        // Arrange
        ScriptCompactorProvider provider;
        provider.responses.push(CompletionResponse{});
        provider.responses.back().success = false;
        provider.responses.back().error = "HTTP 500";
        HistoryCompactor compactor{provider};

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("old summary", {makeTextMessage(MessageRole::User, "hello")},
                            4000, false, io::CancellationToken{}));

        // Assert
        EXPECT_FALSE(result.ok);
        EXPECT_TRUE(result.summary.empty());
        EXPECT_NE(result.error.find("HTTP 500"), std::string::npos);
        EXPECT_EQ(result.summarizedMessages, 1u);
    }

    TEST(HistoryCompactor, Compact_EmptyAnswer_ReturnsNotOk)
    {
        // Arrange
        ScriptCompactorProvider provider;
        provider.responses.push(CompletionResponse{"   \n  ", {}, "stop", true, ""});
        HistoryCompactor compactor{provider};

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {makeTextMessage(MessageRole::User, "hello")},
                            4000, false, io::CancellationToken{}));

        // Assert
        EXPECT_FALSE(result.ok);
        EXPECT_NE(result.error.find("empty"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_EmptyDroppedWindow_ReturnsNotOkWithoutCall)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};

        // Act
        auto const result =
          coro::sync_wait(compactor.compact("", {}, 4000, false, io::CancellationToken{}));

        // Assert
        EXPECT_FALSE(result.ok);
        EXPECT_TRUE(provider.capturedRequests.empty());
    }

    TEST(HistoryCompactor, Compact_WithVision_SendsImagesForDescription)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        Message imageMessage;
        imageMessage.role = MessageRole::Tool;
        imageMessage.parts.push_back(TextContent{"viewport"});
        imageMessage.parts.push_back(ImageContent{std::vector<std::byte>{std::byte{1}}, "image/png"});

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {imageMessage}, 4000, /*supportsVision=*/true, io::CancellationToken{}));

        // Assert
        EXPECT_TRUE(result.ok) << result.error;
        ASSERT_EQ(provider.capturedRequests.size(), 1u);
        EXPECT_EQ(countImages(provider.capturedRequests[0]), 1u);
    }

    TEST(HistoryCompactor, Compact_WithoutVision_ReplacesImagesWithPlaceholders)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        Message imageMessage;
        imageMessage.role = MessageRole::Tool;
        imageMessage.parts.push_back(ImageContent{std::vector<std::byte>(3, std::byte{}), "image/png"});

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {imageMessage}, 4000, /*supportsVision=*/false, io::CancellationToken{}));

        // Assert
        EXPECT_TRUE(result.ok);
        ASSERT_EQ(provider.capturedRequests.size(), 1u);
        EXPECT_EQ(countImages(provider.capturedRequests[0]), 0u);
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_NE(prompt.find("image omitted"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_ToolExchangeAndPreviousSummary_AreRenderedIntoPrompt)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        Message toolCallMessage;
        toolCallMessage.role = MessageRole::Assistant;
        toolCallMessage.parts.push_back(ToolCall{"call-1", "measure_thickness", {{"depth", 2}}});
        Message toolResultMessage;
        toolResultMessage.role = MessageRole::Tool;
        toolResultMessage.parts.push_back(ToolResult{"call-1", {{"minWallMm", 1.8}}});

        // Act
        auto const result = coro::sync_wait(compactor.compact(
          "Previous: requirement is 2 mm walls.",
          {toolCallMessage, toolResultMessage},
          4000,
          false,
          io::CancellationToken{},
          PrivacySettings{},
          PrivacySettings{}));

        // Assert
        EXPECT_TRUE(result.ok);
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_NE(prompt.find("Previous: requirement is 2 mm walls."), std::string::npos);
        EXPECT_NE(prompt.find("measure_thickness"), std::string::npos);
        EXPECT_NE(prompt.find("minWallMm"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_CancelledToken_ReturnsNotOkWithoutCall)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        io::CancellationToken cancellation;
        cancellation.requestCancellation();

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {makeTextMessage(MessageRole::User, "hello")},
                            4000, false, cancellation));

        // Assert
        EXPECT_FALSE(result.ok);
        EXPECT_NE(result.error.find("cancelled"), std::string::npos);
        EXPECT_TRUE(provider.capturedRequests.empty());
    }

    TEST(HistoryCompactor, Compact_OversizeSummary_IsTruncatedToCap)
    {
        // Arrange
        ScriptCompactorProvider provider;
        provider.responses.push(
          CompletionResponse{std::string(200, 'x'), {}, "stop", true, ""});
        HistoryCompactor compactor{provider};

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {makeTextMessage(MessageRole::User, "hello")},
                            50, false, io::CancellationToken{}));

        // Assert
        EXPECT_TRUE(result.ok);
        EXPECT_EQ(result.summary.size(), 50u);
    }

    TEST(HistoryCompactor, Compact_NoVisionImageThenText_KeepsPlaceholderAndFollowingText)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        Message mixed;
        mixed.role = MessageRole::Tool;
        mixed.parts.push_back(ImageContent{std::vector<std::byte>(3, std::byte{}), "image/png"});
        mixed.parts.push_back(TextContent{"measured after the capture"});

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {mixed}, 4000, /*supportsVision=*/false, io::CancellationToken{}));

        // Assert
        EXPECT_TRUE(result.ok);
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_NE(prompt.find("image omitted"), std::string::npos);
        EXPECT_NE(prompt.find("measured after the capture"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_HugeToolResult_IsClipped)
    {
        // Arrange
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        Message huge;
        huge.role = MessageRole::Tool;
        huge.parts.push_back(ToolResult{"c1", std::string(50000, 'x')});

        // Act
        auto const result = coro::sync_wait(
          compactor.compact("", {huge}, 4000, false, io::CancellationToken{}));

        // Assert
        EXPECT_TRUE(result.ok);
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_NE(prompt.find("clipped"), std::string::npos);
        EXPECT_LT(prompt.size(), 10000u);
    }
    TEST(HistoryCompactor, Compact_PrivacyFiltersInitialAndRetryRequests)
    {
        ScriptCompactorProvider provider;
        provider.responses.push(CompletionResponse{});
        provider.responses.back().success = false;
        provider.responses.back().error = "context overflow";
        provider.responses.push(CompletionResponse{"summary", {}, "stop", true, ""});
        HistoryCompactor compactor{provider};
        Message call;
        call.role = MessageRole::Assistant;
        call.parts.push_back(ToolCall{"c1", "get_raw_mesh", {{"mesh", "secret-call"}}});
        Message resultMessage;
        resultMessage.role = MessageRole::Tool;
        resultMessage.parts.push_back(ToolResult{"c1", {{"vertices", "secret-result"}}});
        Message imageMessage;
        imageMessage.role = MessageRole::User;
        imageMessage.parts.push_back(TextContent{"secret-text"});
        imageMessage.parts.push_back(
          ImageContent{std::vector<std::byte>{std::byte{1}}, "image/png"});
        PrivacySettings privacy;
        privacy.allowConversationText = false;
        privacy.allowModelMetadata = false;
        privacy.allowValidationResults = false;
        privacy.allowRawGeometry = false;
        privacy.allowReferenceImages = false;
        privacy.allowViewportImages = false;

        auto const compacted = coro::sync_wait(compactor.compact(
          "secret previous summary",
          {call, resultMessage, imageMessage},
          4000,
          true,
          io::CancellationToken{},
          privacy));

        ASSERT_TRUE(compacted.ok) << compacted.error;
        ASSERT_EQ(provider.capturedRequests.size(), 2u);
        for (auto const & request : provider.capturedRequests)
        {
            EXPECT_EQ(joinUserText(request).find("secret"), std::string::npos);
            EXPECT_EQ(countImages(request), 0u);
        }
    }

    TEST(HistoryCompactor, Compact_RestrictedMetadataHidesToolNamesAndCallIds)
    {
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        Message call;
        call.role = MessageRole::Assistant;
        call.parts.push_back(ToolCall{"secret-call-id", "secret_tool_name", {{"value", 1}}});
        Message resultMessage;
        resultMessage.role = MessageRole::Tool;
        resultMessage.parts.push_back(ToolResult{"secret-call-id", {{"value", 2}}});
        PrivacySettings privacy;
        privacy.allowModelMetadata = false;

        auto const compacted = coro::sync_wait(compactor.compact(
          "", {call, resultMessage}, 4000, false, io::CancellationToken{}, privacy));

        ASSERT_TRUE(compacted.ok) << compacted.error;
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_EQ(prompt.find("secret-call-id"), std::string::npos);
        EXPECT_EQ(prompt.find("secret_tool_name"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_RestrictedMetadataDoesNotReusePreviousSummary)
    {
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        PrivacySettings privacy;
        privacy.allowModelMetadata = false;

        auto const compacted = coro::sync_wait(compactor.compact(
          "secret metadata summary",
          {makeTextMessage(MessageRole::User, "visible text")},
          4000,
          false,
          io::CancellationToken{},
          privacy));

        ASSERT_TRUE(compacted.ok) << compacted.error;
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_EQ(prompt.find("secret metadata summary"), std::string::npos);
        EXPECT_NE(prompt.find("visible text"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_RestrictedRawGeometryDoesNotReusePreviousSummary)
    {
        ScriptCompactorProvider provider;
        HistoryCompactor compactor{provider};
        PrivacySettings privacy;

        auto const compacted = coro::sync_wait(compactor.compact(
          "secret raw-geometry summary",
          {makeTextMessage(MessageRole::User, "visible text")},
          4000,
          false,
          io::CancellationToken{},
          privacy,
          allPrivacyAllowed()));

        ASSERT_TRUE(compacted.ok) << compacted.error;
        auto const prompt = joinUserText(provider.capturedRequests[0]);
        EXPECT_EQ(prompt.find("secret raw-geometry summary"), std::string::npos);
        EXPECT_NE(prompt.find("visible text"), std::string::npos);
    }

    TEST(HistoryCompactor, Compact_TraceRecordsFullRequestAndResponse)
    {
        // Arrange
        ScriptCompactorProvider provider;
        CompletionResponse response{"Decisions: 20 mm wall.", {}, "stop", true, ""};
        response.reasoning = "short summary";
        response.usage = TokenUsage{40, 9, 300, 0};
        provider.responses.push(response);
        HistoryCompactor compactor{provider};
        trace::AgentTraceRecorder recorder;
        std::vector<Message> dropped{makeTextMessage(MessageRole::User, "Design a fan grille"),
                                     makeTextMessage(MessageRole::Assistant, "Using 20 mm walls")};

        // Act
        auto const result = coro::sync_wait(compactor.compact("",
                                                              dropped,
                                                              8000,
                                                              false,
                                                              io::CancellationToken{},
                                                              allPrivacyAllowed(),
                                                              allPrivacyAllowed(),
                                                              &recorder));

        // Assert
        ASSERT_TRUE(result.ok) << result.error;
        auto const & records = recorder.records();
        auto const call = std::find_if(records.begin(), records.end(), [](auto const & record) {
            return record.value("type", std::string{}) == "note"
                   && record.value("kind", std::string{}) == "llm_call";
        });
        ASSERT_NE(call, records.end());
        EXPECT_EQ((*call)["caller"], "history_compactor");
        EXPECT_TRUE((*call)["request"]["systemPrompt"].is_string());
        EXPECT_EQ((*call)["request"]["messages"].size(), 1u);
        EXPECT_EQ((*call)["response"]["text"], "Decisions: 20 mm wall.");
        EXPECT_EQ((*call)["response"]["reasoning"], "short summary");
        EXPECT_EQ((*call)["tokenCost"]["newInputTokens"], 40);
        EXPECT_EQ((*call)["tokenCost"]["cachedInputTokens"], 300);
    }
} // namespace gladius::agent::tests
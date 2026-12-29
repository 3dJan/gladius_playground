#include "agent/VisionJudge.h"
#include "agent/trace/AgentTrace.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace gladius::agent::tests
{
    namespace
    {
        class ScriptVisionProvider final : public IAiProvider
        {
          public:
            std::vector<CompletionRequest> capturedRequests;

            std::string name() const override
            {
                return "script-vision";
            }

            coro::task<CompletionResponse>
            complete(CompletionRequest const & request, TextDeltaCallback, io::CancellationToken const &)
              override
            {
                capturedRequests.push_back(request);
                co_return CompletionResponse{
                  R"({"passes":true,"confidence":1.0,"observed":"ok","issues":[]})",
                  {},
                  "stop",
                  true,
                  ""};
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
                    count += std::holds_alternative<ImageContent>(part) ? 1u : 0u;
                }
            }
            return count;
        }
    } // namespace

    TEST(VisionJudge, PrivacyFiltersTextMetadataReferencesAndViewNames)
    {
        ScriptVisionProvider provider;
        VisionJudge judge{provider};
        std::vector<std::pair<std::string, std::vector<std::byte>>> views{
          {"secret-view", std::vector<std::byte>{std::byte{1}}}};
        std::vector<std::pair<std::string, nlohmann::json>> framing{
          {"secret-view", {{"mmPerPixel", 0.1}}}};
        std::vector<VisionReferenceImage> refs{
          {"secret-caption", std::vector<std::byte>{std::byte{2}}, "image/png"}};
        PrivacySettings privacy;
        privacy.allowConversationText = false;
        privacy.allowModelMetadata = false;
        privacy.allowValidationResults = false;
        privacy.allowReferenceImages = false;
        privacy.allowViewportImages = true;

        auto const verdict = coro::sync_wait(judge.judge("secret-goal",
                                                         "secret-request",
                                                         {"secret-requirement"},
                                                         {"secret-rubric"},
                                                         views,
                                                         framing,
                                                         refs,
                                                         privacy));

        ASSERT_TRUE(verdict.available) << verdict.error;
        ASSERT_EQ(provider.capturedRequests.size(), 1u);
        auto const & request = provider.capturedRequests.front();
        EXPECT_EQ(joinUserText(request).find("secret"), std::string::npos);
        EXPECT_NE(joinUserText(request).find("rendered views"), std::string::npos);
        EXPECT_EQ(joinUserText(request).find("conversation text withheld"), std::string::npos);
        ASSERT_EQ(countImages(request), 1u);
        for (auto const & message : request.messages)
        {
            for (auto const & part : message.parts)
            {
                if (auto const * image = std::get_if<ImageContent>(&part))
                {
                    EXPECT_EQ(image->kind, ImageContentKind::Viewport);
                }
            }
        }
    }

    TEST(VisionJudge, AllowedFramingSurvivesWithoutNamesOrConversationText)
    {
        ScriptVisionProvider provider;
        VisionJudge judge{provider};
        std::vector<std::pair<std::string, std::vector<std::byte>>> views{
          {"secret-view", std::vector<std::byte>{std::byte{1}}}};
        std::vector<std::pair<std::string, nlohmann::json>> framing{
          {"secret-view", {{"mmPerPixel", 0.1}, {"camera", "secret-camera"}}}};
        PrivacySettings privacy;
        privacy.allowConversationText = false;
        privacy.allowModelMetadata = false;
        privacy.allowValidationResults = true;

        auto const verdict = coro::sync_wait(
          judge.judge("secret-goal", "secret-request", {}, {}, views, framing, {}, privacy));

        ASSERT_TRUE(verdict.available) << verdict.error;
        ASSERT_EQ(provider.capturedRequests.size(), 1u);
        auto const text = joinUserText(provider.capturedRequests.front());
        EXPECT_NE(text.find("rendered views"), std::string::npos);
        EXPECT_NE(text.find("mmPerPixel"), std::string::npos);
        EXPECT_EQ(text.find("secret-view"), std::string::npos);
        EXPECT_EQ(text.find("secret-camera"), std::string::npos);
        EXPECT_EQ(text.find("conversation text withheld"), std::string::npos);
    }

    TEST(VisionJudge, NoPermittedRenderedViews_DoesNotCallProvider)
    {
        ScriptVisionProvider provider;
        VisionJudge judge{provider};
        std::vector<std::pair<std::string, std::vector<std::byte>>> views{
          {"front", std::vector<std::byte>{std::byte{1}}}};
        PrivacySettings privacy;
        privacy.allowViewportImages = false;

        auto const verdict = coro::sync_wait(
          judge.judge("goal", "request", {}, {}, views, {}, {}, privacy));

        EXPECT_FALSE(verdict.available);
        EXPECT_NE(verdict.error.find("privacy"), std::string::npos);
        EXPECT_TRUE(provider.capturedRequests.empty());
    }

    TEST(VisionJudge, TraceRecorder_RecordsCompleteRequestAndResponse)
    {
        ScriptVisionProvider provider;
        VisionJudge judge{provider};
        trace::AgentTraceRecorder recorder;
        judge.setTraceRecorder(&recorder);
        std::vector<std::pair<std::string, std::vector<std::byte>>> views{
          {"front", std::vector<std::byte>{std::byte{1}}}};

        auto const verdict = coro::sync_wait(
          judge.judge("goal", "request", {"requirement"}, {"rubric"}, views, {}));

        ASSERT_TRUE(verdict.available) << verdict.error;
        auto const & records = recorder.records();
        ASSERT_EQ(records.size(), 1u);
        EXPECT_EQ(records[0]["type"], "note");
        EXPECT_EQ(records[0]["kind"], "llm_call");
        EXPECT_EQ(records[0]["caller"], "vision_judge");
        EXPECT_TRUE(records[0]["request"]["systemPrompt"].is_string());
        EXPECT_EQ(records[0]["request"]["messages"][0]["parts"][1]["type"], "image");
        EXPECT_EQ(records[0]["response"]["text"],
                  R"({"passes":true,"confidence":1.0,"observed":"ok","issues":[]})");
        EXPECT_TRUE(records[0].contains("tokenCost"));
    }
} // namespace gladius::agent::tests

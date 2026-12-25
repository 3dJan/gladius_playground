#include "agent/AgentLoop.h"
#include "agent/KnowledgeStore.h"
#include "agent/ObservationStallDetector.h"
#include "agent/SkillLoader.h"
#include "design/DesignTools.h"
#include "agent/providers/FallbackProvider.h"
#include "agent/trace/AgentTraceProfile.h"

#include <filesystem>
#include <gtest/gtest.h>
#include <chrono>
#include <cctype>
#include <algorithm>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <variant>

namespace gladius::agent::tests
{
    namespace
    {
        std::string messageText(Message const & message)
        {
            std::string text;
            for (auto const & part : message.parts)
            {
                if (auto const * content = std::get_if<TextContent>(&part))
                {
                    text += content->text;
                }
            }
            return text;
        }

        class ScriptedProvider final : public IAiProvider
        {
          public:
            std::string customName = "scripted";
            std::queue<CompletionResponse> responses;
            std::vector<CompletionRequest> capturedRequests;

            std::string name() const override
            {
                return customName;
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback onDelta,
                                                    io::CancellationToken const & /*cancellation*/) override
            {
                capturedRequests.push_back(request);
                if (responses.empty())
                {
                    co_return CompletionResponse{"Done", {}, "stop", true, ""};
                }
                auto resp = std::move(responses.front());
                responses.pop();
                if (onDelta && !resp.text.empty())
                {
                    onDelta(resp.text);
                }
                co_return resp;
            }
        };
    } // namespace

    TEST(AgentLoop, Run_MultiTurnToolCall_ExecutesAndCompletes)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
            "Finishing now",
            {ToolCall{"c1", "finish_design", nlohmann::json::object()}},
            "tool_calls",
            true,
            ""});

        Conversation conv;
        conv.appendUserText("Design a lamp");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.modelTurns, 1u);
        EXPECT_EQ(res.toolCalls, 1u);
        EXPECT_TRUE(finished);
        auto const events = queue.drain();
        EXPECT_FALSE(events.empty());
    }

    TEST(AgentLoop, Run_ResponseWithReasoning_PublishesReasoningEvent)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);
        ScriptedProvider provider;
        CompletionResponse first{"Done", {}, "stop", true, ""};
        first.reasoning = "hidden thoughts";
        provider.responses.push(std::move(first));

        Conversation conv;
        conv.appendUserText("Design a lamp");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: reasoning reaches the event stream but not the conversation sent back
        EXPECT_TRUE(res.completed);
        bool sawReasoning = false;
        for (auto const & ev : queue.drain())
        {
            if (auto const * reasoning = std::get_if<ReasoningEvent>(&ev))
            {
                sawReasoning = true;
                EXPECT_EQ(reasoning->text, "hidden thoughts");
            }
        }
        EXPECT_TRUE(sawReasoning);
        for (auto const & msg : conv.messages())
        {
            for (auto const & part : msg.parts)
            {
                EXPECT_FALSE(std::holds_alternative<TextContent>(part)
                             && std::get<TextContent>(part).text == "hidden thoughts");
            }
        }
    }

    TEST(AgentLoop, Run_DesignAlreadyComplete_KeepsIteratingFollowUpRequest)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"get_model_summary", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "Looking at the scene.",
          {ToolCall{"c1", "get_model_summary", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});
        provider.responses.push(CompletionResponse{"I will extend the design.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Build a house out of the brick I added");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act: the graph is already Complete when the follow-up prompt arrives
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{.isDesignComplete = []() { return true; }}));

        // Assert: the stale complete state must not cut the run short after the first tool call
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.modelTurns, 2u);
        EXPECT_EQ(res.toolCalls, 1u);
    }

    TEST(AgentLoop, Build_FollowUpRequestInjectsReIterationGuidance)
    {
        // Arrange
        Conversation conv;
        conv.appendUserText("Build a lego house");
        tools::ToolRegistry registry;
        ContextBuilder ctxBuilder;
        DesignContextSnapshot snap;
        snap.isFollowUpRequest = true;
        snap.requirementsSummary = "- req_1 [functional, mandatory] \"Fit a 2x4 brick\"\n";

        // Act
        auto const req = ctxBuilder.build(conv, registry, PrivacySettings{}, snap);

        // Assert: run-volatile guidance travels in the last user message, never in the system
        // prompt, because changing the system block invalidates the provider prompt cache.
        EXPECT_NE(messageText(req.messages.back()).find("FOLLOW-UP REQUEST ON A FINISHED DESIGN"),
                  std::string::npos);
        EXPECT_NE(messageText(req.messages.back()).find("Requirements:"), std::string::npos);
        EXPECT_EQ(req.systemPrompt.find("FOLLOW-UP REQUEST ON A FINISHED DESIGN"), std::string::npos);

        DesignContextSnapshot const plain;
        auto const plainReq = ctxBuilder.build(conv, registry, PrivacySettings{}, plain);
        EXPECT_EQ(messageText(plainReq.messages.back()).find("FOLLOW-UP REQUEST ON A FINISHED DESIGN"),
                  std::string::npos);
    }

    TEST(AgentLoop, Run_PrivacyBlocksViewport_DeniesToolCall)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool captured = false;
        registry.registerSyncTool(
          {"capture_viewport", "Capture", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [&](nlohmann::json const &) {
              captured = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
            "",
            {ToolCall{"c1", "capture_viewport", nlohmann::json::object()}},
            "tool_calls",
            true,
            ""});
        provider.responses.push(CompletionResponse{"Okay, skipped viewport.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Check viewport");
        ContextBuilder ctxBuilder;
        PrivacySettings privacy;
        privacy.allowViewportImages = false;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, privacy);
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_FALSE(captured);
    }

    TEST(AgentLoop, Run_MaxModelTurnsReached_FailsCleanly)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"ping", "Ping", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Turn 1", {ToolCall{"c1", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Turn 2", {ToolCall{"c2", "ping", {}}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Loop");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 2;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act (tool calls keep the loop running until maxModelTurns)
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{.isDesignComplete = []() { return false; }}));

        // Assert
        EXPECT_FALSE(res.completed);
        EXPECT_EQ(res.modelTurns, 2u);
        EXPECT_EQ(res.error, "Maximum model turn limit reached");
    }

    namespace
    {
        class SlowProvider final : public IAiProvider
        {
          public:
            /// @brief When non-zero, emit finish_design instead of ping once this many turns were served
            std::size_t turnsBeforeFinish = 0;

            std::string name() const override
            {
                return "slow";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const &,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                ++turns;
                if (turnsBeforeFinish != 0 && turns >= turnsBeforeFinish)
                {
                    co_return CompletionResponse{"All done",
                                                 {ToolCall{"cf", "finish_design", {}}},
                                                 "tool_calls",
                                                 true,
                                                 ""};
                }
                co_return CompletionResponse{"Working",
                                             {ToolCall{"c1", "ping", {}}},
                                             "tool_calls",
                                             true,
                                             ""};
            }

          private:
            std::size_t turns = 0;
        };
    } // namespace

    TEST(AgentLoop, Run_WallTimeLimitExceeded_FailsCleanly)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"ping", "Ping", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);
        SlowProvider provider;
        Conversation conv;
        conv.appendUserText("Wait forever");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxWallTime = std::chrono::milliseconds(1);
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act (tool calls keep the loop running past the wall-time budget)
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{.isDesignComplete = []() { return false; }}));

        // Assert
        EXPECT_FALSE(res.completed);
        EXPECT_EQ(res.error, "Agent wall-time limit reached");
    }

    TEST(AgentLoop, Run_ZeroWallTime_UnlimitedRunsToCompletion)
    {
        // Arrange (a 0 duration used to mean "already expired")
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"ping", "Ping", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);
        SlowProvider provider;
        provider.turnsBeforeFinish = 3;
        Conversation conv;
        conv.appendUserText("No time limit");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxWallTime = std::chrono::milliseconds(0);
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(finished);
        EXPECT_TRUE(res.error.empty());
    }

    TEST(AgentLoop, Run_ZeroMaxModelTurns_UnlimitedRunsToCompletion)
    {
        // Arrange (a 0 turn limit used to stop the loop immediately)
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"ping", "Ping", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);
        SlowProvider provider;
        provider.turnsBeforeFinish = 70;
        Conversation conv;
        conv.appendUserText("No turn limit");
        ContextBuilder ctxBuilder;
        ContextPolicy contextPolicy;
        contextPolicy.llmCompaction = false;
        ctxBuilder.setContextPolicy(contextPolicy);
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 0;
        // The provider repeats one identical call on purpose: this test measures the turn cap,
        // while repetition-stall detection has its own tests.
        limits.stallRepeatThreshold = 0;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act (more turns than the default 64 turn limit)
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(finished);
        EXPECT_TRUE(res.error.empty());
        EXPECT_GE(res.modelTurns, 70u);
    }

    TEST(AgentLimits, Defaults_AreUnlimited)
    {
        // Arrange & Act
        AgentLimits const limits;

        // Assert (long design runs must not be cut short out of the box)
        EXPECT_EQ(limits.maxModelTurns, 0);
        EXPECT_EQ(limits.maxToolCalls, 0u);
        EXPECT_EQ(limits.maxViewportReviews, 0u);
        EXPECT_EQ(limits.maxWallTime, std::chrono::milliseconds::zero());
    }

    TEST(AgentLimits, InheritUnlimited_UnlimitedRunLiftsEveryNestedCap)
    {
        // Arrange (the user left every dimension unlimited)
        AgentLimits const runLimits;
        AgentLimits nested;
        nested.maxModelTurns = 6;
        nested.maxToolCalls = 24;
        nested.maxWallTime = std::chrono::minutes(2);

        // Act
        inheritUnlimited(nested, runLimits);

        // Assert (no hidden phase cap may park the run)
        EXPECT_EQ(nested.maxModelTurns, 0);
        EXPECT_EQ(nested.maxToolCalls, 0u);
        EXPECT_EQ(nested.maxWallTime, std::chrono::milliseconds::zero());
    }

    TEST(AgentLimits, InheritUnlimited_LimitedRunKeepsNestedBudgets)
    {
        // Arrange (a configured run keeps the phases' fair-share defaults)
        AgentLimits runLimits;
        runLimits.maxModelTurns = 40;
        runLimits.maxToolCalls = 100;
        runLimits.maxWallTime = std::chrono::minutes(15);
        AgentLimits nested;
        nested.maxModelTurns = 6;
        nested.maxToolCalls = 24;
        nested.maxWallTime = std::chrono::minutes(2);

        // Act
        inheritUnlimited(nested, runLimits);

        // Assert
        EXPECT_EQ(nested.maxModelTurns, 6);
        EXPECT_EQ(nested.maxToolCalls, 24u);
        EXPECT_EQ(nested.maxWallTime, std::chrono::minutes(2));
    }

    namespace
    {
        /// @brief Waits for the loop to park on a limit and answers it from another thread
        void resumeWhenParked(AgentRunControl & runControl, bool unlimitedFromNow)
        {
            while (!runControl.isPaused())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            runControl.resume(unlimitedFromNow);
        }

        /// @brief First limit event in the queue, if any
        std::optional<AgentLimitReachedEvent> limitEvent(AgentEventQueue & queue)
        {
            for (auto const & event : queue.drain())
            {
                if (auto const * hit = std::get_if<AgentLimitReachedEvent>(&event))
                {
                    return *hit;
                }
            }
            return std::nullopt;
        }

        void registerPingAndFinish(tools::ToolRegistry & registry, bool & finished)
        {
            registry.registerSyncTool(
              {"ping", "Ping", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
              [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
            registry.registerSyncTool(
              {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
              [&](nlohmann::json const &) {
                  finished = true;
                  return nlohmann::json{{"success", true}};
              });
        }
    } // namespace

    TEST(AgentLoop, Run_ModelTurnLimitWithRunControl_ParksAndContinues)
    {
        // Arrange (a parked limit is a user decision, not a failed provider call)
        tools::ToolRegistry registry;
        bool finished = false;
        registerPingAndFinish(registry, finished);
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Turn 1", {ToolCall{"c1", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Turn 2", {ToolCall{"c2", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Loop");
        ContextBuilder ctxBuilder;
        // Pinned below the default: an autonomous run would nudge past the scripted "Done" reply
        // instead of ending on it, which would park the run on the turn limit a second time.
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 2;
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;

        // Act (helper thread continues the parked run with a fresh segment budget)
        std::thread resumper([&runControl]() { resumeWhenParked(runControl, false); });
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{
   .isDesignComplete = [&]() { return finished; },
   .runControl = &runControl}));
        resumper.join();

        // Assert
        auto const hit = limitEvent(queue);
        ASSERT_TRUE(hit.has_value());
        EXPECT_EQ(hit->kind, AgentLimitKind::ModelTurns);
        EXPECT_EQ(hit->used, 2u);
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(res.error.empty());
        EXPECT_GT(res.modelTurns, static_cast<std::size_t>(limits.maxModelTurns));
    }

    TEST(AgentLoop, Run_ContinueUnlimited_LiftsRemainingLimits)
    {
        // Arrange (needs far more turns than the segment budget to prove the caps are gone)
        tools::ToolRegistry registry;
        bool finished = false;
        registerPingAndFinish(registry, finished);
        tools::ToolExecutor executor(registry);
        SlowProvider provider;
        provider.turnsBeforeFinish = 70;
        Conversation conv;
        conv.appendUserText("Keep going");
        ContextBuilder ctxBuilder;
        ContextPolicy contextPolicy;
        contextPolicy.llmCompaction = false;
        ctxBuilder.setContextPolicy(contextPolicy);
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 3;
        // The provider repeats one identical call on purpose: this test measures the lifted
        // caps, while repetition-stall detection has its own tests.
        limits.stallRepeatThreshold = 0;
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;

        // Act
        std::thread resumper([&runControl]() { resumeWhenParked(runControl, true); });
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{
   .isDesignComplete = [&]() { return finished; },
   .runControl = &runControl}));
        resumper.join();

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(finished);
        EXPECT_TRUE(res.error.empty());
        EXPECT_GE(res.modelTurns, 70u);
    }

    TEST(AgentLoop, Run_CancelledWhileParkedOnLimit_ReportsCancellation)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registerPingAndFinish(registry, finished);
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Turn 1", {ToolCall{"c1", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Turn 2", {ToolCall{"c2", "ping", {}}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Loop");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 2;
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;

        // Act (the user stops the run while it waits for a continue decision)
        std::thread canceller([&runControl, &cancel]() {
            while (!runControl.isPaused())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            cancel.requestCancellation();
            runControl.resume(false);
        });
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
 AgentRunOptions{
   .isDesignComplete = [&]() { return finished; },
   .runControl = &runControl}));
        canceller.join();

        // Assert
        EXPECT_TRUE(res.cancelled);
        EXPECT_FALSE(res.completed);
        EXPECT_EQ(res.error, "Agent run cancelled");
    }

    TEST(AgentLoop, Run_CaptureViewportTool_AttachesImageContentAndStripsBase64)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"capture_viewport", "Capture", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) {
              return nlohmann::json{
                {"success", true},
                {"mimeType", "image/png"},
                {"base64", "iVBORw0KGgo="}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "",
          {ToolCall{"c1", "capture_viewport", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});
        provider.responses.push(CompletionResponse{"Looks good.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Check viewport");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_TRUE(res.completed);
        ASSERT_GE(provider.capturedRequests.size(), 2u);
        auto const & secondMsgs = provider.capturedRequests[1].messages;
        bool sawImage = false;
        bool sawBase64Text = false;
        for (auto const & m : secondMsgs)
        {
            for (auto const & p : m.parts)
            {
                if (std::holds_alternative<ImageContent>(p))
                {
                    sawImage = true;
                }
                if (auto const * tr = std::get_if<ToolResult>(&p))
                {
                    if (tr->value.contains("base64"))
                    {
                        sawBase64Text = true;
                    }
                }
            }
        }
        EXPECT_TRUE(sawImage);
        EXPECT_FALSE(sawBase64Text);
        // The event queue must not keep a second base64 copy of the image either
        bool eventHasBase64 = false;
        for (auto const & ev : queue.drain())
        {
            if (auto const * tc = std::get_if<ToolCallCompletedEvent>(&ev))
            {
                eventHasBase64 = eventHasBase64 || tc->result.contains("base64");
            }
        }
        EXPECT_FALSE(eventHasBase64);
    }

    TEST(FallbackProvider, Complete_WhenPrimaryFails_FallsBackToSecondary)
    {
        // Arrange
        auto primary = std::make_unique<ScriptedProvider>();
        primary->responses.push(CompletionResponse{{}, {}, "", false, "HTTP 429 rate limit"});
        primary->responses.push(CompletionResponse{{}, {}, "", false, "HTTP 429 rate limit"});
        auto secondary = std::make_unique<ScriptedProvider>();
        secondary->responses.push(CompletionResponse{"Recovered via fallback", {}, "stop", true, ""});

        std::vector<FallbackProvider::Candidate> candidates;
        candidates.push_back(FallbackProvider::Candidate{"primary", std::move(primary)});
        candidates.push_back(FallbackProvider::Candidate{"secondary", std::move(secondary)});
        // Two attempts on the primary, no wait: the point here is that the chain still moves on.
        FallbackProvider fallback(std::move(candidates), RetryPolicy{2, std::chrono::milliseconds(0)});

        CompletionRequest req;
        io::CancellationToken cancel;

        // Act
        auto const resp = coro::sync_wait(fallback.complete(req, nullptr, cancel));

        // Assert
        EXPECT_TRUE(resp.success);
        EXPECT_EQ(resp.text, "Recovered via fallback");
    }

    TEST(KnowledgeStore, StoreSearchUpdateDelete_PersistsAndRanksResults)
    {
        // Arrange
        std::filesystem::path const tmpPath =
          std::filesystem::temp_directory_path() / "gladius_test_knowledge.json";
        std::error_code ec;
        std::filesystem::remove(tmpPath, ec);

        KnowledgeStore store(tmpPath);
        auto const k1 = store.store(
          "Gyroid wall thickness",
          "lattices",
          {"gyroid", "fdm", "wall"},
          "Keep gyroid minimum wall >= 1.2mm for 0.4mm nozzle FDM prints.");
        (void) store.store(
          "Gear tooth clearance",
          "mechanical",
          {"gear", "clearance"},
          "Use 0.25mm radial backlash clearance for printed spur gears.");

        // Act
        auto const hits = store.search("gyroid fdm", "", 5);
        ASSERT_FALSE(hits.empty());
        EXPECT_EQ(hits[0].id, k1);

        ASSERT_TRUE(store.update(k1, "", "", {}, "Keep gyroid wall >= 1.4mm for strength."));

        KnowledgeStore reloaded(tmpPath);
        ASSERT_TRUE(reloaded.load());
        auto const reloadedHits = reloaded.search("gyroid", "", 5);

        // Assert
        ASSERT_EQ(reloadedHits.size(), 1u);
        EXPECT_EQ(reloadedHits[0].summary, "Keep gyroid wall >= 1.4mm for strength.");
        EXPECT_TRUE(reloaded.remove(k1));
        std::filesystem::remove(tmpPath, ec);
    }

    TEST(AgentLoop, Run_AutonomousModeHesitatesWithoutTools_NudgesAndCompletes)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{"Should I continue?", {}, "stop", true, ""});
        provider.responses.push(CompletionResponse{
          "Continuing autonomously.",
          {ToolCall{"c1", "finish_design", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        Conversation conv;
        conv.appendUserText("Design a bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{
            .isDesignComplete = [&]() { return finished; },
            .snapshotProvider = []() {
                DesignContextSnapshot snap;
                snap.autonomy = AutonomyLevel::WorkAutonomously;
                return snap;
            }}));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(finished);
        EXPECT_EQ(res.modelTurns, 2u);
        EXPECT_NE(provider.capturedRequests[0].systemPrompt.find("AUTONOMOUS MODE ACTIVE"),
                  std::string::npos);
    }

    TEST(AgentLoop, Run_ContextLengthExceeded_CompactsHistoryAndRetries)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse overflowResp;
        overflowResp.success = false;
        overflowResp.error = "HTTP 400: prompt is too long";
        overflowResp.errorInfo = classifyHttpError(400, "prompt is too long", false, "local");
        provider.responses.push(overflowResp);
        provider.responses.push(CompletionResponse{"Summary.", {}, "stop", true, ""});
        provider.responses.push(CompletionResponse{"Recovered after compaction.", {}, "stop", true, ""});

        Conversation conv;
        for (int i = 0; i < 6; ++i)
        {
            conv.appendUserText("Turn " + std::to_string(i));
            conv.append(Message{MessageRole::Assistant, {TextContent{"Reply " + std::to_string(i)}}});
        }

        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.finalMessage, "Recovered after compaction.");
        ASSERT_EQ(provider.capturedRequests.size(), 3u);
        EXPECT_LT(provider.capturedRequests[2].messages.size(),
                  provider.capturedRequests[0].messages.size());
    }

    TEST(AgentLoop, Run_ContextOverflow_TightensSmallBudgetsWithoutIncreasing)
    {
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse overflowResp;
        overflowResp.success = false;
        overflowResp.error = "HTTP 400: prompt is too long";
        overflowResp.errorInfo = classifyHttpError(400, "prompt is too long", false, "local");
        provider.responses.push(overflowResp);
        provider.responses.push(CompletionResponse{"Recovered.", {}, "stop", true, ""});

        Conversation probeConversation;
        ContextBuilder probe;
        ContextBuildStats fixedStats;
        DesignContextSnapshot snapshot;
        (void) probe.build(probeConversation, registry, PrivacySettings{}, snapshot, &fixedStats);

        ContextPolicy ctxPolicy;
        ctxPolicy.maxHistoryMessages = 8;
        ctxPolicy.pruneChunkMessages = 2;
        ctxPolicy.maxContextTokens = fixedStats.fixedTokens + 64;
        ctxPolicy.maxPayloadBytes = fixedStats.fixedPayloadBytes + 512;
        ctxPolicy.summaryMaxChars = 32;

        ContextBuilder ctxBuilder;
        ctxBuilder.setContextPolicy(ctxPolicy);
        Conversation conv;
        conv.appendUserText(std::string(4000, 'x'));
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        EXPECT_TRUE(res.completed) << res.error;
        ASSERT_EQ(provider.capturedRequests.size(), 2u);
        ASSERT_FALSE(provider.capturedRequests[0].messages.empty());
        ASSERT_FALSE(provider.capturedRequests[1].messages.empty());
        EXPECT_LT(messageText(provider.capturedRequests[1].messages.front()).size(),
                  messageText(provider.capturedRequests[0].messages.front()).size());
    }

    TEST(AgentLoop, Run_ContextLengthExceeded_ZeroInitialTokenLimit_ShrinksBelowFourMessages)
    {
        // Arrange: 4 messages, no initial maxContextTokens (0 = Auto)
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse overflowResp;
        overflowResp.success = false;
        overflowResp.error = "HTTP 400: prompt is too long";
        overflowResp.errorInfo = classifyHttpError(400, "prompt is too long", false, "local");
        provider.responses.push(overflowResp);
        provider.responses.push(CompletionResponse{"Compacted summary.", {}, "stop", true, ""});
        provider.responses.push(CompletionResponse{"Recovered.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText(std::string(4000, 'a'));
        conv.append(Message{MessageRole::Assistant, {TextContent{std::string(4000, 'b')}}});
        conv.appendUserText(std::string(4000, 'c'));
        conv.append(Message{MessageRole::Assistant, {TextContent{"ok"}}});

        ContextBuilder ctxBuilder;
        ContextPolicy ctxPolicy;
        ctxPolicy.maxContextTokens = 0;
        ctxPolicy.maxHistoryMessages = 24;
        ctxBuilder.setContextPolicy(ctxPolicy);
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: shrank below original message count, compacted, and recovered
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.finalMessage, "Recovered.");
        ASSERT_EQ(provider.capturedRequests.size(), 3u);
        EXPECT_LT(provider.capturedRequests[2].messages.size(),
                  provider.capturedRequests[0].messages.size());
        std::string retriedText;
        for (auto const & message : provider.capturedRequests[2].messages)
        {
            retriedText += messageText(message);
        }
        EXPECT_NE(retriedText.find("Compacted summary."), std::string::npos);
    }

    TEST(AgentLoop, Run_AutonomousContextOverflow_CompactsDroppedWindowBeforeRetry)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse overflowResp;
        overflowResp.success = false;
        overflowResp.error = "HTTP 400: prompt is too long";
        overflowResp.errorInfo = classifyHttpError(400, "prompt is too long", false, "local");
        provider.responses.push(overflowResp);
        provider.responses.push(CompletionResponse{"Summary of earlier work.", {}, "stop", true, ""});
        provider.responses.push(CompletionResponse{"Recovered after compaction.", {}, "stop", true, ""});

        Conversation conv;
        for (int i = 0; i < 5; ++i)
        {
            conv.appendUserText("Turn " + std::to_string(i));
            conv.append(Message{MessageRole::Assistant, {TextContent{"Reply " + std::to_string(i)}}});
        }

        ContextBuilder ctxBuilder;
        ContextPolicy policy;
        policy.maxHistoryMessages = 4;
        policy.pruneChunkMessages = 2;
        ctxBuilder.setContextPolicy(policy);
        PermissionPolicy autonomy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, autonomy, queue, limits, cancel));

        // Assert: overflow, forced compaction, then the recovered retry
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.finalMessage, "Recovered after compaction.");
        ASSERT_EQ(provider.capturedRequests.size(), 3u);
        EXPECT_NE(provider.capturedRequests[1].systemPrompt.find(
                    "memory of a 3D engineering design agent"),
                  std::string::npos);
        EXPECT_EQ(provider.capturedRequests[1].messages.size(), 1u);
        std::string retriedText;
        for (auto const & message : provider.capturedRequests[2].messages)
        {
            retriedText += messageText(message);
        }
        EXPECT_NE(retriedText.find("Summary of earlier work."), std::string::npos);
    }

    TEST(AgentLoop, Run_PausedBeforeModelTurn_WaitsThenResumes)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "Finishing now",
          {ToolCall{"c1", "finish_design", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        Conversation conv;
        conv.appendUserText("Design a lamp");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;
        runControl.requestPause();

        // Act: the run is started while paused, so it must not reach the model yet.
        AgentRunResult res;
        std::thread runner(
          [&]()
          {
              res = coro::sync_wait(loop.run(
                conv,
                provider,
                registry,
                executor,
                ctxBuilder,
                policy,
                queue,
                limits,
                cancel,
                AgentRunOptions{
                  .isDesignComplete = [&]() { return finished; },
                  .runControl = &runControl}));
          });

        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        EXPECT_TRUE(provider.capturedRequests.empty());

        runControl.resume();
        runner.join();

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(finished);
        EXPECT_FALSE(provider.capturedRequests.empty());
    }

    TEST(AgentLoop, Run_TextOnlyQuestion_AnnouncesAwaitingUserReply)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Should I use a hollow shell or a solid core?", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        // Pin the non-autonomous level: the default works on its own and never parks on a question.
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the question is the last thing the user must see, not a collapsed log line
        EXPECT_TRUE(res.completed);
        auto events = queue.drain();
        auto const * completed = std::get_if<AgentCompletedEvent>(&events.back());
        ASSERT_NE(completed, nullptr);
        EXPECT_TRUE(completed->awaitingUserReply);
    }

    TEST(AgentLoop, Run_TextOnlyStatement_ClosesRunWithoutWaiting)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"The bracket is validated and finished.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Finish the bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_TRUE(res.completed);
        auto events = queue.drain();
        auto const * completed = std::get_if<AgentCompletedEvent>(&events.back());
        ASSERT_NE(completed, nullptr);
        EXPECT_FALSE(completed->awaitingUserReply);
    }

    TEST(AgentLoop, Run_QuestionWhileAutonomous_KeepsNudgingInsteadOfWaiting)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Should I use a hollow shell or a solid core?", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the nudge keeps the run going instead of ending on a question
        EXPECT_GT(res.modelTurns, 1u);
        for (auto const & ev : queue.drain())
        {
            if (auto const * completed = std::get_if<AgentCompletedEvent>(&ev))
            {
                EXPECT_FALSE(completed->awaitingUserReply);
            }
        }
    }

    TEST(AgentLoop, Run_EmptyCompletionThenToolCall_RetriesInsteadOfCompleting)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{"", {}, "max_tokens", true, ""});
        provider.responses.push(CompletionResponse{
          "Finishing now",
          {ToolCall{"c1", "finish_design", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        Conversation conv;
        conv.appendUserText("Design a bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_TRUE(finished);
        EXPECT_EQ(res.emptyTurns, 1u);
        bool correctiveSent = false;
        for (auto const & message : provider.capturedRequests[1].messages)
        {
            correctiveSent = correctiveSent || messageText(message).find("reply was empty")
                             != std::string::npos;
        }
        EXPECT_TRUE(correctiveSent);
        auto const events = queue.drain();
        EXPECT_TRUE(std::get_if<AgentFailedEvent>(&events.back()) == nullptr);
    }

    TEST(AgentLoop, Run_EmptyCompletionsAtOutputLimit_FailsWithActionableError)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 3; ++i)
        {
            provider.responses.push(CompletionResponse{"", {}, "max_tokens", true, ""});
        }

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_FALSE(res.completed);
        EXPECT_NE(res.error.find("output limit"), std::string::npos);
        EXPECT_EQ(res.emptyTurns, 3u);
        auto events = queue.drain();
        auto const * failedEvent = std::get_if<AgentFailedEvent>(&events.back());
        ASSERT_NE(failedEvent, nullptr);
        EXPECT_EQ(failedEvent->errorInfo.kind, ProviderErrorKind::MalformedResponse);
        EXPECT_NE(failedEvent->errorInfo.message.find("output limit"), std::string::npos);
        EXPECT_NE(failedEvent->errorInfo.hint.find("max output tokens"), std::string::npos);
    }

    TEST(AgentLoop, Run_EmptyAnswerRetriesConfiguredToZero_FailsOnFirstEmptyAnswer)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{"", {}, "", true, ""});

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.emptyAnswerRetries = 0;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_FALSE(res.completed);
        EXPECT_EQ(res.error, "Model returned an empty answer");
        EXPECT_EQ(res.emptyTurns, 1u);
        EXPECT_EQ(provider.capturedRequests.size(), 1u);
    }

    TEST(AgentLoop, Run_EmptyAnswerRetriesRaised_RecoversWithinConfiguredBudget)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 3; ++i)
        {
            provider.responses.push(CompletionResponse{"", {}, "", true, ""});
        }
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.emptyAnswerRetries = 3;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the default budget of 2 would have failed the run after the third empty answer.
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.emptyTurns, 3u);
        auto events = queue.drain();
        std::size_t retryEvents = 0;
        for (auto const & ev : events)
        {
            if (std::get_if<ProviderRetryEvent>(&ev) != nullptr)
            {
                ++retryEvents;
            }
        }
        EXPECT_EQ(retryEvents, 3u);
    }

    TEST(AgentLoop, Run_EmptyCompletionWithoutTruncation_FailsWithUnknownStopReason)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 3; ++i)
        {
            provider.responses.push(CompletionResponse{"", {}, "", true, ""});
        }

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_FALSE(res.completed);
        EXPECT_EQ(res.error, "Model returned an empty answer");
        auto events = queue.drain();
        auto const * failedEvent = std::get_if<AgentFailedEvent>(&events.back());
        ASSERT_NE(failedEvent, nullptr);
        EXPECT_NE(failedEvent->errorInfo.message.find("answered with nothing"), std::string::npos);
    }

    TEST(AgentLoop, Run_ProviderFails_ClassifiesErrorForThePanel)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse failed{"", {}, "", false, "HTTP 401: Invalid API key"};
        provider.responses.push(failed);

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_FALSE(res.completed);
        auto events = queue.drain();
        auto const * failedEvent = std::get_if<AgentFailedEvent>(&events.back());
        ASSERT_NE(failedEvent, nullptr);
        EXPECT_EQ(failedEvent->errorInfo.kind, ProviderErrorKind::InvalidApiKey);
    }

    TEST(AgentLoop, Run_UnrelatedHttp400WithFixedPartOverflow_DoesNotBlameContextBudget)
    {
        // Arrange: the fixed part is over budget, but the provider rejected the tool protocol.
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse failed{
          "", {}, "", false,
          "HTTP 400: {\"type\": \"error\", \"error\": {\"type\": \"invalid_request_error\", "
          "\"message\": \"tool message has no name and no matching tool_call_id\"}}"};
        provider.responses.push(failed);

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        ContextPolicy ctxPolicy;
        ctxPolicy.maxContextTokens = 1;
        ctxBuilder.setContextPolicy(ctxPolicy);
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the provider's actual error stays intact and no unrelated context hint is added
        EXPECT_FALSE(res.completed);
        EXPECT_NE(res.error.find("tool message has no name"), std::string::npos);
        EXPECT_EQ(res.error.find("request overhead alone"), std::string::npos);
    }

    TEST(AgentLoop, Run_ContextLengthExceededWithFixedPartOverflow_ExplainsWhyCompactionFails)
    {
        // Arrange: the fixed part alone exceeds the context budget
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        CompletionResponse failed{"", {}, "", false, "HTTP 400: prompt is too long"};
        provider.responses.push(failed);

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        ContextPolicy ctxPolicy;
        ctxPolicy.maxContextTokens = 1;
        ctxBuilder.setContextPolicy(ctxPolicy);
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert
        EXPECT_FALSE(res.completed);
        EXPECT_NE(res.error.find("request overhead alone"), std::string::npos);
        EXPECT_NE(res.error.find("configured context budget"), std::string::npos);
    }

    TEST(AgentLoop, Run_SteerQueuedMidRun_AppendsAsUserMessageAtNextTurn)
    {
        // Arrange: the user submits while turn 1's tool calls are executing
        tools::ToolRegistry registry;
        SteeringQueue steering;
        registry.registerSyncTool(
          {"noop", "Noop", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [&](nlohmann::json const &) {
              // The submit happens exactly where the UI thread would do it: mid-run.
              (void) steering.push(SteeringMessage{"make the base wider", {}, {}});
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "Building it.",
          {ToolCall{"c1", "noop", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});
        provider.responses.push(CompletionResponse{"Widened the base.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a stool");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(conv,
                                                 provider,
                                                 registry,
                                                 executor,
                                                 ctxBuilder,
                                                 policy,
                                                 queue,
                                                 limits,
                                                 cancel,
                                                 AgentRunOptions{.steering = &steering}));

        // Assert
        EXPECT_EQ(res.steersApplied, 1u);
        EXPECT_TRUE(res.leftoverSteers.empty());
        // The steer is a plain user message, placed after the complete tool exchange.
        ASSERT_GE(conv.size(), 5u);
        auto const & toolResultMsg = conv.messages()[2];
        EXPECT_TRUE(std::holds_alternative<ToolResult>(toolResultMsg.parts.front()));
        auto const * steered = std::get_if<TextContent>(&conv.messages()[3].parts.front());
        ASSERT_NE(steered, nullptr);
        EXPECT_EQ(conv.messages()[3].role, MessageRole::User);
        EXPECT_NE(steered->text.find("make the base wider"), std::string::npos);
        EXPECT_NE(steered->text.find("USER STEERING MESSAGE"), std::string::npos);
        // It reached the model on the turn after it was submitted, not before.
        ASSERT_EQ(provider.capturedRequests.size(), 2u);
        EXPECT_EQ(messageText(provider.capturedRequests[0].messages.back())
                    .find("make the base wider"),
                  std::string::npos);
        bool seen = false;
        for (auto const & msg : provider.capturedRequests[1].messages)
        {
            seen = seen || messageText(msg).find("make the base wider") != std::string::npos;
        }
        EXPECT_TRUE(seen);
    }

    TEST(AgentLoop, Run_SteerArrivesOnFinalTurn_ReturnedAsLeftoverForTheHost)
    {
        // Arrange: the design completes inside the tool block, so no further turn consumes the queue
        tools::ToolRegistry registry;
        SteeringQueue steering;
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              (void) steering.push(SteeringMessage{"now add a handle", {}, {}});
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "Done.", {ToolCall{"c1", "finish_design", nlohmann::json::object()}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Design a mug");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(conv,
                                                 provider,
                                                 registry,
                                                 executor,
                                                 ctxBuilder,
                                                 policy,
                                                 queue,
                                                 limits,
                                                 cancel,
                                                 AgentRunOptions{
                                                   .isDesignComplete = [&]() { return finished; },
                                                   .steering = &steering}));

        // Assert: never silently dropped - the host starts the follow-up run from it
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.steersApplied, 0u);
        ASSERT_EQ(res.leftoverSteers.size(), 1u);
        EXPECT_EQ(res.leftoverSteers[0].text, "now add a handle");
        EXPECT_TRUE(steering.empty());
    }

    TEST(AgentLoop, Run_SteerGrowsConversation_SystemPromptStaysIdentical)
    {
        // Arrange: the host recomputes `isIncremental` from conversation size, which a steer grows.
        // Without the per-run latch that flips a block inside the system prompt mid-run.
        tools::ToolRegistry registry;
        SteeringQueue steering;
        (void) steering.push(SteeringMessage{"make it taller", {}, {}});
        registry.registerSyncTool(
          {"noop", "Noop", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "One change at a time.",
          {ToolCall{"c1", "noop", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});
        provider.responses.push(CompletionResponse{"Done.", {}, "stop", true, ""});
        auto snapshotCalls = std::make_shared<std::size_t>(0);

        Conversation conv;
        conv.appendUserText("Design a tower");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(conv,
                                                 provider,
                                                 registry,
                                                 executor,
                                                 ctxBuilder,
                                                 policy,
                                                 queue,
                                                 limits,
                                                 cancel,
                                                 AgentRunOptions{
                                                   .snapshotProvider = [snapshotCalls]() {
                                                       DesignContextSnapshot snap;
                                                       // The host derives this from conversation size,
                                                       // so from the second turn on it reports on.
                                                       snap.isIncremental = ++(*snapshotCalls) > 1;
                                                       return snap;
                                                   },
                                                   .steering = &steering}));

        // Assert
        EXPECT_EQ(res.steersApplied, 1u);
        ASSERT_EQ(provider.capturedRequests.size(), 2u);
        EXPECT_EQ(provider.capturedRequests[1].systemPrompt,
                  provider.capturedRequests[0].systemPrompt);
        EXPECT_EQ(provider.capturedRequests[1].systemPrompt.find("INCREMENTAL MODE"),
                  std::string::npos);
    }

    TEST(SkillLoader, BuiltInSkills_ContainsModelingAndLibraryReuse)
    {
        SkillLoader loader;
        EXPECT_TRUE(loader.findSkill("sdf-modeling").has_value());
        EXPECT_TRUE(loader.findSkill("library-reuse").has_value());
        EXPECT_TRUE(loader.findSkill("morphological-design").has_value());
        EXPECT_FALSE(loader.summarizeForPrompt().empty());
    }

    TEST(SkillLoader, SdfModelingSkill_CoversLocalsAndControlFlow)
    {
        // Arrange
        SkillLoader loader;
        auto const skill = loader.findSkill("sdf-modeling");
        ASSERT_TRUE(skill.has_value());

        // Act
        std::string const & content = skill->content;

        // Assert: the skill must document locals, control flow, and key language constraints
        EXPECT_NE(content.find("float name = expr;"), std::string::npos)
          << "Skill must document float locals";
        EXPECT_NE(content.find("vec3 name = expr;"), std::string::npos)
          << "Skill must document vec3 locals";
        EXPECT_NE(content.find("in_name"), std::string::npos)
          << "Skill must warn against in_name for locals";
        EXPECT_NE(content.find("No `for`, `while`, or recursion"), std::string::npos)
          << "Skill must state the no-loops constraint";
        EXPECT_NE(content.find("min(a, b)"), std::string::npos)
          << "Skill must document CSG polarity";
    }

    namespace
    {
        /// @brief Design tool names that may appear inside backticks without naming a tool
        std::set<std::string> const kSkillNonToolBackticks{"acos",
                                                           "asin",
                                                           "atan",
                                                           "atan2",
                                                           "abs",
                                                           "b",
                                                           "bool",
                                                           "box_4",
                                                           "boxAnchored_52",
                                                           "bossBox_71",
                                                           "bossCylinder_69",
                                                           "ceil",
                                                           "clamp",
                                                           "cos",
                                                           "cross",
                                                           "cylinderAnchored_54",
                                                           "coneAnchored_68",
                                                           "dot",
                                                           "envelope",
                                                           "exp",
                                                           "finiteRepetition",
                                                           "float",
                                                           "floor",
                                                           "for",
                                                           "fract",
                                                           "holeBox_72",
                                                           "holeCylinder_70",
                                                           "fmod",
                                                           "if",
                                                           "in_name",
                                                           "in_paramName",
                                                           "int",
                                                           "length",
                                                           "log",
                                                           "main",
                                                           "max",
                                                           "min",
                                                           "mod",
                                                           "name",
                                                           "pow",
                                                           "pos",
                                                           "roundedBoxAnchored_53",
                                                           "round",
                                                           "shape",
                                                           "sign",
                                                           "sin",
                                                           "sphere_5",
                                                           "sphereAnchored_56",
                                                           "sqrt",
                                                           "step",
                                                           "tan",
                                                           "torusAnchored_55",
                                                           "vec2",
                                                           "vec3",
                                                           "vec4",
                                                           "while",
                                                           "X",
                                                           "Y"};

        /// @brief Extracts every backtick-quoted token that looks like a tool reference
        /// @details Tokens of the form `name` or `name(arguments)`; parenthesised arguments are
        ///          stripped before the comparison against the registered tool names.
        std::set<std::string> extractBacktickedTokens(std::string const & content)
        {
            std::set<std::string> names;
            std::size_t pos = 0;
            while ((pos = content.find('`', pos)) != std::string::npos)
            {
                auto const end = content.find('`', pos + 1);
                if (end == std::string::npos)
                {
                    break;
                }
                std::string token = content.substr(pos + 1, end - pos - 1);
                pos = end + 1;
                // Keep only bare identifiers with an optional `(argument list)` tail; anything
                // else (code snippets such as `vec3 name = ...;` or math like `min(a, b)`) is
                // not a tool reference.
                if (token.empty())
                {
                    continue;
                }
                std::size_t nameEnd = 0;
                while (nameEnd < token.size()
                       && (std::isalnum(static_cast<unsigned char>(token[nameEnd]))
                           || token[nameEnd] == '_'))
                {
                    ++nameEnd;
                }
                // Accept only a bare identifier or `<identifier>(argument list)`
                if (nameEnd == 0)
                {
                    continue;
                }
                if (nameEnd != token.size() && token[nameEnd] != '(')
                {
                    continue;
                }
                token = token.substr(0, nameEnd);
                if (kSkillNonToolBackticks.count(token) == 0)
                {
                    names.insert(std::move(token));
                }
            }
            return names;
        }
    } // namespace

    TEST(SkillLoader, BuiltInSkills_MentionedTools_ExistOnFullDesignSurface)
    {
        // Arrange: the full design tool surface is the reference set the skills may assume
        design::DesignGraph graph;
        design::DesignCatalogue catalogue;
        tools::TransactionManager transactions;
        tools::CheckpointManager checkpoints;
        design::TodoStore todos;
        agent::KnowledgeStore knowledge(
          std::filesystem::temp_directory_path() / "gladius_skill_consistency_test.json");
        design::DesignToolContext ctx{graph,
                                      catalogue,
                                      transactions,
                                      checkpoints,
                                      nullptr,
                                      nullptr,
                                      {},
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      nullptr,
                                      &todos,
                                      &knowledge};
        // capture_viewport must stay registered so skills may reference it
        ctx.captureViewport =
          [](int, int, std::string const &, compute::ProjectionMode) -> coro::task<
            design::ViewportCaptureResult>
        { co_return design::ViewportCaptureResult{}; };
        tools::ToolRegistry registry;
        design::registerDesignTools(registry, ctx, design::DesignToolSurface::Full);

        std::set<std::string> registered;
        for (auto const & def : registry.definitions())
        {
            registered.insert(def.name);
        }

        // Act + Assert: every tool-like backtick token in every built-in skill resolves
        SkillLoader loader;
        for (auto const & skill : loader.skills())
        {
            for (auto const & name : extractBacktickedTokens(skill.content))
            {
                EXPECT_TRUE(registered.contains(name))
                  << "Skill '" << skill.name << "' references unknown tool '" << name << "'";
            }
        }
    }
    TEST(AgentLoop, Run_RepeatedToolFailures_EscalatesToProblemSolverProvider)
    {
        // Arrange: cheap worker fails twice on a broken tool; problem solver succeeds
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"failing_tool", "Fails", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &)
          { return nlohmann::json{{"success", false}, {"error", "bad arg"}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider cheapWorker;
        cheapWorker.customName = "cheap-model";
        cheapWorker.responses.push(CompletionResponse{
          "Attempt 1", {ToolCall{"c1", "failing_tool", {}}}, "tool_calls", true, ""});
        cheapWorker.responses.push(CompletionResponse{
          "Attempt 2", {ToolCall{"c2", "failing_tool", {}}}, "tool_calls", true, ""});

        ScriptedProvider problemSolver;
        problemSolver.customName = "expensive-model";
        problemSolver.responses.push(
          CompletionResponse{"Solved by stronger model.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Solve a hard task");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        trace::AgentTraceRecorder recorder;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(conv,
                                                  cheapWorker,
                                                  registry,
                                                  executor,
                                                  ctxBuilder,
                                                  policy,
                                                  queue,
                                                  limits,
                                                  cancel,
                                                  AgentRunOptions{
                                                    .traceRecorder = &recorder,
                                                    .problemSolverProvider = &problemSolver}));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(cheapWorker.capturedRequests.size(), 2u);
        EXPECT_EQ(problemSolver.capturedRequests.size(), 1u);
        auto const profile = trace::analyzeTrace(recorder.records());
        EXPECT_EQ(profile.escalatedTurns, 1u);
        EXPECT_EQ(profile.modelSwitches, 1u);
    }

    namespace
    {
        /// @brief Tool results in conversation order
        std::vector<ToolResult> toolResultsOf(Conversation const & conversation)
        {
            std::vector<ToolResult> results;
            for (auto const & msg : conversation.messages())
            {
                for (auto const & part : msg.parts)
                {
                    if (auto const * result = std::get_if<ToolResult>(&part))
                    {
                        results.push_back(*result);
                    }
                }
            }
            return results;
        }

        /// @brief First tool_call trace record for a tool, or a null JSON when none exists
        nlohmann::json findToolRecord(trace::AgentTraceRecorder const & recorder,
                                      std::string const & name)
        {
            for (auto const & record : recorder.records())
            {
                if (record.value("type", std::string{}) == "tool_call"
                    && record.value("name", std::string{}) == name)
                {
                    return record;
                }
            }
            return {};
        }

        /// @brief True when any message of a provider request contains the text
        bool requestContains(CompletionRequest const & request, std::string const & needle)
        {
            return std::any_of(request.messages.begin(),
                               request.messages.end(),
                               [&](Message const & message) {
                                   return messageText(message).find(needle)
                                          != std::string::npos;
                               });
        }
    } // namespace

    TEST(AgentLoop, Run_DesignCompletesMidTurn_AnswersEveryToolCall)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        int secondCallRuns = 0;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        registry.registerSyncTool(
          {"add_node", "Add", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              ++secondCallRuns;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "Finishing",
          {ToolCall{"c1", "finish_design", nlohmann::json::object()},
           ToolCall{"c2", "add_node", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        Conversation conv;
        conv.appendUserText("Design a lamp");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert: the run ends after the first call, but the second one is still answered
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.toolCalls, 1u);
        EXPECT_EQ(secondCallRuns, 0);
        auto const results = toolResultsOf(conv);
        ASSERT_EQ(results.size(), 2u);
        EXPECT_TRUE(results[0].value.value("success", false));
        EXPECT_FALSE(results[1].value.value("success", true));
    }

    TEST(AgentLoop, Run_CancelledDuringToolCalls_AnswersRemainingCalls)
    {
        // Arrange
        tools::ToolRegistry registry;
        io::CancellationToken cancel;
        int secondCallRuns = 0;
        registry.registerSyncTool(
          {"cancel_now", "Cancel", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [&](nlohmann::json const &) {
              cancel.requestCancellation();
              return nlohmann::json{{"success", true}};
          });
        registry.registerSyncTool(
          {"add_node", "Add", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [&](nlohmann::json const &) {
              ++secondCallRuns;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "",
          {ToolCall{"c1", "cancel_now", nlohmann::json::object()},
           ToolCall{"c2", "add_node", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        Conversation conv;
        conv.appendUserText("Design a lamp");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        AgentLoop loop;

        // Act
        auto const res =
          coro::sync_wait(loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue,
                                   limits, cancel));

        // Assert
        EXPECT_TRUE(res.cancelled);
        EXPECT_EQ(secondCallRuns, 0);
        auto const results = toolResultsOf(conv);
        ASSERT_EQ(results.size(), 2u);
        EXPECT_FALSE(results[1].value.value("success", true));
    }

    TEST(AgentLoop, Run_ToolImagesFollowTheWholeToolExchange)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"capture_viewport", "Capture", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) {
              return nlohmann::json{
                {"success", true}, {"mimeType", "image/png"}, {"base64", "iVBORw0KGgo="}};
          });
        registry.registerSyncTool(
          {"add_node", "Add", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "",
          {ToolCall{"c1", "capture_viewport", nlohmann::json::object()},
           ToolCall{"c2", "add_node", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Check the viewport");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: both tool results stay contiguous, the image only follows them
        EXPECT_TRUE(res.completed);
        auto const & messages = conv.messages();
        ASSERT_GE(messages.size(), 5u);
        EXPECT_TRUE(std::holds_alternative<ToolResult>(messages[2].parts.front()));
        EXPECT_TRUE(std::holds_alternative<ToolResult>(messages[3].parts.front()));
        EXPECT_TRUE(std::holds_alternative<ImageContent>(messages[4].parts.back()));
    }

    TEST(AgentLoop, Run_CutOffTextOnlyTurnWhileAutonomous_KeepsNudgingInsteadOfCompleting)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        // A turn cut off at the output limit before any tool call: the provider still reports
        // finish_reason "max_tokens", but the reply contains prose only.
        provider.responses.push(
          CompletionResponse{"I'll create the variants:", {}, "max_tokens", true, ""});
        provider.responses.push(CompletionResponse{
          "Done",
          {ToolCall{"c1", "finish_design", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        Conversation conv;
        conv.appendUserText("Design a housing");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the nudge keeps the run going instead of ending on a cut-off answer
        EXPECT_TRUE(res.completed);
        EXPECT_GT(res.modelTurns, 1u);
        ASSERT_GE(provider.capturedRequests.size(), 2u);
        EXPECT_TRUE(requestContains(provider.capturedRequests[1], "output limit"));
        auto events = queue.drain();
        auto const * completed = std::get_if<AgentCompletedEvent>(&events.back());
        ASSERT_NE(completed, nullptr);
        EXPECT_FALSE(completed->awaitingUserReply);
    }

    TEST(AgentLoop, Run_TruncatedTurn_SkipsLastToolCallAndAsksForReissue)
    {
        // Arrange
        tools::ToolRegistry registry;
        int firstRuns = 0;
        int secondRuns = 0;
        registry.registerSyncTool(
          {"add_node", "Add", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              ++firstRuns;
              return nlohmann::json{{"success", true}};
          });
        registry.registerSyncTool(
          {"set_parameter", "Set", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              ++secondRuns;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "",
          {ToolCall{"c1", "add_node", nlohmann::json::object()},
           ToolCall{"c2", "set_parameter", nlohmann::json::object()}},
          "max_tokens",
          true,
          ""});
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the possibly cut-off call never mutates the document and is re-asked
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.truncatedTurns, 1u);
        EXPECT_EQ(firstRuns, 1);
        EXPECT_EQ(secondRuns, 0);
        auto const results = toolResultsOf(conv);
        ASSERT_EQ(results.size(), 2u);
        EXPECT_TRUE(results[1].value.contains("error"));
        ASSERT_GE(provider.capturedRequests.size(), 2u);
        EXPECT_TRUE(requestContains(provider.capturedRequests[1], "output limit"));
    }

    TEST(AgentLoop, Run_UserDeclinesConfirmation_TraceMarksDenied)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool ran = false;
        registry.registerSyncTool(
          {"send_report", "Send", {{"type", "object"}}, tools::ToolPolicy::ExternalSideEffect},
          [&](nlohmann::json const &) {
              ran = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "", {ToolCall{"c1", "send_report", nlohmann::json::object()}}, "tool_calls", true, ""});
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Send the report");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        trace::AgentTraceRecorder recorder;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
          AgentRunOptions{
            .confirmCallback =
              [](tools::ToolDefinition const &, nlohmann::json const &) -> coro::task<bool> {
                co_return false;
            },
            .traceRecorder = &recorder}));

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_FALSE(ran);
        auto const record = findToolRecord(recorder, "send_report");
        ASSERT_FALSE(record.is_null());
        EXPECT_TRUE(record.value("denied", false));
        EXPECT_FALSE(record.value("success", true));
    }

    TEST(AgentLoop, Run_ToolReportsTextualFailure_CountsAsFailure)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"add_node", "Add", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [](nlohmann::json const &) {
              return nlohmann::json{{"success", "false"}, {"error", "bad arguments"}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "", {ToolCall{"c1", "add_node", nlohmann::json::object()}}, "tool_calls", true, ""});
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        trace::AgentTraceRecorder recorder;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
          AgentRunOptions{.traceRecorder = &recorder}));

        // Assert: a textual "false" is a failure, not a truthy string
        EXPECT_TRUE(res.completed);
        auto const record = findToolRecord(recorder, "add_node");
        ASSERT_FALSE(record.is_null());
        EXPECT_FALSE(record.value("success", true));
    }

    TEST(AgentLoop, Run_DesignCompletesAfterToolCall_ReportsLastAssistantText)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registry.registerSyncTool(
          {"add_node", "Add", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "Starting the bracket.",
          {ToolCall{"c1", "add_node", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});
        provider.responses.push(CompletionResponse{
          "", {ToolCall{"c2", "finish_design", nlohmann::json::object()}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Design a bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert: the completion carries the last meaningful text, not the empty final turn
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.finalMessage, "Starting the bracket.");
        auto const events = queue.drain();
        auto const * completed = std::get_if<AgentCompletedEvent>(&events.back());
        ASSERT_NE(completed, nullptr);
        EXPECT_EQ(completed->summary, "Starting the bracket.");
    }

    TEST(AgentLoop, Run_StatementWithShouldInclude_DoesNotWaitForUser)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);
        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"I should include a fillet at the base.", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a bracket");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: "should include" is a statement, not the question "should I"
        EXPECT_TRUE(res.completed);
        auto const events = queue.drain();
        auto const * completed = std::get_if<AgentCompletedEvent>(&events.back());
        ASSERT_NE(completed, nullptr);
        EXPECT_FALSE(completed->awaitingUserReply);
    }

    TEST(AgentLoop, Run_QuestionInsideCodeFence_DoesNotWaitForUser)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);
        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "```\nbool f(bool x) { return x ? true : false; }\n```", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Show me the helper");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: a ternary in a code fence is not a question to the user
        EXPECT_TRUE(res.completed);
        auto const events = queue.drain();
        auto const * completed = std::get_if<AgentCompletedEvent>(&events.back());
        ASSERT_NE(completed, nullptr);
        EXPECT_FALSE(completed->awaitingUserReply);
    }

    TEST(AgentLoop, Run_PausedTime_DoesNotCountAgainstWallTime)
    {
        // Arrange
        tools::ToolRegistry registry;
        tools::ToolExecutor executor(registry);
        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a lamp");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxWallTime = std::chrono::milliseconds(150);
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;
        runControl.requestPause();

        AgentRunResult res;
        std::thread runner(
          [&]()
          {
              res = coro::sync_wait(loop.run(conv, provider, registry, executor, ctxBuilder,
                                             policy, queue, limits, cancel,
                                             AgentRunOptions{.runControl = &runControl}));
          });

        // Act: stay paused well past the wall budget, then continue
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        runControl.resume();
        // Unblock the loop if the paused time was wrongly counted and it parked on the limit.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        runControl.resume(true);
        runner.join();

        // Assert
        EXPECT_TRUE(res.completed);
        EXPECT_FALSE(res.cancelled);
        for (auto const & ev : queue.drain())
        {
            EXPECT_EQ(std::get_if<AgentLimitReachedEvent>(&ev), nullptr);
        }
    }

    TEST(AgentLoop, Run_LiveStateChanges_KeepsPrefixImmutableAndConversationClean)
    {
        // Arrange
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"ping", "Ping", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(CompletionResponse{
          "", {ToolCall{"c1", "ping", nlohmann::json::object()}}, "tool_calls", true, ""});
        provider.responses.push(CompletionResponse{
          "", {ToolCall{"c2", "ping", nlohmann::json::object()}}, "tool_calls", true, ""});
        provider.responses.push(CompletionResponse{"Done", {}, "stop", true, ""});

        Conversation conv;
        conv.appendUserText("Design a sphere");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        io::CancellationToken cancel;
        AgentLoop loop;
        std::size_t snapIdx = 0;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{
            .snapshotProvider = [&snapIdx]() {
                DesignContextSnapshot snap;
                snap.designPhase = "BuildModel";
                snap.todoSummary = "turn-" + std::to_string(++snapIdx);
                return snap;
            }}));

        // Assert: the counted conversation prefix is append-only and stable, the regenerated
        // CURRENT STATE block rides along as an ephemeral tail outside conversationMessages,
        // and the live block never accumulates inside the request or the conversation.
        ASSERT_TRUE(res.completed);
        ASSERT_EQ(provider.capturedRequests.size(), 3u);
        for (std::size_t t = 0; t < provider.capturedRequests.size(); ++t)
        {
            auto const & req = provider.capturedRequests[t];
            ASSERT_GT(req.messages.size(), req.conversationMessages);
            EXPECT_EQ(req.conversationMessages, req.messages.size() - 1u);
            EXPECT_NE(messageText(req.messages.back()).find("CURRENT STATE"),
                      std::string::npos);
            if (t > 0)
            {
                auto const & prev = provider.capturedRequests[t - 1];
                std::size_t const shared =
                  std::min(req.conversationMessages, prev.conversationMessages);
                ASSERT_GT(shared, 0u);
                for (std::size_t i = 0; i < shared; ++i)
                {
                    EXPECT_EQ(messageText(req.messages[i]), messageText(prev.messages[i]))
                      << "turn " << t << " msg " << i;
                }
            }
        }
        // The UI-visible conversation must not accumulate CURRENT STATE blocks.
        for (auto const & msg : conv.messages())
        {
            EXPECT_EQ(messageText(msg).find("CURRENT STATE"), std::string::npos);
        }
    }

    // --- Repetition-stall detection ------------------------------------------

    TEST(AgentLoop, Run_RepeatedIdenticalToolCallWithoutProgress_EscalatesThenBlocksTodo)
    {
        // Arrange: a model that re-issues the same read-only inspection forever
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"inspect", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.customName = "looper";
        for (int i = 0; i < 40; ++i)
        {
            provider.responses.push(CompletionResponse{
              "Let me check the bounds again",
              {ToolCall{"c" + std::to_string(i), "inspect", {{"offsetMm", 2}}}},
              "tool_calls",
              true,
              ""});
        }

        Conversation conv;
        conv.appendUserText("Check the vase");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 30; // generous: the stall guard must fire first
        io::CancellationToken cancel;
        AgentLoop loop;

        bool blockedHookCalled = false;
        std::string blockReason;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{
            .isDesignComplete = []() { return false; },
            .onStallBlocked = [&](std::string const & reason)
            {
                blockedHookCalled = true;
                blockReason = reason;
            }}));

        // Assert: the loop escalated and then blocked instead of burning the turn budget
        EXPECT_GE(res.stallEscalations, 1u);
        EXPECT_TRUE(res.stallBlocked);
        EXPECT_TRUE(blockedHookCalled);
        EXPECT_FALSE(blockReason.empty());
        EXPECT_LT(res.modelTurns, 30u);
    }

    TEST(AgentLoop, Run_RepeatedCallWithReanchor_AppendsPlanTextToTheNudge)
    {
        // Arrange: same looping model, but the host can supply plan-aware text
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"inspect", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.customName = "looper";
        for (int i = 0; i < 40; ++i)
        {
            provider.responses.push(CompletionResponse{
              "Let me check the bounds again",
              {ToolCall{"c" + std::to_string(i), "inspect", {{"offsetMm", 2}}}},
              "tool_calls",
              true,
              ""});
        }

        Conversation conv;
        conv.appendUserText("Check the vase");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 30;
        io::CancellationToken cancel;
        AgentLoop loop;
        std::size_t reanchorCalls = 0;
        std::string const reanchor = "Re-anchor: milestone m2 Studs, done when pitch is 8 mm.";

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{
            .isDesignComplete = []() { return false; },
            .stallReanchorProvider =
              [&]()
              {
                  ++reanchorCalls;
                  return reanchor;
              }}));

        // Assert: the plan text reached the conversation with the generic nudge
        EXPECT_GE(res.stallEscalations, 1u);
        EXPECT_GE(reanchorCalls, 1u);
        std::string allText;
        for (auto const & message : conv.messages())
        {
            for (auto const & part : message.parts)
            {
                if (auto const * text = std::get_if<TextContent>(&part))
                {
                    allText += text->text;
                    allText += "\n";
                }
            }
        }
        EXPECT_NE(allText.find(reanchor), std::string::npos);
        EXPECT_NE(allText.find("You are repeating"), std::string::npos);
    }

    TEST(AgentLoop, Run_ParaphrasedReasoningWithoutProgress_EscalatesThenBlocksTodo)
    {
        // Arrange: a model that keeps re-deriving the same conclusion in slightly different
        // words while cycling through a few read-only inspections
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"inspect", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        tools::ToolExecutor executor(registry);

        std::string const base =
          "The plane intersection shows the root model, so the preview bounds cannot be compared "
          "directly and every dimension has to be re-derived before the checklist entry can be "
          "trusted.";
        ScriptedProvider provider;
        provider.customName = "paraphraser";
        for (int i = 0; i < 40; ++i)
        {
            provider.responses.push(CompletionResponse{
              base + " Attempt " + std::to_string(i % 3) + " reaches the same conclusion.",
              {ToolCall{"c" + std::to_string(i), "inspect", {{"offsetMm", i % 3}}}},
              "tool_calls",
              true,
              ""});
        }

        Conversation conv;
        conv.appendUserText("Check the vase");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 30; // generous: the stall guard must fire first
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{.isDesignComplete = []() { return false; }}));

        // Assert: paraphrases are recognised as a stall and the todo is blocked
        EXPECT_GE(res.stallEscalations, 1u);
        EXPECT_TRUE(res.stallBlocked);
        EXPECT_LT(res.modelTurns, 30u);
    }

    TEST(ObservationStallDetector, RepeatedIdenticalCalls_EscalateAtThresholdThenAllowBlock)
    {
        ObservationStallDetector detector{5};

        for (int i = 0; i < 4; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", 2}});
            EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
        }
        detector.observeToolCall("inspect", {{"offsetMm", 2}});
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::Escalate);
        EXPECT_FALSE(detector.hasEscalated());

        detector.noteEscalation();
        EXPECT_TRUE(detector.hasEscalated());
        // The escalation resets the streaks, so the next check must be quiet again.
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);

        for (int i = 0; i < 4; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", 2}});
        }
        // Below threshold after the reset: no verdict yet.
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
        detector.observeToolCall("inspect", {{"offsetMm", 2}});
        // A streak that survives the escalation memory is what blocks the loop: once the
        // detector has escalated, the caller escalates again and then blocks the todo.
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::Escalate);
    }

    TEST(ObservationStallDetector, MutationBetweenCalls_ResetsStreaks)
    {
        ObservationStallDetector detector{5};

        for (int i = 0; i < 4; ++i)
        {
            detector.observeToolCall("inspect", nlohmann::json::object());
        }
        detector.noteMutation();
        detector.observeToolCall("inspect", nlohmann::json::object());
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    TEST(ObservationStallDetector, ZeroThreshold_DisablesDetection)
    {
        ObservationStallDetector detector{0};
        for (int i = 0; i < 50; ++i)
        {
            detector.observeToolCall("inspect", nlohmann::json::object());
            detector.observeText("same reasoning");
        }
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    TEST(ObservationStallDetector, RepeatedParagraphInsideOneBlock_Escalates)
    {
        // Arrange: one text block that re-derives the same long paragraph verbatim, which is
        // what a looping model does even though every whole-block observation is unique
        ObservationStallDetector detector{5};
        std::string const paragraph =
          "The plane intersection is showing the root model, but the preview is active, so the "
          "numbers cannot be compared directly and the bounds must be re-derived first.";
        std::string text;
        for (int i = 0; i < 6; ++i)
        {
            text += paragraph + "\n";
        }

        // Act
        detector.observeText(text);

        // Assert
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::Escalate);
    }

    TEST(ObservationStallDetector, DistinctParagraphs_NoEscalation)
    {
        // Arrange: normal reasoning restates nothing verbatim
        ObservationStallDetector detector{5};
        detector.observeText(
          "First I check the signature of the helper.\n"
          "Then I verify that the argument order matches the call site.\n"
          "Finally I connect every parameter before returning the shape.\n");

        // Assert
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    namespace
    {
        std::string const nearDuplicateBase =
          "The plane intersection shows the root model, so the preview bounds cannot be compared "
          "directly and every dimension has to be re-derived before the checklist entry is "
          "trusted.";
    } // namespace

    TEST(ObservationStallDetector, NearDuplicateText_RepeatedParaphrases_Escalates)
    {
        // Arrange: each block rewords the same conclusion instead of repeating it verbatim
        ObservationStallDetector detector{5};
        detector.observeText(nearDuplicateBase);
        detector.observeText(nearDuplicateBase + " Rechecking.");
        detector.observeText(nearDuplicateBase + " Rechecking once more.");
        detector.observeText(nearDuplicateBase + " Rechecking yet again.");

        // Act
        auto const verdict = detector.check();

        // Assert
        EXPECT_EQ(verdict, ObservationStallDetector::Verdict::Escalate);
        EXPECT_EQ(detector.reason(), ObservationStallDetector::Reason::NearDuplicateText);
    }

    TEST(ObservationStallDetector, NearDuplicateText_UnrelatedBlocks_NoEscalation)
    {
        // Arrange: three long blocks about different things
        ObservationStallDetector detector{5};
        detector.observeText(
          "The signature of the helper takes a position and a radius, and the call site passes "
          "them in the same order, so the argument mapping is correct and the shape is returned.");
        detector.observeText(
          "The mesh exporter writes the triangle indices after the vertex buffer, and the byte "
          "offset of every attribute is aligned to four bytes so the reader can cast in place.");
        detector.observeText(
          "The wall thickness of the tube is measured by sampling the distance field along the "
          "normal, and the minimum over all samples decides whether the manufacturing gate passes.");

        // Assert
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    TEST(ObservationStallDetector, NearDuplicateText_ShortBoilerplate_NoEscalation)
    {
        // Arrange: near-identical but too short to be reasoning about anything
        ObservationStallDetector detector{5};
        detector.observeText("Checking bounds now.");
        detector.observeText("Checking bounds now!");
        detector.observeText("Checking bounds now?");

        // Assert: the exact-text counter sees three distinct strings and the near-duplicate
        // detector ignores blocks below its minimum length
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    TEST(ObservationStallDetector, NearDuplicateCycle_AlternatingParaphrases_Escalates)
    {
        // Arrange: two topics alternate, each reworded slightly, so consecutive blocks are
        // never similar but every second block is
        ObservationStallDetector detector{5};
        std::string const bounds =
          "The bounds reported by the preview come from the root model, so the dimensions of the "
          "checklist cannot be compared directly and must be re-derived.";
        std::string const studs =
          "The stud cross section contains eight circles whose total area matches the pitch grid, "
          "which means the top face is solid and the height gate is satisfied.";
        detector.observeText(bounds);
        detector.observeText(studs);
        detector.observeText(bounds + " One more time.");
        detector.observeText(studs + " One more time.");
        detector.observeText(bounds + " Again.");

        // Act
        auto const verdict = detector.check();

        // Assert
        EXPECT_EQ(verdict, ObservationStallDetector::Verdict::Escalate);
        EXPECT_EQ(detector.reason(), ObservationStallDetector::Reason::NearDuplicateCycle);
    }

    TEST(ObservationStallDetector, NoProgressToolWindow_ManyCallsFewSignatures_Escalates)
    {
        // Arrange: twelve read-only calls that never repeat five times exactly but cycle
        // through only three argument sets
        ObservationStallDetector detector{5};
        for (int i = 0; i < 12; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", i % 3}});
        }

        // Act
        auto const verdict = detector.check();

        // Assert
        EXPECT_EQ(verdict, ObservationStallDetector::Verdict::Escalate);
        EXPECT_EQ(detector.reason(), ObservationStallDetector::Reason::NoProgress);
    }

    TEST(ObservationStallDetector, NoProgressToolWindow_MutationResets)
    {
        // Arrange: churn, then a mutation, then a short new streak
        ObservationStallDetector detector{5};
        for (int i = 0; i < 10; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", i % 2}});
        }
        detector.noteMutation();
        for (int i = 0; i < 4; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", i % 2}});
        }

        // Assert
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    TEST(ObservationStallDetector, NoProgressToolWindow_RepeatedResults_Escalates)
    {
        // Arrange: twelve distinct calls whose results carry only two distinct values
        ObservationStallDetector detector{5};
        for (int i = 0; i < 12; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", i}});
            detector.observeToolResult("inspect", {{"areaMm2", i % 2}});
        }

        // Act
        auto const verdict = detector.check();

        // Assert
        EXPECT_EQ(verdict, ObservationStallDetector::Verdict::Escalate);
        EXPECT_EQ(detector.reason(), ObservationStallDetector::Reason::NoProgress);
    }

    TEST(ObservationStallDetector, NoProgressToolWindow_NovelResults_NoEscalation)
    {
        // Arrange: twelve distinct calls, each returning new information
        ObservationStallDetector detector{5};
        for (int i = 0; i < 12; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", i}});
            detector.observeToolResult("inspect", {{"areaMm2", i}});
        }

        // Assert
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
    }

    TEST(ObservationStallDetector, Mutation_ClearsNearDuplicateHistory)
    {
        // Arrange: a pending paraphrase streak, then a mutation
        ObservationStallDetector detector{5};
        detector.observeText(nearDuplicateBase);
        detector.observeText(nearDuplicateBase + " Rechecking.");
        detector.observeText(nearDuplicateBase + " Rechecking once more.");
        detector.noteMutation();
        detector.observeText(nearDuplicateBase + " Rechecking yet again.");

        // Assert: the history is gone, so one block cannot extend the old streak
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
        EXPECT_EQ(detector.reason(), ObservationStallDetector::Reason::None);
    }

    TEST(ObservationStallDetector, Escalation_ClearsNearDuplicateStreak)
    {
        // Arrange: trigger once
        ObservationStallDetector detector{5};
        detector.observeText(nearDuplicateBase);
        detector.observeText(nearDuplicateBase + " Rechecking.");
        detector.observeText(nearDuplicateBase + " Rechecking once more.");
        detector.observeText(nearDuplicateBase + " Rechecking yet again.");
        ASSERT_EQ(detector.check(), ObservationStallDetector::Verdict::Escalate);

        // Act: escalate, then build the same streak again
        detector.noteEscalation();
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
        detector.observeText(nearDuplicateBase + " Trying.");
        detector.observeText(nearDuplicateBase + " Trying again.");
        detector.observeText(nearDuplicateBase + " Trying once more.");
        detector.observeText(nearDuplicateBase + " Trying yet again.");

        // Assert: the streak is detected again and the escalation memory survives
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::Escalate);
        EXPECT_TRUE(detector.hasEscalated());
    }

    TEST(ObservationStallDetector, ZeroThreshold_DisablesNewDetectors)
    {
        // Arrange: every new signal would fire with a non-zero threshold
        ObservationStallDetector detector{0};
        for (int i = 0; i < 6; ++i)
        {
            detector.observeText(nearDuplicateBase + " Rechecking.");
        }
        for (int i = 0; i < 20; ++i)
        {
            detector.observeToolCall("inspect", {{"offsetMm", i % 2}});
            detector.observeToolResult("inspect", {{"areaMm2", i % 2}});
        }

        // Assert
        EXPECT_EQ(detector.check(), ObservationStallDetector::Verdict::None);
        EXPECT_EQ(detector.reason(), ObservationStallDetector::Reason::None);
    }

    TEST(AgentLoop, Run_RepeatedFailingToolCall_AnnotatesTheResult)
    {
        // Arrange: a model that re-issues the exact same failing call three times
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"inspect", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &)
          { return nlohmann::json{{"success", false}, {"error", "boom"}}; });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 3; ++i)
        {
            provider.responses.push(
              CompletionResponse{"Checking",
                                 {ToolCall{"c" + std::to_string(i), "inspect", {{"offsetMm", 2}}}},
                                 "tool_calls",
                                 true,
                                 ""});
        }

        Conversation conv;
        conv.appendUserText("Check it");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.stallRepeatThreshold = 0; // isolate the failure-repeat annotation
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(
          loop.run(conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel));

        // Assert: the third identical failure carries an explicit warning
        EXPECT_GE(res.toolCalls, 3u);
        ASSERT_GE(provider.capturedRequests.size(), 3u);
        bool annotated = false;
        for (auto const & message : provider.capturedRequests[2].messages)
        {
            for (auto const & part : message.parts)
            {
                auto const * toolResult = std::get_if<ToolResult>(&part);
                if (toolResult == nullptr)
                {
                    continue;
                }
                auto const text = toolResult->value.dump();
                if (text.find("repeatFailureCount") != std::string::npos
                    && text.find("cannot succeed") != std::string::npos)
                {
                    annotated = true;
                }
            }
        }
        EXPECT_TRUE(annotated);
    }

    TEST(AgentLoop, Run_VaryingToolCalls_NoStallEscalation)
    {
        // Arrange: a model that keeps changing what it inspects
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"inspect", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 10; ++i)
        {
            provider.responses.push(CompletionResponse{
              "Step " + std::to_string(i),
              {ToolCall{"c" + std::to_string(i), "inspect", {{"offsetMm", i}}}},
              "tool_calls",
              true,
              ""});
        }
        provider.responses.push(CompletionResponse{
          "All done", {ToolCall{"cf", "finish_design", {}}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Check the vase");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 20;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert: progress ends the run with no stall bookkeeping
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.stallEscalations, 0u);
        EXPECT_FALSE(res.stallBlocked);
    }

    TEST(AgentLoop, Run_MutatingCallResetsStallStreaks)
    {
        // Arrange: alternating inspect / edit never repeats an observation five times
        tools::ToolRegistry registry;
        registry.registerSyncTool(
          {"inspect", "Inspect", {{"type", "object"}}, tools::ToolPolicy::ReadOnly},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        registry.registerSyncTool(
          {"edit", "Edit", {{"type", "object"}}, tools::ToolPolicy::ModelModification},
          [](nlohmann::json const &) { return nlohmann::json{{"success", true}}; });
        bool finished = false;
        registry.registerSyncTool(
          {"finish_design", "Finish", {{"type", "object"}}, tools::ToolPolicy::DesignGraphModification},
          [&](nlohmann::json const &) {
              finished = true;
              return nlohmann::json{{"success", true}};
          });
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 8; ++i)
        {
            provider.responses.push(CompletionResponse{
              "Inspecting", {ToolCall{"i" + std::to_string(i), "inspect", {}}}, "tool_calls", true,
              ""});
            provider.responses.push(CompletionResponse{
              "Editing", {ToolCall{"e" + std::to_string(i), "edit", {}}}, "tool_calls", true, ""});
        }
        provider.responses.push(CompletionResponse{
          "All done", {ToolCall{"cf", "finish_design", {}}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Iterate");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy;
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 20;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv, provider, registry, executor, ctxBuilder, policy, queue, limits, cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert: the mutating calls keep resetting the streak, so no stall is reported
        EXPECT_TRUE(res.completed);
        EXPECT_EQ(res.stallEscalations, 0u);
        EXPECT_FALSE(res.stallBlocked);
    }

    TEST(AgentLoop, Run_AutonomousModelTurnLimit_WarnsWithGraceAndDoesNotPause)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registerPingAndFinish(registry, finished);
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Turn 1", {ToolCall{"c1", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Turn 2", {ToolCall{"c2", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Finish", {ToolCall{"c3", "finish_design", {}}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Design autonomously");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 2;
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; },
                          .runControl = &runControl}));

        // Assert
        EXPECT_FALSE(limitEvent(queue).has_value());
        EXPECT_FALSE(runControl.isPaused());
        EXPECT_TRUE(res.completed) << res.error;
        EXPECT_TRUE(finished);
        EXPECT_EQ(res.modelTurns, 3u);
        ASSERT_GE(provider.capturedRequests.size(), 3u);
        bool sawGraceWarning = false;
        for (auto const & msg : provider.capturedRequests[2].messages)
        {
            if (messageText(msg).find("WARNING: You have reached the model turns limit")
                != std::string::npos)
            {
                sawGraceWarning = true;
            }
        }
        EXPECT_TRUE(sawGraceWarning);
    }

    TEST(AgentLoop, Run_AutonomousModelTurnLimit_StopsCleanlyAfterGraceExhausted)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registerPingAndFinish(registry, finished);
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        for (int i = 0; i < 10; ++i)
        {
            provider.responses.push(CompletionResponse{
              "Turn", {ToolCall{"c" + std::to_string(i), "ping", {}}}, "tool_calls", true, ""});
        }

        Conversation conv;
        conv.appendUserText("Loop forever");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 2;
        limits.stallRepeatThreshold = 0;
        io::CancellationToken cancel;
        AgentRunControl runControl;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; },
                          .runControl = &runControl}));

        // Assert: 2 initial turns + 2 grace turns, then clean failure without pausing
        EXPECT_FALSE(limitEvent(queue).has_value());
        EXPECT_FALSE(runControl.isPaused());
        EXPECT_FALSE(res.completed);
        EXPECT_FALSE(res.error.empty());
        EXPECT_EQ(res.modelTurns, 4u);
    }

    TEST(AgentLoop, Run_ApproachingBudget_InjectsProactiveBudgetWarning)
    {
        // Arrange
        tools::ToolRegistry registry;
        bool finished = false;
        registerPingAndFinish(registry, finished);
        tools::ToolExecutor executor(registry);

        ScriptedProvider provider;
        provider.responses.push(
          CompletionResponse{"Turn 1", {ToolCall{"c1", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Turn 2", {ToolCall{"c2", "ping", {}}}, "tool_calls", true, ""});
        provider.responses.push(
          CompletionResponse{"Turn 3", {ToolCall{"c3", "finish_design", {}}}, "tool_calls", true, ""});

        Conversation conv;
        conv.appendUserText("Work within budget");
        ContextBuilder ctxBuilder;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, PrivacySettings{});
        AgentEventQueue queue;
        AgentLimits limits;
        limits.maxModelTurns = 4;
        io::CancellationToken cancel;
        AgentLoop loop;

        // Act
        auto const res = coro::sync_wait(loop.run(
          conv,
          provider,
          registry,
          executor,
          ctxBuilder,
          policy,
          queue,
          limits,
          cancel,
          AgentRunOptions{.isDesignComplete = [&]() { return finished; }}));

        // Assert: turn 1 (0/4 used) has no warning; turn 3 (2/4 used, 2 left) has BUDGET WARNING
        EXPECT_TRUE(res.completed);
        ASSERT_EQ(provider.capturedRequests.size(), 3u);
        EXPECT_EQ(messageText(provider.capturedRequests[0].messages.back()).find("BUDGET WARNING"),
                  std::string::npos);
        EXPECT_NE(messageText(provider.capturedRequests[2].messages.back()).find("BUDGET WARNING"),
                  std::string::npos);
    }

    TEST(AgentLoop, InheritUnlimited_ClearsViewportReviewsWhenRunUnlimited)
    {
        AgentLimits runLimits;
        runLimits.maxModelTurns = 0;
        runLimits.maxToolCalls = 0;
        runLimits.maxViewportReviews = 0;
        runLimits.maxWallTime = std::chrono::milliseconds(0);

        AgentLimits nested;
        nested.maxModelTurns = 6;
        nested.maxToolCalls = 24;
        nested.maxViewportReviews = 8;
        nested.maxWallTime = std::chrono::minutes(3);

        inheritUnlimited(nested, runLimits);

        EXPECT_EQ(nested.maxModelTurns, 0);
        EXPECT_EQ(nested.maxToolCalls, 0u);
        EXPECT_EQ(nested.maxViewportReviews, 0u);
        EXPECT_EQ(nested.maxWallTime.count(), 0);
    }
} // namespace gladius::agent::tests

#include "agent/ContextBuilder.h"
#include "agent/Conversation.h"
#include "agent/PermissionPolicy.h"
#include "agent/PrivacyFilter.h"
#include "tools/ToolRegistry.h"

#include <gtest/gtest.h>

#include <lodepng.h>

#include <string>
#include <vector>

namespace agent::tests
{
    namespace
    {
        using gladius::agent::AutonomyLevel;
        using gladius::agent::ContextBuilder;
        using gladius::agent::Conversation;
        using gladius::agent::DesignContextSnapshot;
        using gladius::agent::PrivacySettings;
        using gladius::tools::ToolRegistry;

        [[nodiscard]] DesignContextSnapshot makeSnapshot(std::string const & todoState)
        {
            DesignContextSnapshot snap;
            snap.autonomy = AutonomyLevel::WorkAutonomously;
            snap.designPhase = "BuildModel";
            snap.requirementsSummary = "- r1 [geometry, mandatory, AI-derived] \"sphere r=5mm\"\n";
            snap.designGraphSummary = "functions: helper_sphere_9\n";
            snap.todoSummary = todoState;
            return snap;
        }

        /// @brief A real PNG of the given size, so the estimator reads dimensions off the header
        [[nodiscard]] std::vector<std::byte> makePng(unsigned width, unsigned height)
        {
            std::vector<unsigned char> rgba(
              static_cast<std::size_t>(width) * height * 4u, static_cast<unsigned char>(128));
            std::vector<unsigned char> png;
            lodepng::State state;
            state.encoder.zlibsettings.btype = 0;
            state.encoder.zlibsettings.use_lz77 = 0;
            state.encoder.auto_convert = 0;
            state.info_raw.colortype = LCT_RGBA;
            state.info_raw.bitdepth = 8;
            state.info_png.color.colortype = LCT_RGBA;
            state.info_png.color.bitdepth = 8;
            lodepng::encode(png, rgba, width, height, state);
            std::vector<std::byte> bytes(png.size());
            for (std::size_t i = 0; i < png.size(); ++i)
            {
                bytes[i] = static_cast<std::byte>(png[i]);
            }
            return bytes;
        }

        /// @brief Byte-level signature of one message's content parts
        [[nodiscard]] std::string partsSignature(gladius::agent::Message const & msg)
        {
            nlohmann::json arr = nlohmann::json::array();
            for (auto const & part : msg.parts)
            {
                if (auto const * text = std::get_if<gladius::agent::TextContent>(&part))
                {
                    arr.push_back({{"t", "text"}, {"v", text->text}});
                }
                else if (auto const * image = std::get_if<gladius::agent::ImageContent>(&part))
                {
                    std::string hex;
                    for (auto const byte : image->data)
                    {
                        auto const value = static_cast<unsigned int>(byte);
                        hex += "0123456789abcdef"[value >> 4];
                        hex += "0123456789abcdef"[value & 0xFu];
                    }
                    arr.push_back({{"t", "image"}, {"v", hex}, {"m", image->mimeType}});
                }
                else if (auto const * call = std::get_if<gladius::agent::ToolCall>(&part))
                {
                    arr.push_back({{"t", "call"}, {"id", call->id}, {"n", call->name},
                                   {"a", call->arguments}});
                }
                else if (auto const * result = std::get_if<gladius::agent::ToolResult>(&part))
                {
                    arr.push_back({{"t", "result"}, {"id", result->callId}, {"v", result->value}});
                }
            }
            return arr.dump();
        }

        [[nodiscard]] std::string liveContextText(
          gladius::agent::CompletionRequest const & request, std::size_t index)
        {
            auto const & msg = request.messages[index];
            std::string out;
            for (auto const & part : msg.parts)
            {
                if (auto const * text = std::get_if<gladius::agent::TextContent>(&part))
                {
                    out += text->text;
                }
            }
            return out;
        }
    } // namespace

    namespace
{
gladius::agent::ToolCall makeCall(std::string id)
{
    gladius::agent::ToolCall call;
    call.id = std::move(id);
    call.name = "tool";
    return call;
}
} // namespace

TEST(ContextBuilder, Build_VolatileSnapshotChanges_SystemPromptIsByteIdentical)
    {
        // Arrange: two snapshots that differ only in state that changes every turn
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Make a sphere with a 5mm radius.");
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        auto const first = builder.build(conversation, registry, privacy, makeSnapshot("0/5 done"));
        auto const second
          = builder.build(conversation, registry, privacy, makeSnapshot("5/5 done, phase Complete"));

        // Assert: the cached prefix must not move, otherwise the provider re-prefills everything
        EXPECT_EQ(first.systemPrompt, second.systemPrompt);
        EXPECT_EQ(first.messages.size(), second.messages.size());
    }

    TEST(ContextBuilder, Build_VolatileSnapshot_LandsInFinalUserMessage)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Make a sphere with a 5mm radius.");
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        auto const request = builder.build(conversation, registry, privacy, makeSnapshot("2/5 done"));

        // Assert: the live state is the last message, so it extends the cache instead of breaking it
        auto const lastIndex = request.messages.size() - 1;
        ASSERT_EQ(request.messages[lastIndex].role, gladius::agent::MessageRole::User);
        auto const live = liveContextText(request, lastIndex);
        EXPECT_NE(live.find("2/5 done"), std::string::npos);
        EXPECT_NE(live.find("BuildModel"), std::string::npos);
        EXPECT_NE(live.find("sphere r=5mm"), std::string::npos);
        EXPECT_NE(live.find("helper_sphere_9"), std::string::npos);
        EXPECT_EQ(request.systemPrompt.find("2/5 done"), std::string::npos);
        EXPECT_EQ(request.systemPrompt.find("helper_sphere_9"), std::string::npos);
    }

    TEST(ContextBuilder, Build_NoSnapshot_LiveContextMessageIsStillLast)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Make a sphere.");
        conversation.appendAssistant("done", {});
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        auto const request = builder.build(conversation, registry, privacy, {});

        // Assert
        EXPECT_EQ(request.messages.size(), 3u);
        EXPECT_EQ(request.messages.back().role, gladius::agent::MessageRole::User);
    }

    TEST(ContextBuilder, Build_MultipleTurns_SystemPromptNeverChanges)
    {
        // Arrange: mimic a run where todos, phase and knowledge all grow
        ContextBuilder builder;
        Conversation conversation;
        ToolRegistry registry;
        PrivacySettings privacy;
        std::string systemPrompt;

        // Act / Assert
        for (std::size_t turn = 0; turn < 6; ++turn)
        {
            conversation.appendUserText("step " + std::to_string(turn));
            conversation.appendAssistant("did step " + std::to_string(turn), {});
            auto const snap = makeSnapshot(std::to_string(turn) + "/6 done");
            auto const request = builder.build(conversation, registry, privacy, snap);
            if (turn == 0)
            {
                systemPrompt = request.systemPrompt;
            }
            else
            {
                EXPECT_EQ(request.systemPrompt, systemPrompt) << "turn " << turn;
            }
        }
    }

    TEST(ContextBuilder, Build_WithLiveContext_ExcludesItFromConversationMessageCount)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Make a sphere.");
        conversation.appendAssistant("done", {});
        ToolRegistry registry;

        // Act
        DesignContextSnapshot snap;
        snap.designPhase = "BuildModel";
        auto const request = builder.build(conversation, registry, PrivacySettings{}, snap);

        // Assert: the provider may only put a cache breakpoint on bytes that repeat next turn, so
        // the regenerated CURRENT STATE block must sit past the counted conversation prefix.
        EXPECT_EQ(request.conversationMessages, conversation.size());
        EXPECT_EQ(request.messages.size(), conversation.size() + 1u);
        EXPECT_NE(partsSignature(request.messages.back()).find("CURRENT STATE"), std::string::npos);
    }

    TEST(ContextBuilder, Steering_PrefixThroughLastConversationMessageIsByteIdentical)
    {
        // Arrange: a run that gets steered between turns, the case the cache has to survive
        ContextBuilder builder;
        Conversation conversation;
        ToolRegistry registry;
        PrivacySettings privacy;
        conversation.appendUserText("Design a lamp");

        DesignContextSnapshot snap;
        snap.designPhase = "ClarifyRequirements";
        auto const before = builder.build(conversation, registry, privacy, snap);
        std::vector<std::string> beforePrefix;
        for (std::size_t i = 0; i < before.conversationMessages; ++i)
        {
            beforePrefix.push_back(partsSignature(before.messages[i]));
        }

        // Act: the loop appends the steer as an ordinary user message, then rebuilds
        conversation.appendUserText("[USER STEERING MESSAGE] make the base wider");
        snap.designPhase = "BuildModel";
        snap.todoSummary = "- [done] sketch\n";
        auto const after = builder.build(conversation, registry, privacy, snap);

        // Assert: the whole cached prefix is unchanged, only the tail is new
        ASSERT_GT(after.conversationMessages, before.conversationMessages);
        for (std::size_t i = 0; i < beforePrefix.size(); ++i)
        {
            EXPECT_EQ(partsSignature(after.messages[i]), beforePrefix[i]) << "message " << i;
        }
        EXPECT_EQ(after.systemPrompt, before.systemPrompt);
        EXPECT_NE(partsSignature(after.messages[before.conversationMessages])
                    .find("make the base wider"),
                  std::string::npos);
    }

    TEST(ContextBuilder, HistoryPolicy_SentMessagesAreNeverRewritten)
    {
        // Arrange: a growing conversation with tool results and captures, the situation in which a
        // sliding window used to compact the oldest parts in place
        ContextBuilder builder;
        Conversation conversation;
        ToolRegistry registry;
        PrivacySettings privacy;
        std::vector<std::byte> const image{std::byte{0xAA}, std::byte{0xBB}};

        std::vector<std::string> previousSent;
        std::size_t const turns = 20;
        for (std::size_t turn = 0; turn < turns; ++turn)
        {
            conversation.appendAssistant("call", {makeCall("id" + std::to_string(turn))});
            conversation.appendToolResult("id" + std::to_string(turn),
                                          {{"success", true}, {"payload", std::string(300, 'x')}});
            if (turn % 4 == 0)
            {
                conversation.appendUserImage(std::vector<std::byte>(image), "image/png");
            }

            // Act
            auto const request = builder.build(conversation, registry, privacy, {});
            std::vector<std::string> sent;
            sent.reserve(request.messages.size());
            for (auto const & msg : request.messages)
            {
                sent.push_back(partsSignature(msg));
            }

            // Assert: everything the previous turn already sent must still be there, byte for byte,
            // in the same order. Anything else and the endpoint re-prefills the whole conversation.
            ASSERT_GE(sent.size(), previousSent.size()) << "turn " << turn;
            for (std::size_t i = 0; i < previousSent.size(); ++i)
            {
                EXPECT_EQ(sent[i], previousSent[i]) << "message " << i << " of turn " << turn
                                                    << " was rewritten";
            }
            // The live-state message is the varying block and must be last.
            sent.pop_back();
            previousSent = std::move(sent);
        }
    }

    TEST(ContextBuilder, HistoryPolicy_CapturesAndResultsStayVerbatim)
    {
        // Arrange: more captures and results than any keep window would allow
        ContextBuilder builder;
        Conversation conversation;
        std::vector<std::byte> const image{std::byte{1}, std::byte{2}};
        for (int i = 0; i < 4; ++i)
        {
            conversation.appendUserImage(std::vector<std::byte>(image), "image/png");
            conversation.appendAssistant("call", {makeCall("id" + std::to_string(i))});
            conversation.appendToolResult("id" + std::to_string(i), {{"success", true}, {"v", i}});
        }
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        // Assert: nothing is compacted or stubbed, because rewriting sent bytes costs the prompt cache
        std::size_t images = 0;
        std::size_t stubs = 0;
        for (auto const & msg : request.messages)
        {
            for (auto const & part : msg.parts)
            {
                if (std::holds_alternative<gladius::agent::ImageContent>(part))
                {
                    ++images;
                }
                if (auto const * result = std::get_if<gladius::agent::ToolResult>(&part))
                {
                    EXPECT_FALSE(result->value.contains("compacted"));
                }
                if (auto const * text = std::get_if<gladius::agent::TextContent>(&part))
                {
                    stubs += text->text.find("dropped") != std::string::npos ? 1u : 0u;
                }
            }
        }
        EXPECT_EQ(images, 4u);
        EXPECT_EQ(stats.imagesKept, 4u);
        EXPECT_EQ(stubs, 0u);
    }

    TEST(ContextBuilder, HistoryPolicy_BudgetPrunesWholeExchangesFromTheFront)
    {
        // Arrange: a history well past the budget
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 12;
        policy.pruneChunkMessages = 8;
        builder.setContextPolicy(policy);

        Conversation conversation;
        std::vector<std::string> allIds;
        for (int i = 0; i < 10; ++i)
        {
            std::string const id = "id" + std::to_string(i);
            allIds.push_back(id);
            conversation.appendAssistant("call", {makeCall(id)});
            conversation.appendToolResult(id, {{"success", true}, {"v", i}});
        }
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        // Assert: old exchanges are dropped whole, never half, and never rewritten
        EXPECT_GT(stats.messagesPruned, 0u);
        EXPECT_LT(stats.messagesSent, conversation.size());

        std::vector<std::string> keptResults;
        std::size_t toolCalls = 0;
        for (auto const & msg : request.messages)
        {
            for (auto const & part : msg.parts)
            {
                if (auto const * call = std::get_if<gladius::agent::ToolCall>(&part))
                {
                    ++toolCalls;
                    keptResults.push_back(call->id);
                }
                if (auto const * result = std::get_if<gladius::agent::ToolResult>(&part))
                {
                    EXPECT_FALSE(result->value.contains("compacted"));
                    EXPECT_FALSE(keptResults.empty()) << "tool result sent without its call";
                    EXPECT_EQ(keptResults.back(), result->callId)
                      << "tool result separated from its call";
                }
            }
        }

        // The newest exchange survives, otherwise the model loses what it just did
        ASSERT_FALSE(request.messages.empty());
        EXPECT_TRUE(std::any_of(
          request.messages.begin(), request.messages.end(),
          [&](gladius::agent::Message const & msg)
          {
              return std::any_of(msg.parts.begin(), msg.parts.end(),
                                 [&](gladius::agent::Content const & part)
                                 {
                                     auto const * r = std::get_if<gladius::agent::ToolResult>(&part);
                                     return r != nullptr && r->callId == allIds.back();
                                 });
          }));
    }

    TEST(ContextBuilder, HistoryPolicy_UnlimitedBudgetKeepsEverything)
    {
        // Arrange
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        builder.setContextPolicy(policy);
        Conversation conversation;
        for (int i = 0; i < 40; ++i)
        {
            conversation.appendAssistant("call", {makeCall("id" + std::to_string(i))});
            conversation.appendToolResult("id" + std::to_string(i), {{"success", true}});
        }
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        gladius::agent::ContextBuildStats stats;
        (void)builder.build(conversation, registry, privacy, {}, &stats);

        // Assert
        EXPECT_EQ(stats.messagesPruned, 0u);
        EXPECT_EQ(stats.messagesSent, conversation.size());
    }

    TEST(ContextBuilder, PrivacyStillApplies_ImagesFilteredOut)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserImage(std::vector<std::byte>{std::byte{1}}, "image/png");
        ToolRegistry registry;
        PrivacySettings privacy;
        privacy.allowViewportImages = false;
        privacy.allowReferenceImages = false;

        // Act
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        // Assert
        EXPECT_EQ(stats.imagesKept, 0u);
        for (auto const & msg : request.messages)
        {
            for (auto const & part : msg.parts)
            {
                EXPECT_FALSE(std::holds_alternative<gladius::agent::ImageContent>(part));
            }
        }
    }

    TEST(ContextBuilder, AgentRoleName_IsStableLowercaseIdentifier)
    {
        // Arrange / Act
        auto const defaultName = gladius::agent::agentRoleName(gladius::agent::AgentRole::Default);
        auto const componentName = gladius::agent::agentRoleName(gladius::agent::AgentRole::Component);

        // Assert: names are trace fields, so they must be lowercase and distinct
        EXPECT_STREQ(defaultName, "default");
        EXPECT_STREQ(componentName, "component");
        EXPECT_STREQ(gladius::agent::agentRoleName(gladius::agent::AgentRole::Requirements), "requirements");
        EXPECT_STREQ(gladius::agent::agentRoleName(gladius::agent::AgentRole::Decomposition), "decomposition");
        EXPECT_STREQ(gladius::agent::agentRoleName(gladius::agent::AgentRole::Review), "review");
    }

    TEST(ContextBuilder, ScopedSnapshot_RendersSubtreeSummary)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Model the rim only.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto scoped = makeSnapshot("0/5 done");
        scoped.scopeNodeId = "n3";
        scoped.subtreeSummary = "- n3 Rim (Function, Proposed)\n  variant v7 Outer spoke\n";

        // Act
        auto const request = builder.build(conversation, registry, privacy, scoped);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert
        EXPECT_NE(live.find("Your component subtree:"), std::string::npos);
        EXPECT_NE(live.find("variant v7 Outer spoke"), std::string::npos);
    }

    TEST(ContextBuilder, ScopedSnapshot_RendersAssignedVariant)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Model the rim only.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto scoped = makeSnapshot("0/5 done");
        scoped.scopeNodeId = "n3";
        scoped.assignedVariantSummary = "v7 (Outer spoke)";

        // Act
        auto const request = builder.build(conversation, registry, privacy, scoped);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: the designer knows which alternative to model
        EXPECT_NE(live.find("Assigned variant: v7 (Outer spoke)"), std::string::npos);
        EXPECT_NE(live.find("Implement only this variant"), std::string::npos);

        // Unscoped runs never see a variant assignment
        auto const unscoped =
          builder.build(conversation, registry, privacy, makeSnapshot("0/5 done"));
        EXPECT_EQ(liveContextText(unscoped, unscoped.messages.size() - 1).find("Assigned variant"),
                  std::string::npos);
    }

    TEST(ContextBuilder, ScopedSnapshot_RendersGoalAndAddressedRequirements)
    {
        // Arrange: a leaf that must know the user intent behind its scoped node
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Model the rim only.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto scoped = makeSnapshot("0/5 done");
        scoped.scopeNodeId = "n3";
        scoped.goalSummary = "Design a 4x8 LEGO brick";
        scoped.componentRequirementsSummary =
          "- req_2 [functional, mandatory, AI-derived]: body envelope 64 x 32 x 9.6 mm\n";
        scoped.functionInventorySummary = "- 4: box(b: vec3, pos: vec3) -> float\n";

        // Act
        auto const request = builder.build(conversation, registry, privacy, scoped);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: the goal and the requirement provenance reach the leaf, unlike before
        EXPECT_NE(live.find("User goal (source of truth): Design a 4x8 LEGO brick"), std::string::npos);
        EXPECT_NE(live.find("Requirements for this component"), std::string::npos);
        EXPECT_NE(live.find("req_2"), std::string::npos);
        EXPECT_NE(live.find("AI-derived"), std::string::npos);
        EXPECT_NE(live.find("body envelope 64 x 32 x 9.6 mm"), std::string::npos);
        // The compact inventory names what already exists without the full program listing
        EXPECT_NE(live.find("Functions already in the document"), std::string::npos);
        EXPECT_NE(live.find("box(b: vec3, pos: vec3) -> float"), std::string::npos);
    }

    TEST(ContextBuilder, LiveContext_PrioritizesUserGoalOverAiDerivedRequirements)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Create only a sphere with a 5 mm radius.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto snapshot = makeSnapshot("0/2 done");
        snapshot.goalSummary = "Create only a sphere with a 5 mm radius.";
        snapshot.requirementsSummary =
          "- req_1 [geometry, mandatory, AI-derived] \"Add a gyroid lattice\"\n";
        snapshot.designPlanSummary = "working plan";

        // Act
        auto const request = builder.build(conversation, registry, privacy, snapshot);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert
        EXPECT_NE(live.find("User goal (source of truth): Create only a sphere with a 5 mm radius."),
                  std::string::npos);
        EXPECT_NE(live.find("AI-derived entries are not user-stated"), std::string::npos);
        EXPECT_NE(live.find("Do not implement an unsupported or conflicting AI-derived criterion"),
                  std::string::npos);
        EXPECT_NE(live.find("working plan; subordinate to the User goal"), std::string::npos);
        EXPECT_NE(request.systemPrompt.find("must never become requirements or acceptance criteria"),
                  std::string::npos);
    }

    TEST(ContextBuilder, ScopedSnapshot_ShowOnlyAssignedChecklist)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Model the rim only.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto scoped = makeSnapshot("2/9 done");
        scoped.scopeNodeId = "n3";
        scoped.assignedChecklistSummary = "- [ ] tread period 2mm\n- [x] bore diameter 4.8mm\n";

        // Act
        auto const request = builder.build(conversation, registry, privacy, scoped);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: own criteria in, orchestrator plan out
        EXPECT_NE(live.find("Assigned acceptance checklist"), std::string::npos);
        EXPECT_NE(live.find("tread period 2mm"), std::string::npos);
        EXPECT_EQ(live.find("2/9 done"), std::string::npos) << "orchestrator todos must be withheld";
    }

    TEST(ContextBuilder, ManufacturingConstraints_StayOutOfTheStaticSystemPrompt)
    {
        // Arrange: the constraints change mid-run when the agent picks a process
        ContextBuilder builder;
        ToolRegistry registry;
        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        PrivacySettings privacy;
        auto snapshot = makeSnapshot("0/5 done");
        snapshot.manufacturingConstraints = "Active DfAM rule set: fdm-default";

        // Act
        auto const request = builder.build(conversation, registry, privacy, snapshot);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: the system prompt stays byte-constant, the constraints are live state
        EXPECT_EQ(request.systemPrompt.find("Active DfAM rule set"), std::string::npos);
        EXPECT_NE(live.find("Active DfAM rule set"), std::string::npos);
    }

    TEST(ContextBuilder, LiveContext_DesignPlan_RendersCardOutsideSystemPrompt)
    {
        // Arrange: the plan changes only when it is amended, so it is live state like the todos
        ContextBuilder builder;
        ToolRegistry registry;
        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        PrivacySettings privacy;
        auto snapshot = makeSnapshot("1/3 done");
        snapshot.designPlanSummary =
          "active milestone 2/3 (1 done)\n  Active: m2 Studs\n  Done when: pitch 8 mm\n"
          "  Already rejected: solid brick -> fails fill_fraction";

        // Act
        auto const request = builder.build(conversation, registry, privacy, snapshot);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert
        EXPECT_NE(live.find("DESIGN PLAN"), std::string::npos);
        EXPECT_NE(live.find("m2 Studs"), std::string::npos);
        EXPECT_NE(live.find("solid brick"), std::string::npos);
        EXPECT_EQ(request.systemPrompt.find("m2 Studs"), std::string::npos);
    }

    TEST(ContextBuilder, DefaultRolePrompt_LegacyOverloadIsByteIdentical)
    {
        // Arrange / Act: the monolithic prompt is what the existing cache and bench baselines were
        // recorded against, so the role overload must not change it
        auto const legacy = ContextBuilder::defaultSystemPrompt(false);
        auto const viaRole = ContextBuilder::defaultSystemPrompt(gladius::agent::RolePrompt{});
        auto const legacyGeometry = ContextBuilder::defaultSystemPrompt(true);
        auto const geometryViaRole
          = ContextBuilder::defaultSystemPrompt(gladius::agent::RolePrompt{
            gladius::agent::AgentRole::Default, true});

        // Assert
        EXPECT_EQ(legacy, viaRole);
        EXPECT_EQ(legacyGeometry, geometryViaRole);
    }

    TEST(ContextBuilder, RolePrompts_MentionOptionalMultiPartUseCasesAndActivePreviewTarget)
    {
        // Arrange / Act
        auto const fullPrompt = ContextBuilder::defaultSystemPrompt(false);
        auto const geometryPrompt = ContextBuilder::defaultSystemPrompt(true);
        auto const decompPrompt = ContextBuilder::defaultSystemPrompt(
          gladius::agent::RolePrompt{gladius::agent::AgentRole::Decomposition, false});
        auto const componentPrompt = ContextBuilder::defaultSystemPrompt(
          gladius::agent::RolePrompt{gladius::agent::AgentRole::Component, false});
        auto const poPrompt = ContextBuilder::defaultSystemPrompt(
          gladius::agent::RolePrompt{gladius::agent::AgentRole::ProductOwner, false});
        auto const reviewPrompt = ContextBuilder::defaultSystemPrompt(
          gladius::agent::RolePrompt{gladius::agent::AgentRole::Review, false});

        // Assert: Use Case A (testbed + remove_part) and Use Case B (printability gate)
        EXPECT_NE(fullPrompt.find("testbed"), std::string::npos);
        EXPECT_NE(fullPrompt.find("remove_part"), std::string::npos);
        EXPECT_NE(fullPrompt.find("printability"), std::string::npos);
        EXPECT_NE(fullPrompt.find("activePreviewTarget"), std::string::npos);

        EXPECT_NE(geometryPrompt.find("testbed"), std::string::npos);
        EXPECT_NE(geometryPrompt.find("remove_part"), std::string::npos);
        EXPECT_NE(geometryPrompt.find("printability"), std::string::npos);
        EXPECT_NE(geometryPrompt.find("activePreviewTarget"), std::string::npos);

        EXPECT_NE(decompPrompt.find("separate"), std::string::npos);
        EXPECT_NE(decompPrompt.find("printability"), std::string::npos);

        EXPECT_NE(componentPrompt.find("activePreviewTarget"), std::string::npos);
        EXPECT_NE(componentPrompt.find("set_preview_target"), std::string::npos);

        EXPECT_NE(poPrompt.find("Full Document"), std::string::npos);
        EXPECT_NE(poPrompt.find("separately printable"), std::string::npos);
        EXPECT_NE(poPrompt.find("set_preview_target"), std::string::npos);

        EXPECT_NE(reviewPrompt.find("activePreviewTarget"), std::string::npos);
    }

    TEST(ContextBuilder, RolePrompts_AreDistinctAndNameTheirCompletionMechanism)
    {
        using gladius::agent::AgentRole;
        using gladius::agent::RolePrompt;

        // Arrange / Act
        std::vector<std::string> prompts;
        for (auto const role : {AgentRole::Requirements,
                                AgentRole::Decomposition,
                                AgentRole::Component,
                                AgentRole::Review})
        {
            prompts.push_back(ContextBuilder::defaultSystemPrompt(RolePrompt{role, false}));
        }

        // Assert: one prompt per role, with no contradictory instruction to call the orchestrator's tool
        for (std::size_t i = 0; i < prompts.size(); ++i)
        {
            EXPECT_EQ(prompts[i].find("Never call finish_design"), std::string::npos);
            EXPECT_EQ(prompts[i].find("get_function_snippet"), std::string::npos);
            for (std::size_t j = i + 1; j < prompts.size(); ++j)
            {
                EXPECT_NE(prompts[i], prompts[j]);
            }
        }
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::Requirements).find("report_subtask"),
                  std::string::npos);
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::Decomposition).find("report_subtask"),
                  std::string::npos);
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::Component).find("report_component"),
                  std::string::npos);
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::Review).find("PASS"), std::string::npos);
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::Librarian)
                    .find("report_library_selection"),
                  std::string::npos);
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::ProductOwner)
                    .find("report_iteration_decision"),
                  std::string::npos);
        EXPECT_NE(ContextBuilder::roleCompletionGuidance(AgentRole::Integrator).find("validate_program_snippet"),
                  std::string::npos);
    }

    TEST(ContextBuilder, MaxContextTokens_PrunesOldestMessagesWithinBudget)
    {
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.pruneChunkMessages = 2;
        policy.maxContextTokens = 200;
        builder.setContextPolicy(policy);

        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        for (int i = 0; i < 20; ++i)
        {
            std::string const callId = "c_" + std::to_string(i);
            conversation.appendAssistant("step " + std::string(120, 'x'), {makeCall(callId)});
            conversation.appendToolResult(callId, {{"ok", true}, {"payload", std::string(120, 'y')}});
        }

        ToolRegistry registry;
        PrivacySettings privacy;
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        EXPECT_GT(stats.messagesPruned, 0u);
        EXPECT_LT(stats.messagesSent, conversation.size());
    }

    TEST(ContextBuilder, MaxContextTokens_CountsFixedOverheadWhenPruning)
    {
        // Arrange: history alone is small (~300 tokens), but system prompt + tools + live context
        // push totalTokens past maxContextTokens, so older history must still be pruned.
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.pruneChunkMessages = 2;
        policy.maxContextTokens = 400;
        builder.setContextPolicy(policy);

        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        for (int i = 0; i < 6; ++i)
        {
            std::string const callId = "c_" + std::to_string(i);
            conversation.appendAssistant("step " + std::string(40, 'x'), {makeCall(callId)});
            conversation.appendToolResult(callId, {{"ok", true}});
        }

        ToolRegistry registry;
        PrivacySettings privacy;
        gladius::agent::ContextBuildStats stats;
        (void) builder.build(conversation, registry, privacy, {}, &stats);

        EXPECT_GT(stats.messagesPruned, 0u);
        EXPECT_LT(stats.messagesSent, conversation.size());
    }

    TEST(ContextBuilder, DropHistoryImages_StripsImagesEvenWhenMaxImagesIsZero)
    {
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxImagesInHistory = 0;
        policy.dropHistoryImages = true;
        builder.setContextPolicy(policy);

        Conversation conversation;
        conversation.appendUserText("Inspect this.");
        conversation.appendUserImage({std::byte{0x89}, std::byte{0x50}}, "image/png");

        ToolRegistry registry;
        PrivacySettings privacy;
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        EXPECT_EQ(stats.imagesKept, 0u);
        for (auto const & msg : request.messages)
        {
            for (auto const & part : msg.parts)
            {
                EXPECT_FALSE(std::holds_alternative<gladius::agent::ImageContent>(part));
            }
        }
    }

    TEST(ContextBuilder, MaxContextTokens_TruncatesOversizedTailToolResultWhenPrunedToMinimum)
    {
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxContextTokens = 600;
        builder.setContextPolicy(policy);

        Conversation conversation;
        conversation.appendUserText("Analyze.");
        conversation.appendAssistant("call", {makeCall("c_big")});
        conversation.appendToolResult("c_big", {{"blob", std::string(12000, 'z')}});

        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats);
        policy.maxContextTokens = fixedStats.fixedTokens + 80;
        builder.setContextPolicy(policy);
        auto const request = builder.build(conversation, registry, privacy, {});

        bool sawTruncated = false;
        for (auto const & msg : request.messages)
        {
            for (auto const & part : msg.parts)
            {
                if (auto const * tr = std::get_if<gladius::agent::ToolResult>(&part))
                {
                    if (tr->value.value("truncated", false))
                    {
                        sawTruncated = true;
                    }
                }
            }
        }
        EXPECT_TRUE(sawTruncated);
    }

    TEST(ContextBuilder, ComponentRolePrompt_CarriesSnippetRules)
    {
        // Arrange / Act: a component designer writes snippets on either surface, a reviewer does not
        auto const component
          = ContextBuilder::defaultSystemPrompt(gladius::agent::RolePrompt{gladius::agent::AgentRole::Component, true});
        auto const scopedComponent
          = ContextBuilder::defaultSystemPrompt(gladius::agent::RolePrompt{gladius::agent::AgentRole::Component, false});
        auto const review
          = ContextBuilder::defaultSystemPrompt(gladius::agent::RolePrompt{gladius::agent::AgentRole::Review, false});

        // Assert
        EXPECT_NE(component.find("SNIPPET LANGUAGE RULES"), std::string::npos);
        EXPECT_NE(scopedComponent.find("SNIPPET LANGUAGE RULES"), std::string::npos);
        EXPECT_EQ(review.find("SNIPPET LANGUAGE RULES"), std::string::npos);
    }

    TEST(ContextBuilder, ScopedSnapshot_WithholdsOrchestratorState)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Model the rim only.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto scoped = makeSnapshot("2/5 done");
        scoped.scopeNodeId = "n3";
        scoped.inheritedContract = "- bore diameter 4.8mm, frame origin at tyre centre\n";

        // Act
        auto const request = builder.build(conversation, registry, privacy, scoped);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: the component agent sees its contract, not the whole design
        EXPECT_NE(live.find("Assigned component: n3"), std::string::npos);
        EXPECT_NE(live.find("bore diameter 4.8mm"), std::string::npos);
        EXPECT_EQ(live.find("helper_sphere_9"), std::string::npos) << "design graph summary must be withheld";
        EXPECT_EQ(live.find("2/5 done"), std::string::npos) << "orchestrator todos must be withheld";
    }

    TEST(ContextBuilder, ScopedAndUnscopedSnapshots_ShareOneSystemPrompt)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Model the rim only.");
        ToolRegistry registry;
        PrivacySettings privacy;
        auto scoped = makeSnapshot("0/5 done");
        scoped.scopeNodeId = "n3";

        // Act
        auto const unscoped = builder.build(conversation, registry, privacy, makeSnapshot("0/5 done"));
        auto const request = builder.build(conversation, registry, privacy, scoped);

        // Assert: scoping is live state only, so the cached prefix stays valid for the whole run
        EXPECT_EQ(unscoped.systemPrompt, request.systemPrompt);
    }

    TEST(ContextBuilder, DefaultSystemPrompt_IncludesSdfPolarityAndAestheticGuidance)
    {
        // Arrange / Act
        auto const prompt = ContextBuilder::defaultSystemPrompt(false);
        auto const reqPrompt
          = ContextBuilder::defaultSystemPrompt(gladius::agent::RolePrompt{
            gladius::agent::AgentRole::Requirements, false});

        // Assert: SDF conventions, external primitive inspection, and aesthetic/process guidance
        EXPECT_NE(prompt.find("min(a, b)` is UNION"), std::string::npos);
        EXPECT_NE(prompt.find("max(a, b)` is INTERSECTION"), std::string::npos);
        EXPECT_NE(prompt.find("NOT built-in snippet keywords"), std::string::npos);
        EXPECT_NE(prompt.find("set_manufacturing_process"), std::string::npos);
        EXPECT_NE(prompt.find("reference-image fidelity"), std::string::npos);
        EXPECT_NE(prompt.find("original request as the source of truth"), std::string::npos);
        EXPECT_NE(reqPrompt.find("Visual/Geometry requirements"), std::string::npos);
        EXPECT_NE(reqPrompt.find("The original request is the source of truth"), std::string::npos);
        EXPECT_NE(reqPrompt.find("Do not infer extra performance"), std::string::npos);
    }

    TEST(ContextBuilder, NoVisionSnapshot_AddsNumericVerificationAndOverridesVisualInstructions)
    {
        // Arrange
        ContextBuilder builder;
        ToolRegistry registry;
        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        PrivacySettings privacy;
        DesignContextSnapshot noVision;
        noVision.supportsVision = false;

        // Act
        auto const request = builder.build(conversation, registry, privacy, noVision);
        auto const visionRequest = builder.build(conversation, registry, privacy, DesignContextSnapshot{});

        // Assert: the mode overrides visual instructions and names the measurable alternatives
        EXPECT_NE(request.systemPrompt.find("NO-VISION MODE"), std::string::npos);
        EXPECT_NE(request.systemPrompt.find("Never create checklist entries of kind \"visual\""),
                  std::string::npos);
        EXPECT_NE(request.systemPrompt.find("inspect_plane_intersection"), std::string::npos);
        EXPECT_NE(request.systemPrompt.find("Reference images cannot be seen"), std::string::npos);
        EXPECT_NE(request.systemPrompt.find("ask_user"), std::string::npos);
        EXPECT_EQ(visionRequest.systemPrompt.find("NO-VISION MODE"), std::string::npos);
    }

    TEST(ContextBuilder, RolePrompts_StayProportionateToTheRequest)
    {
        using gladius::agent::AgentRole;
        using gladius::agent::RolePrompt;

        // Arrange / Act
        auto const requirements =
          ContextBuilder::defaultSystemPrompt(RolePrompt{AgentRole::Requirements, false});
        auto const decomposition =
          ContextBuilder::defaultSystemPrompt(RolePrompt{AgentRole::Decomposition, false});
        auto const component =
          ContextBuilder::defaultSystemPrompt(RolePrompt{AgentRole::Component, true});

        // Assert: one primitive must not grow into a full tolerance/topology essay
        EXPECT_NE(requirements.find("PROPORTIONALITY"), std::string::npos);
        EXPECT_NE(requirements.find("1-3 requirements"), std::string::npos);
        EXPECT_NE(requirements.find("distinct failure mode"), std::string::npos);
        EXPECT_NE(requirements.find("do not gate completion on assumptions"), std::string::npos);
        // A determined primitive has one variant; an envelope is not a solution principle
        EXPECT_NE(decomposition.find("exactly one variant"), std::string::npos);
        EXPECT_NE(decomposition.find("Never create an \"envelope\""), std::string::npos);
        // The component designer models the selected variant only and stops at the gates
        EXPECT_NE(component.find("Implement only the variant selected by the active configuration"),
                  std::string::npos);
        EXPECT_NE(component.find("call an entry that has a function id directly"),
                  std::string::npos);
        // A near-miss library entry must be adapted, not discarded
        EXPECT_NE(component.find("ADAPT a candidate"), std::string::npos);
        EXPECT_NE(component.find("Stop when the scoped checklist gates pass"), std::string::npos);
        EXPECT_NE(component.find("preview_component"), std::string::npos);
        EXPECT_NE(component.find("restore_main"), std::string::npos);
    }

    TEST(ContextBuilder, RolePrompts_PlaneIntersectionVerificationIsNamed)
    {
        using gladius::agent::AgentRole;
        using gladius::agent::RolePrompt;

        // Arrange / Act: every role that inspects or judges geometry
        auto const geometry = ContextBuilder::defaultSystemPrompt(true);
        auto const full = ContextBuilder::defaultSystemPrompt(false);
        auto const component = ContextBuilder::defaultSystemPrompt(RolePrompt{AgentRole::Component, true});
        auto const review = ContextBuilder::defaultSystemPrompt(RolePrompt{AgentRole::Review, false});
        auto const requirements = ContextBuilder::defaultSystemPrompt(RolePrompt{AgentRole::Requirements, false});

        // Assert: the tool is named in the workflow and role instructions
        EXPECT_NE(geometry.find("inspect_plane_intersection"), std::string::npos);
        EXPECT_NE(full.find("inspect_plane_intersection"), std::string::npos);
        EXPECT_NE(component.find("inspect_plane_intersection"), std::string::npos);
        EXPECT_NE(review.find("inspect_plane_intersection"), std::string::npos);
        // The exterior view alone is explicitly called out as insufficient for internals
        EXPECT_NE(review.find("cannot prove them"), std::string::npos);

        // The requirement engineer must record internal criteria as gate-checkable entries, which is
        // the only way a plane-intersection measurement ever gates finish_design.
        EXPECT_NE(requirements.find("plane_intersection"), std::string::npos);
        EXPECT_NE(requirements.find("minFilledAreaMm2"), std::string::npos);

        // A geometry-only run has no todo tools, so it must not be told to write checklist entries
        EXPECT_EQ(geometry.find("minFilledAreaMm2"), std::string::npos);
    }

    TEST(ContextBuilder, HistoryPolicy_ChunkedImageDrop_PreservesPrefixBetweenChunks)
    {
        // Arrange: keep 2 images, drop 2 whole messages per chunk once the window is over budget
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxImagesInHistory = 2;
        policy.imagePruneChunk = 2;
        builder.setContextPolicy(policy);

        Conversation conversation;
        ToolRegistry registry;
        PrivacySettings privacy;
        std::vector<std::byte> const img{std::byte{0x10}, std::byte{0x20}};

        std::vector<std::string> previousSent;
        std::size_t previousPruned = 0;
        for (int turn = 1; turn <= 6; ++turn)
        {
            conversation.appendUserImage(std::vector<std::byte>(img), "image/png");
            gladius::agent::ContextBuildStats stats;
            auto const request = builder.build(conversation, registry, privacy, {}, &stats);

            // Assert: the keep window is never exceeded.
            EXPECT_LE(stats.imagesKept, 2u) << "turn " << turn;

            // What is sent must be what was sent before with whole messages removed from the front and
            // the new ones appended: dropping is allowed, rewriting a sent message is not.
            std::vector<std::string> sent;
            sent.reserve(request.messages.size());
            for (auto const & msg : request.messages)
            {
                sent.push_back(partsSignature(msg));
            }
            sent.pop_back(); // the ephemeral live-state block

            auto const removed = stats.messagesPruned - previousPruned;
            ASSERT_LE(removed, previousSent.size()) << "turn " << turn;
            ASSERT_GE(sent.size(), previousSent.size() - removed) << "turn " << turn;
            for (std::size_t i = 0; i + removed < previousSent.size(); ++i)
            {
                EXPECT_EQ(sent[i], previousSent[i + removed])
                  << "sent message " << i << " of turn " << turn << " was rewritten";
            }
            previousSent = std::move(sent);
            previousPruned = stats.messagesPruned;
        }

        // Images went away with their whole messages, so no placeholder text is ever sent.
        bool placeholderSeen = false;
        for (auto const & signature : previousSent)
        {
            placeholderSeen |= signature.find("omitted") != std::string::npos;
        }
        EXPECT_FALSE(placeholderSeen);
        EXPECT_GT(previousPruned, 0u);
    }

    TEST(ContextBuilder, DefaultSystemPrompt_WorkflowIsPhaseOrdered)
    {
        // Arrange / Act
        auto const prompt = ContextBuilder::defaultSystemPrompt(false);

        // Assert: the five phases appear in order and geometry is taught only after decomposition
        auto const understand = prompt.find("UNDERSTAND");
        auto const decompose = prompt.find("DECOMPOSE");
        auto const explore = prompt.find("EXPLORE");
        auto const develop = prompt.find("DEVELOP");
        auto const validate = prompt.find("VALIDATE");
        ASSERT_NE(understand, std::string::npos);
        ASSERT_NE(decompose, std::string::npos);
        ASSERT_NE(explore, std::string::npos);
        ASSERT_NE(develop, std::string::npos);
        ASSERT_NE(validate, std::string::npos);
        EXPECT_LT(understand, decompose);
        EXPECT_LT(decompose, explore);
        EXPECT_LT(explore, develop);
        EXPECT_LT(develop, validate);
        EXPECT_LT(decompose, prompt.find("set_program_snippet"))
          << "geometry must not be taught before decomposition";
        EXPECT_LT(prompt.find("search_library_items"), prompt.find("import_library_item"));
        EXPECT_EQ(prompt.find("list_library_items"), std::string::npos);
    }

    TEST(ContextBuilder, LiveContext_OversizedSection_IsTruncatedAndNamesTheTool)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        ToolRegistry registry;
        PrivacySettings privacy;
        DesignContextSnapshot snap;
        snap.requirementsSummary = std::string(5000, 'x');

        // Act
        auto const request = builder.build(conversation, registry, privacy, snap);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: the budget is enforced and the model is told how to get the rest
        EXPECT_NE(live.find("truncated"), std::string::npos);
        EXPECT_NE(live.find("get_design_summary"), std::string::npos);
        EXPECT_LT(live.size(), 5000u);
    }

    TEST(ContextBuilder, SystemPrompt_CarriesRunConstantSkills)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        ToolRegistry registry;
        PrivacySettings privacy;
        gladius::agent::SkillLoader skills;
        skills.registerSkill({"test-skill", "test guidance", "details", {"get_model_summary"}});
        auto const registerTool = [&registry](char const * const name)
        {
            registry.registerSyncTool(
              {name,
               "test tool",
               {{"type", "object"}, {"properties", nlohmann::json::object()}},
               gladius::tools::ToolPolicy::ReadOnly},
              [](nlohmann::json const &)
              { return nlohmann::json{{"success", true}}; });
        };
        for (auto const * const name : {"get_model_summary", "list_skills", "load_skill"})
        {
            registerTool(name);
        }
        builder.setAvailableSkills(registry, skills);

        // Act
        auto const request = builder.build(conversation, registry, privacy, {});
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: skills are paid once in the cached system prompt, not in every live message
        EXPECT_NE(request.systemPrompt.find("test-skill"), std::string::npos);
        EXPECT_EQ(live.find("test-skill"), std::string::npos);
    }

    TEST(ContextBuilder, SystemPrompt_OmitsSkillsWhenDiscoveryIsUnavailable)
    {
        // Arrange
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendUserText("Design a bracket.");
        ToolRegistry registry;
        PrivacySettings privacy;
        gladius::agent::SkillLoader skills;
        skills.registerSkill({"test-skill", "test guidance", "details", {}});
        builder.setAvailableSkills(registry, skills);

        // Act
        auto const request = builder.build(conversation, registry, privacy, {});

        // Assert
        EXPECT_EQ(request.systemPrompt.find("test-skill"), std::string::npos);
        EXPECT_EQ(request.systemPrompt.find("Available skills"), std::string::npos);
    }

    TEST(ContextBuilder, ScopedRun_IncludesNamespacePrefixInCurrentState)
    {
        // Arrange
        ContextBuilder builder;
        builder.setRole(gladius::agent::AgentRole::Component);
        Conversation conversation;
        conversation.appendUserText("Model outer_block.");
        ToolRegistry registry;
        PrivacySettings privacy;
        DesignContextSnapshot snap;
        snap.scopeNodeId = "node_4";
        snap.namespacePrefix = "outer_block";

        // Act
        auto const request = builder.build(conversation, registry, privacy, snap);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: CURRENT STATE names the namespace prefix so the agent does not invent node_4_
        EXPECT_NE(live.find("outer_block"), std::string::npos);
        EXPECT_NE(live.find("namespace prefix"), std::string::npos);
    }

    TEST(ContextBuilder, ImageTokens_AreMeasuredFromThePicture_NotAFlatConstant)
    {
        // Arrange: one small picture and one large one, the only difference between them
        Conversation small;
        small.appendUserText("Design a bracket.");
        small.appendUserImage(makePng(256u, 256u), "image/png");

        Conversation large;
        large.appendUserText("Design a bracket.");
        large.appendUserImage(makePng(2048u, 2048u), "image/png");

        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxContextTokens = 100000; // High enough that neither is pruned, so both are sent
        builder.setContextPolicy(policy);
        ToolRegistry registry;
        PrivacySettings privacy;

        gladius::agent::ContextBuildStats smallStats;
        gladius::agent::ContextBuildStats largeStats;
        auto const smallRequest = builder.build(small, registry, privacy, {}, &smallStats);
        auto const largeRequest = builder.build(large, registry, privacy, {}, &largeStats);

        // Assert: the token budgets saw a real difference, which a flat per-image constant cannot
        EXPECT_EQ(smallStats.imagesKept, 1u);
        EXPECT_EQ(largeStats.imagesKept, 1u);
        EXPECT_GT(largeStats.imageBytesSent, smallStats.imageBytesSent);
        EXPECT_GT(largeStats.payloadBytes, smallStats.payloadBytes);
        EXPECT_EQ(smallRequest.messages.size(), largeRequest.messages.size());
    }

    TEST(ContextBuilder, MaxPayloadBytes_DropsTheImageHeavyOpeningMessage)
    {
        // Arrange: the opening message carries the images, so every other budget spares it
        Conversation conversation;
        conversation.appendUserImage(makePng(2048u, 2048u), "image/png");
        for (int i = 0; i < 4; ++i)
        {
            conversation.appendUserText("Turn " + std::to_string(i));
        }

        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0; // The message-count budget is not what is being tested
        policy.maxContextTokens = 0;
        policy.maxImagesInHistory = 0;
        // Below the opening message's own base64 weight, so only dropping it can fit
        policy.maxPayloadBytes = 4096;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);

        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats);
        policy.maxPayloadBytes = fixedStats.fixedPayloadBytes + 128;
        builder.setContextPolicy(policy);
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        // Assert: the bytes came down under the budget, and the images went with them
        EXPECT_GT(stats.messagesPruned, 0u);
        EXPECT_LT(stats.payloadBytes, policy.maxPayloadBytes);
        EXPECT_EQ(stats.imagesKept, 0u);
        EXPECT_GE(request.messages.size(), 1u);
    }

    TEST(ContextBuilder, MaxPayloadBytes_LetsLaterMessagesSurviveBeforeTheOpeningOne)
    {
        // Arrange: the opening message is heavy, but the later ones are heavier still
        Conversation conversation;
        conversation.appendUserImage(makePng(1024u, 1024u), "image/png");
        for (int i = 0; i < 6; ++i)
        {
            conversation.appendUserText("Turn " + std::to_string(i) + std::string(2000, 'x'));
        }

        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxContextTokens = 0;
        policy.maxImagesInHistory = 0;
        policy.maxPayloadBytes = 8000;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);

        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats);
        policy.maxPayloadBytes = fixedStats.fixedPayloadBytes + 4096;
        builder.setContextPolicy(policy);
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        // Assert: history went, but a later design message is still present
        EXPECT_GT(stats.messagesPruned, 0u);
        EXPECT_LT(stats.payloadBytes, policy.maxPayloadBytes);
        ASSERT_FALSE(request.messages.empty());
        bool taskSurvived = false;
        for (auto const & message : request.messages)
        {
            for (auto const & part : message.parts)
            {
                if (auto const * text = std::get_if<gladius::agent::TextContent>(&part))
                {
                    taskSurvived = taskSurvived || text->text.find("Turn ") != std::string::npos;
                }
            }
        }
        EXPECT_TRUE(taskSurvived);
    }

    TEST(ContextBuilder, MaxPayloadBytes_WithFakeImageBytes_StillPrunesOnMeasuredSize)
    {
        // Arrange: existing tests feed bytes that are not a picture at all
        Conversation conversation;
        std::vector<std::byte> const junk(20000, std::byte{1});
        conversation.appendUserImage(junk, "image/png");
        for (int i = 0; i < 4; ++i)
        {
            conversation.appendUserText(std::string(3000, 'y') + std::to_string(i));
        }

        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxContextTokens = 0;
        policy.maxImagesInHistory = 0;
        policy.maxPayloadBytes = 5000;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);

        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats);
        policy.maxPayloadBytes = fixedStats.fixedPayloadBytes + 128;
        builder.setContextPolicy(policy);
        gladius::agent::ContextBuildStats stats;
        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        // Assert: the undecodable image is budgeted by its bytes, and the request fits
        EXPECT_GT(stats.messagesPruned, 0u);
        EXPECT_LT(stats.payloadBytes, policy.maxPayloadBytes);
        EXPECT_GE(request.messages.size(), 1u);
    }

    TEST(ContextBuilder, LiveContext_CapsEverySectionSoOneRunawayCannotOverflowTheRequest)
    {
        // Arrange: the sections that are written straight through, with no cap of their own
        constexpr std::size_t kHuge = 200000;
        DesignContextSnapshot snapshot;
        snapshot.manufacturingConstraints = std::string(kHuge, 'm');
        snapshot.renderabilitySummary = std::string(kHuge, 'r');
        snapshot.renderWarningSummary = std::string(kHuge, 'w');
        snapshot.requirementChangesSummary = std::string(kHuge, 'c');

        ContextBuilder builder;
        ToolRegistry registry;
        PrivacySettings privacy;

        // Act
        auto const request = builder.build(Conversation{}, registry, privacy, snapshot);
        auto const live = liveContextText(request, request.messages.size() - 1);

        // Assert: each section is truncated and points at the tool that reads the rest
        EXPECT_LT(live.size(), kHuge);
        EXPECT_NE(live.find("chars omitted"), std::string::npos);
        EXPECT_NE(live.find("Manufacturing constraints"), std::string::npos);
        EXPECT_NE(live.find("THE MODEL DOES NOT RENDER YET"), std::string::npos);
        EXPECT_NE(live.find("MODEL WARNING"), std::string::npos);
        EXPECT_NE(live.find("USER REQUIREMENT CHANGES"), std::string::npos);
    }

    // ---------- rolling compaction summary ----------

    TEST(ContextBuilder, SetSummary_InjectsItAfterTheKeptOpeningMessage)
    {
        // Arrange: 6 plain-text messages, budget prunes the first 4 away
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 2;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);
        builder.setSummary("The user wants a bracket. A cube was rejected.", PrivacySettings{});
        ToolRegistry registry;
        PrivacySettings privacy;

        Conversation conversation;
        for (int i = 0; i < 6; ++i)
        {
            conversation.appendUserText("msg " + std::to_string(i));
        }

        // Act
        gladius::agent::ContextBuildStats stats;
        auto const request =
          builder.build(conversation, registry, privacy, {}, &stats, /*appendLiveContext=*/false);

        // Assert: summary sits right after the oldest kept message, before the retained tail
        ASSERT_EQ(request.messages.size(), 3u);
        EXPECT_NE(partsSignature(request.messages[0]).find("msg 4"), std::string::npos);
        auto const summaryText = liveContextText(request, 1);
        EXPECT_NE(summaryText.find("Summary of earlier conversation"), std::string::npos);
        EXPECT_NE(summaryText.find("The user wants a bracket."), std::string::npos);
        EXPECT_NE(partsSignature(request.messages[2]).find("msg 5"), std::string::npos);

        EXPECT_EQ(stats.firstSent, 4u);
        EXPECT_EQ(stats.messagesSent, 2u);
    }

    TEST(ContextBuilder, SetSummary_KeptSuffixStartsAtToolCall_SummaryDoesNotSplitToolExchange)
    {
        // Arrange: the prune boundary lands on the assistant message that issued c2
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 5;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);
        builder.setSummary("Earlier work was summarized.", PrivacySettings{});
        ToolRegistry registry;
        PrivacySettings privacy;

        Conversation conversation;
        conversation.appendUserText("msg 0");
        conversation.appendAssistant("calling", {makeCall("c1")});
        conversation.appendToolResult("c1", {{"success", true}});
        conversation.appendAssistant("calling", {makeCall("c2")});
        conversation.appendToolResult("c2", {{"success", true}});
        conversation.appendUserText("msg 5");

        // Act
        gladius::agent::ContextBuildStats stats;
        auto const request =
          builder.build(conversation, registry, privacy, {}, &stats, /*appendLiveContext=*/false);

        // Assert: the summary goes before the kept tool call, so c2's result directly follows it
        ASSERT_EQ(stats.firstSent, 3u);
        ASSERT_GE(request.messages.size(), 4u);
        EXPECT_NE(liveContextText(request, 0).find("Summary of earlier conversation"),
                  std::string::npos);
        auto const callPart = std::find_if(
          request.messages[1].parts.begin(),
          request.messages[1].parts.end(),
          [](gladius::agent::Content const & part)
          { return std::holds_alternative<gladius::agent::ToolCall>(part); });
        ASSERT_NE(callPart, request.messages[1].parts.end());
        EXPECT_EQ(std::get<gladius::agent::ToolCall>(*callPart).id, "c2");
        auto const resultPart = std::find_if(
          request.messages[2].parts.begin(),
          request.messages[2].parts.end(),
          [](gladius::agent::Content const & part)
          { return std::holds_alternative<gladius::agent::ToolResult>(part); });
        ASSERT_NE(resultPart, request.messages[2].parts.end());
        EXPECT_EQ(std::get<gladius::agent::ToolResult>(*resultPart).callId, "c2");
    }

    TEST(ContextBuilder, NoSummary_DropsPrunedMessagesWithoutReplacement)
    {
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 2;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);
        ToolRegistry registry;
        PrivacySettings privacy;

        Conversation conversation;
        for (int i = 0; i < 6; ++i)
        {
            conversation.appendUserText("msg " + std::to_string(i));
        }

        // Act
        auto const request =
          builder.build(conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);

        // Assert: today's drop-only behaviour, nothing summary-shaped
        ASSERT_EQ(request.messages.size(), 2u);
        EXPECT_EQ(liveContextText(request, 0).find("msg 0"), std::string::npos);
        EXPECT_NE(liveContextText(request, 0).find("msg 4"), std::string::npos);
        EXPECT_EQ(liveContextText(request, 1).find("Summary of earlier"), std::string::npos);
    }

    TEST(ContextBuilder, SummaryKeptPrefix_IsByteStableBetweenPruneEvents)
    {
        // Arrange: budget keeps firstSent at 4 until the third chunk of drops piles up
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 4;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);
        builder.setSummary("Goal: lamp shade, 60 mm tall.", PrivacySettings{});
        ToolRegistry registry;
        PrivacySettings privacy;

        Conversation conversation;
        for (int i = 0; i < 7; ++i)
        {
            conversation.appendUserText("msg " + std::to_string(i));
        }
        auto const first =
          builder.build(conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);

        conversation.appendUserText("msg 7");
        auto const second =
          builder.build(conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);

        // Assert: same prune window with one more tail message appended; the leading bytes
        // (kept messages, then the summary message) are unchanged, so the prompt cache survives
        ASSERT_EQ(first.messages.size(), 4u);
        ASSERT_EQ(second.messages.size(), 5u);
        EXPECT_EQ(partsSignature(second.messages[0]), partsSignature(first.messages[0]));
        EXPECT_EQ(partsSignature(second.messages[1]), partsSignature(first.messages[1]));
        EXPECT_EQ(partsSignature(second.messages[2]), partsSignature(first.messages[2]));
        EXPECT_EQ(partsSignature(second.messages[3]), partsSignature(first.messages[3]));
        EXPECT_NE(liveContextText(second, 4).find("msg 7"), std::string::npos);
    }

    TEST(ContextBuilder, FirstSent_ReflectsPruning_SoCompactorCanSkipAlreadySummarizedMessages)
    {
        ContextBuilder builder;
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 4;
        policy.pruneChunkMessages = 2;
        builder.setContextPolicy(policy);
        ToolRegistry registry;
        PrivacySettings privacy;

        Conversation conversation;
        for (int i = 0; i < 10; ++i)
        {
            conversation.appendUserText("msg " + std::to_string(i));
        }

        // Act
        gladius::agent::ContextBuildStats stats;
        auto const request =
          builder.build(conversation, registry, privacy, {}, &stats, /*appendLiveContext=*/false);

        // Assert
        EXPECT_EQ(stats.firstSent, 6u);
        EXPECT_EQ(stats.messagesPruned, 6u);
        EXPECT_EQ(stats.messagesSent, request.messages.size());
    }

    TEST(ContextBuilder, ViewportImagePayload_UsesViewportPermissionNotRawGeometry)
    {
        PrivacySettings privacy;
        privacy.allowRawGeometry = true;
        privacy.allowViewportImages = false;

        auto filtered = gladius::agent::redactToolPayload(
          {{"base64", "viewport-secret"}, {"success", true}},
          privacy,
          "capture_viewport");

        EXPECT_EQ(filtered.dump().find("viewport-secret"), std::string::npos);
        EXPECT_TRUE(filtered.value("success", false));

        privacy.allowViewportImages = true;
        privacy.allowRawGeometry = false;
        filtered = gladius::agent::redactToolPayload(
          {{"base64", "viewport-secret"}}, privacy, "capture_viewport");
        EXPECT_EQ(filtered.value("base64", ""), "viewport-secret");
    }

    TEST(ContextBuilder, ReferenceAndViewportGraphImages_HaveIndependentPermissions)
    {
        PrivacySettings privacy;
        privacy.allowRawGeometry = true;
        privacy.allowViewportImages = false;
        privacy.allowReferenceImages = false;

        auto const filtered = gladius::agent::redactToolPayload(
          {{"previewPngBase64", "viewport-secret"},
           {"pngBase64", "reference-secret"},
           {"nodes", nlohmann::json::array()}},
          privacy,
          "get_design_summary");

        EXPECT_EQ(filtered.dump().find("viewport-secret"), std::string::npos);
        EXPECT_EQ(filtered.dump().find("reference-secret"), std::string::npos);

        privacy.allowReferenceImages = false;
        auto const reference = gladius::agent::redactToolPayload(
          {{"pngBase64", "reference-secret"}}, privacy, "generate_reference_image");
        EXPECT_EQ(reference.dump().find("reference-secret"), std::string::npos);
    }

    TEST(ContextBuilder, PlaneInspection_KeepsAllowedMetricsWhenViewportIsHidden)
    {
        PrivacySettings privacy;
        privacy.allowRawGeometry = true;
        privacy.allowViewportImages = false;
        privacy.allowValidationResults = true;

        auto filtered = gladius::agent::redactToolPayload(
          {{"base64", "viewport-secret"}, {"metrics", {{"filledArea", 12.5}}}},
          privacy,
          "inspect_plane_intersection");

        EXPECT_EQ(filtered.dump().find("viewport-secret"), std::string::npos);
        EXPECT_EQ(filtered["metrics"]["filledArea"].get<double>(), 12.5);

        privacy.allowViewportImages = true;
        privacy.allowValidationResults = false;
        filtered = gladius::agent::redactToolPayload(
          {{"base64", "viewport-secret"}, {"metrics", {{"filledArea", 12.5}}}},
          privacy,
          "inspect_plane_intersection");
        EXPECT_EQ(filtered.value("base64", ""), "viewport-secret");
        EXPECT_TRUE(filtered["metrics"].value("redacted", false));
        EXPECT_EQ(filtered.dump().find("filledArea"), std::string::npos);
    }

    TEST(ContextBuilder, UnknownImagePayloadAndRawMesh_AreClassifiedSeparately)
    {
        PrivacySettings privacy;
        privacy.allowRawGeometry = true;
        privacy.allowViewportImages = true;
        privacy.allowReferenceImages = true;

        auto unknown = gladius::agent::redactToolPayload(
          {{"base64", "unknown-secret"}}, privacy, "custom_image_tool");
        EXPECT_EQ(unknown.dump().find("unknown-secret"), std::string::npos);

        auto raw = gladius::agent::redactToolPayload(
          {{"base64", "mesh-secret"}}, privacy, "get_raw_mesh");
        EXPECT_EQ(raw.value("base64", ""), "mesh-secret");

        privacy.allowRawGeometry = false;
        raw = gladius::agent::redactToolPayload(
          {{"base64", "mesh-secret"}}, privacy, "get_raw_mesh");
        EXPECT_EQ(raw.dump().find("mesh-secret"), std::string::npos);
    }

    TEST(ContextBuilder, ImageMetadataKeys_AreNotMisclassifiedAsImagePayloads)
    {
        PrivacySettings privacy;
        privacy.allowConversationText = true;
        privacy.allowModelMetadata = true;
        privacy.allowValidationResults = true;
        privacy.allowViewportImages = false;
        privacy.allowReferenceImages = false;

        auto const filtered = gladius::agent::redactToolPayload(
          {{"imageDescription", "visible description"},
           {"imageCaption", "visible caption"},
           {"imageName", "part-name"},
           {"imageBytes", 128}},
          privacy,
          "get_design_summary");

        EXPECT_EQ(filtered.value("imageDescription", ""), "visible description");
        EXPECT_EQ(filtered.value("imageCaption", ""), "visible caption");
        EXPECT_EQ(filtered.value("imageName", ""), "part-name");
        EXPECT_EQ(filtered.value("imageBytes", 0), 128);
    }

    TEST(ContextBuilder, NestedUnknownImagePayload_FailsClosed)
    {
        PrivacySettings privacy;
        privacy.allowViewportImages = true;
        privacy.allowReferenceImages = true;

        auto const filtered = gladius::agent::redactToolPayload(
          {{"image", {{"data", "unknown-secret"}}},
           {"images", nlohmann::json::array({{{"data", "array-secret"}}})}},
          privacy,
          "custom_image_tool");

        EXPECT_EQ(filtered.dump().find("unknown-secret"), std::string::npos);
        EXPECT_EQ(filtered.dump().find("array-secret"), std::string::npos);
        EXPECT_TRUE(filtered["image"]["data"].value("redacted", false));
        EXPECT_TRUE(filtered["images"][0]["data"].value("redacted", false));
    }

    TEST(ContextBuilder, NestedMixedImagePayload_RetainsPermittedFields)
    {
        PrivacySettings privacy;
        privacy.allowConversationText = true;
        privacy.allowModelMetadata = true;
        privacy.allowValidationResults = true;
        privacy.allowViewportImages = false;
        privacy.allowReferenceImages = false;

        auto const filtered = gladius::agent::redactToolPayload(
          {{"success", true},
           {"image",
            {{"data", "viewport-secret"}, {"caption", "visible caption"}}},
           {"metrics", {{"filledArea", 12.5}}}},
          privacy,
          "inspect_plane_intersection");

        EXPECT_TRUE(filtered.value("success", false));
        EXPECT_EQ(filtered["image"]["caption"].get<std::string>(), "visible caption");
        EXPECT_EQ(filtered["metrics"]["filledArea"].get<double>(), 12.5);
        EXPECT_EQ(filtered.dump().find("viewport-secret"), std::string::npos);
        EXPECT_TRUE(filtered["image"]["data"].value("redacted", false));
    }

    TEST(ContextBuilder, ExplicitNestedImageKeys_OverrideToolImageDefaults)
    {
        PrivacySettings privacy;
        privacy.allowRawGeometry = true;
        privacy.allowViewportImages = false;
        privacy.allowReferenceImages = true;

        auto const capture = gladius::agent::redactToolPayload(
          {{"reference", {{"data", "reference-secret"}}},
           {"viewport", {{"data", "viewport-secret"}}}},
          privacy,
          "capture_viewport");

        EXPECT_EQ(capture["reference"]["data"].get<std::string>(), "reference-secret");
        EXPECT_TRUE(capture["viewport"]["data"].value("redacted", false));
        EXPECT_EQ(capture.dump().find("viewport-secret"), std::string::npos);

        privacy.allowViewportImages = true;
        privacy.allowReferenceImages = false;
        auto const generated = gladius::agent::redactToolPayload(
          {{"viewport", {{"data", "viewport-secret"}}},
           {"reference", {{"data", "reference-secret"}}}},
          privacy,
          "generate_reference_image");

        EXPECT_EQ(generated["viewport"]["data"].get<std::string>(), "viewport-secret");
        EXPECT_TRUE(generated["reference"]["data"].value("redacted", false));
        EXPECT_EQ(generated.dump().find("reference-secret"), std::string::npos);
    }

    TEST(ContextBuilder, MixedSensitiveKeys_AreRedactedWhenAnyCategoryIsDisabled)
    {
        PrivacySettings privacy;
        privacy.allowConversationText = false;
        privacy.allowValidationResults = true;

        auto filtered = gladius::agent::redactToolPayload(
          {{"validationDescription", "secret-validation-text"}},
          privacy,
          "inspect_plane_intersection");

        EXPECT_EQ(filtered.dump().find("secret-validation-text"), std::string::npos);
        EXPECT_TRUE(filtered["validationDescription"].value("redacted", false));

        privacy.allowConversationText = true;
        privacy.allowValidationResults = false;
        filtered = gladius::agent::redactToolPayload(
          {{"validationDescription", "secret-validation-text"}},
          privacy,
          "inspect_plane_intersection");
        EXPECT_EQ(filtered.dump().find("secret-validation-text"), std::string::npos);
    }

    TEST(ContextBuilder, PrivacyFiltersToolPayloadsWithoutDroppingExchange)
    {
        ContextBuilder builder;
        Conversation conversation;
        conversation.appendAssistant(
          "assistant secret",
          {gladius::agent::ToolCall{"c1", "get_raw_mesh", {{"mesh", "secret-call"}}}});
        conversation.appendToolResult(
          "c1", {{"vertices", "secret-result"}, {"message", "secret-text"}});
        ToolRegistry registry;
        PrivacySettings privacy;
        privacy.allowConversationText = false;
        privacy.allowModelMetadata = false;
        privacy.allowValidationResults = false;
        privacy.allowRawGeometry = false;

        auto const request =
          builder.build(conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);

        ASSERT_EQ(request.messages.size(), 2u);
        std::string providerData;
        bool sawCall = false;
        bool sawResult = false;
        for (auto const & message : request.messages)
        {
            for (auto const & part : message.parts)
            {
                if (auto const * text = std::get_if<gladius::agent::TextContent>(&part))
                {
                    providerData += text->text;
                }
                else if (auto const * call = std::get_if<gladius::agent::ToolCall>(&part))
                {
                    sawCall = true;
                    providerData += call->arguments.dump();
                }
                else if (auto const * result = std::get_if<gladius::agent::ToolResult>(&part))
                {
                    sawResult = true;
                    providerData += result->value.dump();
                }
            }
        }
        EXPECT_TRUE(sawCall);
        EXPECT_TRUE(sawResult);
        EXPECT_EQ(providerData.find("secret"), std::string::npos);
    }

    TEST(ContextBuilder, UnknownImageProvenance_FailsClosed)
    {
        ContextBuilder builder;
        Conversation conversation;
        gladius::agent::Message message;
        message.role = gladius::agent::MessageRole::User;
        message.parts.emplace_back(gladius::agent::ImageContent{
          std::vector<std::byte>{std::byte{1}}, "image/png", gladius::agent::ImageContentKind::Unknown});
        conversation.append(std::move(message));
        ToolRegistry registry;
        PrivacySettings privacy;
        privacy.allowReferenceImages = true;
        privacy.allowViewportImages = true;
        gladius::agent::ContextBuildStats stats;

        auto const request = builder.build(conversation, registry, privacy, {}, &stats);

        EXPECT_EQ(stats.imagesKept, 0u);
        EXPECT_EQ(stats.imagesDropped, 1u);
        for (auto const & sent : request.messages)
        {
            for (auto const & part : sent.parts)
            {
                EXPECT_FALSE(std::holds_alternative<gladius::agent::ImageContent>(part));
            }
        }
    }

    TEST(ContextBuilder, SingleOversizedTextMessage_IsReducedToFitPayloadBudget)
    {
        ContextBuilder builder;
        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats, /*appendLiveContext=*/false);
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxPayloadBytes = fixedStats.payloadBytes + 128;
        builder.setContextPolicy(policy);
        Conversation conversation;
        conversation.appendUserText(std::string(20000, 'x'));
        gladius::agent::ContextBuildStats stats;

        auto const request = builder.build(
          conversation, registry, privacy, {}, &stats, /*appendLiveContext=*/false);

        ASSERT_EQ(request.messages.size(), 1u);
        ASSERT_EQ(request.messages.front().parts.size(), 1u);
        auto const * text = std::get_if<gladius::agent::TextContent>(&request.messages.front().parts.front());
        ASSERT_NE(text, nullptr);
        EXPECT_NE(text->text.find("truncated"), std::string::npos);
        EXPECT_LE(stats.payloadBytes, policy.maxPayloadBytes);
        EXPECT_EQ(std::get<gladius::agent::TextContent>(conversation.messages().front().parts.front()).text.size(),
                  20000u);
    }

    TEST(ContextBuilder, SummaryBytes_AreIncludedInPayloadBudget)
    {
        ContextBuilder builder;
        ToolRegistry registry;
        PrivacySettings privacy;
        builder.setSummary(std::string(500, 's'), PrivacySettings{});

        Conversation probe;
        probe.appendUserText("probe");
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(probe, registry, privacy, {}, &fixedStats, /*appendLiveContext=*/false);

        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxPayloadBytes = fixedStats.fixedPayloadBytes + 128;
        builder.setContextPolicy(policy);
        Conversation conversation;
        conversation.appendUserText(std::string(20000, 'x'));
        gladius::agent::ContextBuildStats stats;

        auto const request = builder.build(
          conversation, registry, privacy, {}, &stats, /*appendLiveContext=*/false);

        EXPECT_LE(stats.payloadBytes, policy.maxPayloadBytes);
        bool sawSummary = false;
        for (auto const & message : request.messages)
        {
            for (auto const & part : message.parts)
            {
                if (auto const * text = std::get_if<gladius::agent::TextContent>(&part))
                {
                    sawSummary = sawSummary
                                 || text->text.find("Summary of earlier conversation") != std::string::npos;
                }
            }
        }
        EXPECT_TRUE(sawSummary);
    }

    TEST(ContextBuilder, SingleOversizedImageMessage_IsReplacedAndTracked)
    {
        ContextBuilder builder;
        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats, /*appendLiveContext=*/false);
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxPayloadBytes = fixedStats.payloadBytes + 128;
        builder.setContextPolicy(policy);
        Conversation conversation;
        conversation.appendUserImage(std::vector<std::byte>(4096, std::byte{1}),
                                     "image/png",
                                     gladius::agent::ImageContentKind::Reference);
        gladius::agent::ContextBuildStats stats;

        auto const request = builder.build(
          conversation, registry, privacy, {}, &stats, /*appendLiveContext=*/false);

        EXPECT_EQ(stats.imagesKept, 0u);
        EXPECT_EQ(stats.imagesDropped, 1u);
        EXPECT_LE(stats.payloadBytes, policy.maxPayloadBytes);
        for (auto const & message : request.messages)
        {
            for (auto const & part : message.parts)
            {
                EXPECT_FALSE(std::holds_alternative<gladius::agent::ImageContent>(part));
            }
        }
    }

    TEST(ContextBuilder, FinalToolResult_IsReducedWithoutDroppingItsCall)
    {
        ContextBuilder builder;
        ToolRegistry registry;
        PrivacySettings privacy;
        Conversation empty;
        gladius::agent::ContextBuildStats fixedStats;
        (void) builder.build(empty, registry, privacy, {}, &fixedStats, /*appendLiveContext=*/false);
        gladius::agent::ContextPolicy policy;
        policy.maxHistoryMessages = 0;
        policy.maxContextTokens = fixedStats.fixedTokens + 80;
        builder.setContextPolicy(policy);
        Conversation conversation;
        conversation.appendAssistant("call", {makeCall("c_big")});
        conversation.appendToolResult("c_big", {{"blob", std::string(12000, 'z')}});

        auto const request = builder.build(
          conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);

        ASSERT_EQ(request.messages.size(), 2u);
        bool sawCall = false;
        bool sawTruncatedResult = false;
        for (auto const & message : request.messages)
        {
            for (auto const & part : message.parts)
            {
                sawCall = sawCall || std::holds_alternative<gladius::agent::ToolCall>(part);
                if (auto const * result = std::get_if<gladius::agent::ToolResult>(&part))
                {
                    sawTruncatedResult = result->value.value("truncated", false);
                }
            }
        }
        EXPECT_TRUE(sawCall);
        EXPECT_TRUE(sawTruncatedResult);
    }

    TEST(ContextBuilder, MixedPrivacyLiveFields_AreOmittedUnlessEveryCategoryIsAllowed)
    {
        ContextBuilder builder;
        ToolRegistry registry;
        Conversation conversation;
        DesignContextSnapshot snapshot;
        snapshot.requirementsSummary = "r1 [geometry] secret requirement";
        snapshot.designPlanSummary = "secret plan with verification";
        snapshot.visualReviewSummary = "secret visual review";

        PrivacySettings privacy;
        privacy.allowModelMetadata = false;
        auto const restricted = builder.build(conversation, registry, privacy, snapshot);
        auto const restrictedText = liveContextText(restricted, restricted.messages.size() - 1);
        EXPECT_EQ(restrictedText.find("secret requirement"), std::string::npos);
        EXPECT_EQ(restrictedText.find("secret plan"), std::string::npos);
        EXPECT_EQ(restrictedText.find("secret visual review"), std::string::npos);

        privacy.allowModelMetadata = true;
        auto const allowed = builder.build(conversation, registry, privacy, snapshot);
        auto const allowedText = liveContextText(allowed, allowed.messages.size() - 1);
        EXPECT_NE(allowedText.find("secret requirement"), std::string::npos);
        EXPECT_NE(allowedText.find("secret plan"), std::string::npos);
        EXPECT_NE(allowedText.find("secret visual review"), std::string::npos);
    }

    TEST(ContextBuilder, ConversationTextHidden_SummaryIsNotInjected)
    {
        ContextBuilder builder;
        builder.setSummary("Secret plan details.", PrivacySettings{});
        ToolRegistry registry;
        PrivacySettings privacy;
        privacy.allowConversationText = false;

        Conversation conversation;
        conversation.appendUserText("Model the rim.");

        // Act
        auto const request =
          builder.build(conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);

        // Assert
        for (std::size_t i = 0; i < request.messages.size(); ++i)
        {
            EXPECT_EQ(liveContextText(request, i).find("Secret plan details."), std::string::npos);
        }
    }

    TEST(ContextBuilder, LegacySummary_RequiresRawGeometryAndImagePermissions)
    {
        ContextBuilder builder;
        // The one-argument API represents a legacy summary with unknown provenance.
        builder.setSummary("secret legacy summary");
        ToolRegistry registry;
        Conversation conversation;
        conversation.appendUserText("visible request");
        PrivacySettings privacy;

        auto const restricted = builder.build(
          conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);
        for (std::size_t i = 0; i < restricted.messages.size(); ++i)
        {
            EXPECT_EQ(liveContextText(restricted, i).find("secret legacy summary"),
                      std::string::npos);
        }

        privacy = gladius::agent::allPrivacyAllowed();
        auto const allowed = builder.build(
          conversation, registry, privacy, {}, nullptr, /*appendLiveContext=*/false);
        bool sawSummary = false;
        for (std::size_t i = 0; i < allowed.messages.size(); ++i)
        {
            sawSummary = sawSummary
                         || liveContextText(allowed, i).find("secret legacy summary")
                              != std::string::npos;
        }
        EXPECT_TRUE(sawSummary);
    }
} // namespace agent::tests

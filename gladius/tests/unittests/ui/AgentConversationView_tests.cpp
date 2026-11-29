/**
 * @file AgentConversationView_tests.cpp
 * @brief Backend-less ImGui tests for the Design Agent transcript view.
 * @details The transcript is draw-list composition (measured rows, role chips, wrapped text), so a
 *          headless frame is the only way to check it: these tests assert that the turn column lines
 *          up with the phase rail above, that a collapsed transcript keeps only the newest turns,
 *          that a repeated speaker does not get a second role line, and that the tool trace stays
 *          out of the way unless it was asked for.
 */

#include "ui/AgentConversationView.h"
#include "ui/AgentPanelMetrics.h"
#include "ui/AgentPanels.h"
#include "ui/ImageViewerWindow.h"

#include "../agent/Conversation.h"

#include <gtest/gtest.h>
#include <imgui.h>

#include <algorithm>
#include <string>
#include <vector>

namespace gladius::ui::tests
{
    namespace
    {
        /// @brief Conversation with the parts a real run produces, tool calls and results included
        agent::Conversation makeConversation(std::size_t userTurns)
        {
            agent::Conversation conversation;
            for (std::size_t i = 0; i < userTurns; ++i)
            {
                conversation.appendUserText("Request " + std::to_string(i));
                conversation.appendAssistant(
                  "Answer " + std::to_string(i),
                  {agent::ToolCall{"call_" + std::to_string(i),
                                   "set_requirements",
                                   nlohmann::json::object()}});
                conversation.appendToolResult("call_" + std::to_string(i),
                                              nlohmann::json{{"status", "ok"}});
            }
            return conversation;
        }

        /// @brief Renders the transcript the way the panel does and collects what it drew
        class TranscriptFrame
        {
          public:
            TranscriptFrame(float panelWidth, float panelHeight)
              : m_panelWidth(panelWidth),
                m_panelHeight(panelHeight)
            {
            }

            /// @brief Renders twice; the second frame is the settled one.
            struct Facts
            {
                float rowStartX = 0.f;
                float chipX = 0.f;
                float textX = 0.f;
                float rightX = 0.f;
                std::vector<AgentConversationView::TurnLayout> turns;
                int vertices = 0;
            };

            Facts const & render(std::vector<AgentConversationView::Turn> const & turns,
                                 bool & expanded)
            {
                renderOnce(turns, expanded);
                renderOnce(turns, expanded);
                return m_facts;
            }

            /// @brief Renders one frame with the mouse at pos and the left button pressed
            Facts const & clickAt(ImVec2 pos,
                                  std::vector<AgentConversationView::Turn> const & turns,
                                  bool & expanded)
            {
                ImGuiIO & io = ImGui::GetIO();
                io.AddMousePosEvent(pos.x, pos.y);
                io.AddMouseButtonEvent(0, true);
                renderOnce(turns, expanded);
                io.AddMouseButtonEvent(0, false);
                renderOnce(turns, expanded);
                return m_facts;
            }

          private:
            void renderOnce(std::vector<AgentConversationView::Turn> const & turns, bool & expanded)
            {
                ImGuiIO & io = ImGui::GetIO();
                io.DisplaySize = ImVec2(m_panelWidth, m_panelHeight);
                io.DeltaTime = 1.f / 60.f;
                ImGui::NewFrame();

                ImGui::SetNextWindowSize(ImVec2(m_panelWidth, m_panelHeight));
                ImGui::Begin("Design Agent");
                ImGui::BeginChild("WorkflowScroll", ImVec2(0.f, -120.f), true);

                m_facts = Facts{};
                m_facts.rowStartX = ImGui::GetCursorScreenPos().x;
                m_view.render(turns, expanded);
                m_facts.chipX = m_view.lastChipX();
                m_facts.textX = m_view.lastTextX();
                m_facts.turns = m_view.lastTurns();
                m_facts.rightX = ImGui::GetCursorScreenPos().x
                               + ImGui::GetContentRegionAvail().x;

                ImGui::EndChild();
                ImGui::End();
                ImGui::Render();

                for (ImDrawList const * list : ImGui::GetDrawData()->CmdLists)
                {
                    m_facts.vertices += static_cast<int>(list->VtxBuffer.size());
                }
            }

            float m_panelWidth;
            float m_panelHeight;
            Facts m_facts;
            AgentConversationView m_view;
        };

        class TranscriptFrameFixture : public ::testing::Test
        {
          protected:
            void SetUp() override
            {
                m_context = ImGui::CreateContext();
                ImGuiIO & io = ImGui::GetIO();
                io.IniFilename = nullptr;
                io.DisplayFramebufferScale = ImVec2(1.f, 1.f);
                unsigned char * pixels = nullptr;
                int width = 0;
                int height = 0;
                io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
                ASSERT_TRUE(io.Fonts->IsBuilt());
            }

            void TearDown() override
            {
                ImGui::DestroyContext(m_context);
            }

          private:
            ImGuiContext * m_context = nullptr;
        };

        /// @brief Column offsets of the phase rail, so the transcript can be checked against them
        struct RailColumns
        {
            float chip = 0.f;
            float title = 0.f;
        };

        /// @brief Smallest vertex x of anything drawn inside a row band of the last frame
        float minVertexXInRowBand(ImDrawData const * drawData, float rowTop, float rowBottom)
        {
            float minX = 1e9f;
            bool any = false;
            for (ImDrawList const * list : drawData->CmdLists)
            {
                for (ImDrawVert const & vert : list->VtxBuffer)
                {
                    if (vert.pos.y >= rowTop && vert.pos.y <= rowBottom)
                    {
                        minX = std::min(minX, vert.pos.x);
                        any = true;
                    }
                }
            }
            return any ? minX : 0.f;
        }

        /// @brief True when `color` was drawn anywhere of the last frame, as text or as a shape
        bool drawsColor(ImDrawData const * drawData, ImU32 color)
        {
            return std::any_of(drawData->CmdLists.begin(),
                               drawData->CmdLists.end(),
                               [color](ImDrawList const * list) {
                                   return std::any_of(list->VtxBuffer.begin(),
                                                      list->VtxBuffer.end(),
                                                      [color](ImDrawVert const & vert) {
                                                          return vert.col == color;
                                                      });
                               });
        }

        RailColumns expectedColumns()
        {
            float const fs = ImGui::GetFontSize();
            return RailColumns{fs * agentMetrics::railOffset,
                               fs * (agentMetrics::railOffset + agentMetrics::railTextGap
                                     + agentMetrics::chevronGutter)};
        }
    } // namespace

    TEST_F(TranscriptFrameFixture, BuildTurns_ToolTraceExcluded_DropsToolAndSystemMessages)
    {
        agent::Conversation const conversation = makeConversation(2u);

        std::vector<AgentConversationView::Turn> const folded
          = AgentConversationView::buildTurns(conversation, false);
        std::vector<AgentConversationView::Turn> const trace
          = AgentConversationView::buildTurns(conversation, true);

        EXPECT_EQ(folded.size(), 4u);
        EXPECT_EQ(trace.size(), 6u);
        EXPECT_EQ(trace.back().kind, AgentConversationView::TurnKind::Tool);
        for (auto const & turn : folded)
        {
            EXPECT_NE(turn.kind, AgentConversationView::TurnKind::Tool);
        }
    }

    TEST_F(TranscriptFrameFixture, BuildTurns_ToolCallWithoutText_ShowsTheOperation)
    {
        agent::Conversation conversation;
        conversation.appendAssistant("", {agent::ToolCall{"c1", "set_requirements", {}}});

        auto const turns = AgentConversationView::buildTurns(conversation, false);

        ASSERT_EQ(turns.size(), 1u);
        EXPECT_EQ(turns.front().kind, AgentConversationView::TurnKind::Agent);
        EXPECT_EQ(turns.front().body, "Called Set Requirements");
    }

    TEST_F(TranscriptFrameFixture, BuildTurns_ImageOnlyMessage_KeepsTheTurn)
    {
        agent::Conversation conversation;
        conversation.appendUserImage(std::vector<std::byte>(8, std::byte{0x21}));

        auto const turns = AgentConversationView::buildTurns(conversation, false);

        ASSERT_EQ(turns.size(), 1u);
        EXPECT_TRUE(turns.front().hasImage);
        EXPECT_TRUE(turns.front().body.empty());
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_TurnsFitTurnColumn_AliveWithPhaseRailColumns)
    {
        std::vector<AgentConversationView::Turn> const turns
          = AgentConversationView::buildTurns(makeConversation(1u), false);
        TranscriptFrame frame(420.f, 600.f);
        bool expanded = true;
        TranscriptFrame::Facts const & facts = frame.render(turns, expanded);
        RailColumns const columns = expectedColumns();

        EXPECT_NEAR(facts.chipX - facts.rowStartX, columns.chip, 1.f);
        EXPECT_NEAR(facts.textX - facts.rowStartX, columns.title, 1.f);
        ASSERT_FALSE(facts.turns.empty());
        for (auto const & turn : facts.turns)
        {
            EXPECT_GE(turn.min.x, facts.rowStartX);
            EXPECT_LE(turn.max.x, facts.rightX);
            EXPECT_GT(turn.max.y, turn.min.y);
        }
        EXPECT_GT(facts.vertices, 0);
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_MoreTurnsThanBudget_DrawsOnlyTheNewest)
    {
        std::vector<AgentConversationView::Turn> const turns
          = AgentConversationView::buildTurns(makeConversation(6u), false);
        TranscriptFrame frame(420.f, 600.f);
        bool collapsed = false;
        TranscriptFrame::Facts const & collapsedFacts = frame.render(turns, collapsed);

        EXPECT_EQ(turns.size(), 12u);
        EXPECT_EQ(collapsedFacts.turns.size(), 4u);
        EXPECT_EQ(collapsedFacts.turns.back().kind, AgentConversationView::TurnKind::Agent);
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_ClickCollapsedTurn_ExpandsTheTranscript)
    {
        std::vector<AgentConversationView::Turn> const turns
          = AgentConversationView::buildTurns(makeConversation(6u), false);
        TranscriptFrame frame(420.f, 600.f);
        bool expanded = false;
        TranscriptFrame::Facts const & collapsed = frame.render(turns, expanded);
        ASSERT_FALSE(expanded);

        AgentConversationView::TurnLayout const & first = collapsed.turns.front();
        TranscriptFrame::Facts const & after
          = frame.clickAt(ImVec2(first.textX + 10.f, (first.min.y + first.max.y) * 0.5f),
                          turns,
                          expanded);

        EXPECT_TRUE(expanded);
        EXPECT_EQ(after.turns.size(), turns.size());
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_LongBodyWhileCollapsed_IsMarkedTruncated)
    {
        std::vector<AgentConversationView::Turn> turns;
        turns.push_back(AgentConversationView::Turn{
          AgentConversationView::TurnKind::Agent,
          "Agent",
          "The screw axis has to be fixed before the jaw angle, because the opening requirement "
          "follows from the throat length and not the other way round, and a thin jaw root is a "
          "sign the throat is too short rather than that the jaw needs more material.",
          false});
        TranscriptFrame frame(420.f, 600.f);
        bool collapsed = false;
        TranscriptFrame::Facts const & facts = frame.render(turns, collapsed);

        ASSERT_EQ(facts.turns.size(), 1u);
        EXPECT_TRUE(facts.turns.front().truncated);
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_SecondTurnOfSameSpeaker_SkipsTheRoleLine)
    {
        using Turn = AgentConversationView::Turn;
        using TurnKind = AgentConversationView::TurnKind;
        std::vector<Turn> turns{
          Turn{TurnKind::User, "You", "one", false},
          Turn{TurnKind::User, "You", "two", false},
        };

        TranscriptFrame frame(420.f, 600.f);
        bool expanded = true;
        TranscriptFrame::Facts const & facts = frame.render(turns, expanded);
        ASSERT_EQ(facts.turns.size(), 2u);

        float const lineHeight = ImGui::GetTextLineHeightWithSpacing();
        float const fs = ImGui::GetFontSize();
        auto heightOf = [](AgentConversationView::TurnLayout const & t) {
            return t.max.y - t.min.y;
        };
        float const withRole = heightOf(facts.turns.front());
        float const withoutRole = heightOf(facts.turns.back());
        EXPECT_NEAR(withRole - withoutRole,
                    lineHeight + fs * agentMetrics::turnRoleLineGap,
                    0.01f);
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_SpeakersAndDisclosureRow_NeverUseTheAccentColour)
    {
        // Who spoke and what the disclosure row is are not statuses, so neither may be painted with
        // the theme accent: in the shipped theme the accent is red and reads as a failure.
        std::vector<AgentConversationView::Turn> const turns
          = AgentConversationView::buildTurns(makeConversation(6u), false);
        TranscriptFrame frame(420.f, 600.f);
        bool collapsed = false;
        TranscriptFrame::Facts const & facts = frame.render(turns, collapsed);
        ASSERT_FALSE(facts.turns.empty());

        ImDrawData const * drawData = ImGui::GetDrawData();
        ImU32 const accent = ImGui::GetColorU32(ImGui::GetStyleColorVec4(ImGuiCol_SliderGrab));
        EXPECT_TRUE(drawsColor(drawData, ImGui::GetColorU32(ImGuiCol_Text)));
        EXPECT_FALSE(drawsColor(drawData, accent));
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_NarrowPanelRowsStayInsideChildWindow)
    {
        std::vector<AgentConversationView::Turn> const turns
          = AgentConversationView::buildTurns(makeConversation(2u), true);
        TranscriptFrame frame(240.f, 600.f);
        bool expanded = false;
        TranscriptFrame::Facts const & facts = frame.render(turns, expanded);

        ASSERT_FALSE(facts.turns.empty());
        for (auto const & turn : facts.turns)
        {
            EXPECT_GT(turn.max.x, turn.textX);
            EXPECT_LE(turn.max.x, facts.rightX);
        }
    }

    TEST_F(TranscriptFrameFixture, RenderEmptyHint_NoTurns_ReservesRowAtTurnColumn)
    {
        AgentConversationView view;
        ImGuiIO & io = ImGui::GetIO();
        io.DisplaySize = ImVec2(420.f, 600.f);
        io.DeltaTime = 1.f / 60.f;
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(420.f, 600.f));
        ImGui::Begin("Design Agent");
        ImGui::BeginChild("WorkflowScroll", ImVec2(0.f, -120.f), true);
        float const rowStartX = ImGui::GetCursorScreenPos().x;
        view.renderEmptyHint();
        float const rowTop = ImGui::GetItemRectMin().y;
        float const rowBottom = ImGui::GetItemRectMax().y;
        ImGui::EndChild();
        ImGui::End();
        ImGui::Render();

        RailColumns const columns = expectedColumns();
        EXPECT_TRUE(view.lastTurns().empty());
        EXPECT_NEAR(view.lastChipX() - rowStartX, columns.chip, 1.f);
        EXPECT_GT(view.lastTextX(), view.lastChipX());
        // The hint is drawn, not submitted, so only the geometry proves where it landed. Nothing
        // else occupies that row, so no glyph may start left of the turn column.
        EXPECT_GE(minVertexXInRowBand(ImGui::GetDrawData(), rowTop, rowBottom),
                  view.lastTextX() - 1.f);
    }

    TEST_F(TranscriptFrameFixture, BuildTurns_ExtractsUserAndToolImagesWithLabels)
    {
        agent::Conversation conversation;
        conversation.appendUserImage({std::byte{0x89}, std::byte{0x50}}, "image/png");
        conversation.appendUserLabeledImage(
          "Image from inspect_plane_intersection. Inspect the geometry.",
          {std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}},
          "image/png");

        std::vector<AgentConversationView::Turn> const turns =
          AgentConversationView::buildTurns(conversation, false);
        ASSERT_EQ(turns.size(), 2u);
        ASSERT_EQ(turns[0].images.size(), 1u);
        EXPECT_EQ(turns[0].images[0].label, "Attached image");
        EXPECT_EQ(turns[0].images[0].bytes.size(), 2u);

        ASSERT_EQ(turns[1].images.size(), 1u);
        EXPECT_EQ(turns[1].images[0].label, "Image from inspect_plane_intersection");
        EXPECT_EQ(turns[1].images[0].bytes.size(), 3u);
    }

    TEST_F(TranscriptFrameFixture, RenderTurns_WithTextureResolver_ExpandsRowForThumbnails)
    {
        agent::Conversation conversation;
        conversation.appendUserLabeledImage(
          "Image from capture_viewport. Inspect.",
          {std::byte{0x89}, std::byte{0x50}},
          "image/png");

        std::vector<AgentConversationView::Turn> const turns =
          AgentConversationView::buildTurns(conversation, false);

        AgentConversationView view;
        ImGuiIO & io = ImGui::GetIO();
        io.DisplaySize = ImVec2(420.f, 600.f);
        io.DeltaTime = 1.f / 60.f;

        bool expanded = false;
        auto resolver = [](std::string const &, std::vector<std::byte> const &, int & w, int & h) {
            w = 200;
            h = 100;
            return std::uintptr_t{42u};
        };

        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(420.f, 600.f));
        ImGui::Begin("Design Agent");
        ImGui::BeginChild("WorkflowScroll", ImVec2(0.f, -120.f), true);
        view.render(turns, expanded, resolver);
        ImGui::EndChild();
        ImGui::End();
        ImGui::Render();

        ASSERT_EQ(view.lastTurns().size(), 1u);
        float const rowHeight = view.lastTurns()[0].max.y - view.lastTurns()[0].min.y;
        EXPECT_GT(rowHeight, ImGui::GetTextLineHeightWithSpacing() * 2.5f);
    }

    TEST_F(TranscriptFrameFixture, ImageViewerWindow_OpenRenderAndClose)
    {
        ImageViewerWindow viewer;
        EXPECT_FALSE(viewer.isOpen());

        std::string updatedComment;
        viewer.openWithComment(
          ImageViewerWindow::ImageEntry{
            "att_1", "ref.png", {std::byte{0x89}, std::byte{0x50}}, "image/png"},
          "Initial comment",
          [&](std::string const & c) { updatedComment = c; });

        EXPECT_TRUE(viewer.isOpen());
        EXPECT_EQ(viewer.currentKey(), "att_1");

        ImGuiIO & io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1024.f, 768.f);
        io.DeltaTime = 1.f / 60.f;
        ImGui::NewFrame();
        viewer.render([](std::string const &, std::vector<std::byte> const &, int & w, int & h) {
            w = 640;
            h = 480;
            return std::uintptr_t{99u};
        });
        ImGui::Render();

        EXPECT_TRUE(viewer.isOpen());
        viewer.close();
        EXPECT_FALSE(viewer.isOpen());
    }

    TEST(AgentImageDecode, DecodeImageToRgba_SupportsJpegAndPngAndRejectsInvalidBytes)
    {
        // 2x2 solid RGB JPEG
        static constexpr unsigned char kTinyJpeg[] = {
          0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00, 0x00,
          0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x08, 0x06, 0x06, 0x07, 0x06,
          0x05, 0x08, 0x07, 0x07, 0x07, 0x09, 0x09, 0x08, 0x0a, 0x0c, 0x14, 0x0d, 0x0c, 0x0b, 0x0b,
          0x0c, 0x19, 0x12, 0x13, 0x0f, 0x14, 0x1d, 0x1a, 0x1f, 0x1e, 0x1d, 0x1a, 0x1c, 0x1c, 0x20,
          0x24, 0x2e, 0x27, 0x20, 0x22, 0x2c, 0x23, 0x1c, 0x1c, 0x28, 0x37, 0x29, 0x2c, 0x30, 0x31,
          0x34, 0x34, 0x34, 0x1f, 0x27, 0x39, 0x3d, 0x38, 0x32, 0x3c, 0x2e, 0x33, 0x34, 0x32, 0xff,
          0xdb, 0x00, 0x43, 0x01, 0x09, 0x09, 0x09, 0x0c, 0x0b, 0x0c, 0x18, 0x0d, 0x0d, 0x18, 0x32,
          0x21, 0x1c, 0x21, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
          0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
          0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
          0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0xff, 0xc0, 0x00, 0x11, 0x08, 0x00, 0x02,
          0x00, 0x02, 0x03, 0x01, 0x22, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xff, 0xc4, 0x00,
          0x1f, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b,
          0xff, 0xc4, 0x00, 0xb5, 0x10, 0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05,
          0x04, 0x04, 0x00, 0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
          0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
          0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a,
          0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37,
          0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56,
          0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75,
          0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93,
          0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
          0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6,
          0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
          0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
          0xf8, 0xf9, 0xfa, 0xff, 0xc4, 0x00, 0x1f, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01,
          0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
          0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0xff, 0xc4, 0x00, 0xb5, 0x11, 0x00, 0x02, 0x01, 0x02,
          0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77, 0x00, 0x01, 0x02,
          0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22,
          0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15,
          0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
          0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
          0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66,
          0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84,
          0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a,
          0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
          0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
          0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
          0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xff, 0xda, 0x00, 0x0c, 0x03, 0x01,
          0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3f, 0x00, 0x8e, 0x8a, 0x28, 0xaf, 0x9a, 0x3e, 0xc0,
          0xff, 0xd9};

        // 2x2 solid RGB PNG
        static constexpr unsigned char kTinyPng[] = {
          0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
          0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x08, 0x02, 0x00, 0x00,
          0x00, 0xfd, 0xd4, 0x9a, 0x73, 0x00, 0x00, 0x00, 0x16, 0x49, 0x44, 0x41, 0x54, 0x78,
          0x9c, 0x63, 0x3c, 0x91, 0x62, 0xc4, 0xc0, 0xc0, 0xc0, 0xc4, 0xc0, 0xc0, 0xc0, 0xc0,
          0xc0, 0x00, 0x00, 0x11, 0x28, 0x01, 0x62, 0xa6, 0x20, 0x2a, 0xa0, 0x00, 0x00, 0x00,
          0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

        auto toBytes = [](unsigned char const * data, std::size_t len) {
            std::vector<std::byte> out(len);
            std::transform(data, data + len, out.begin(), [](unsigned char c) {
                return static_cast<std::byte>(c);
            });
            return out;
        };

        std::vector<unsigned char> rgba;
        unsigned w = 0;
        unsigned h = 0;

        ASSERT_TRUE(decodeImageToRgba(toBytes(kTinyJpeg, sizeof(kTinyJpeg)), rgba, w, h));
        EXPECT_EQ(w, 2u);
        EXPECT_EQ(h, 2u);
        EXPECT_EQ(rgba.size(), 16u);

        ASSERT_TRUE(decodeImageToRgba(toBytes(kTinyPng, sizeof(kTinyPng)), rgba, w, h));
        EXPECT_EQ(w, 2u);
        EXPECT_EQ(h, 2u);
        EXPECT_EQ(rgba.size(), 16u);

        std::vector<std::byte> const invalid = {std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
        EXPECT_FALSE(decodeImageToRgba(invalid, rgba, w, h));
        EXPECT_EQ(w, 0u);
        EXPECT_EQ(h, 0u);
        EXPECT_TRUE(rgba.empty());
    }
} // namespace gladius::ui::tests

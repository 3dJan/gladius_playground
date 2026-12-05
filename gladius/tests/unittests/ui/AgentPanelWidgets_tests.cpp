/**
 * @file AgentPanelWidgets_tests.cpp
 * @brief Backend-less ImGui tests for the Design Agent draw-list helpers.
 * @details The circular preview thumb carries a backend texture handle, which is a pointer on every
 *          supported backend. A headless frame proves the handle reaches the draw list unchanged:
 *          narrowing it to 32 bits would hand the GPU driver a truncated pointer, and nothing in the
 *          drawing itself would notice because ImGui accepts any ImTextureID without validating it.
 */

#include "ui/AgentPanelWidgets.h"

#include <gtest/gtest.h>
#include <imgui.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace gladius::ui::tests
{
    namespace
    {
        /// @brief A handle whose top 32 bits are set: what an arm64 heap pointer looks like
        constexpr std::uintptr_t kHighHandle = std::uintptr_t{0xe257e6d0'00000001ull};

        class DrawListFixture : public ::testing::Test
        {
          protected:
            void SetUp() override
            {
                m_context = ImGui::CreateContext();
                ImGuiIO & io = ImGui::GetIO();
                io.IniFilename = nullptr;
                // The placeholder branch measures the icon glyph, so the font atlas has to exist.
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

        /// @brief Texture ids bound by `drawList`, in draw order
        std::vector<ImTextureID> boundTextureIds(ImDrawList const & drawList)
        {
            std::vector<ImTextureID> ids;
            for (ImDrawCmd const & cmd : drawList.CmdBuffer)
            {
                ids.push_back(cmd.TextureId);
            }
            return ids;
        }

        /// @brief Runs `draw` in one frame, copies out the colour of every vertex it drew, and
        ///        returns the texture ids the frame bound.
        /// @details The colours are copied here instead of read later, and off the window's own draw
        ///          list rather than the frame's draw data: only the list keeps what a frame drew,
        ///          and the fixture destroys the context when the test ends.
        template <typename Draw>
        std::vector<ImTextureID> textureIdsInFrame(Draw && draw, std::vector<ImU32> & outColors)
        {
            ImGuiIO & io = ImGui::GetIO();
            io.DisplaySize = ImVec2(360.f, 700.f);
            io.DeltaTime = 1.f / 60.f;

            ImDrawList * target = nullptr;
            ImGui::NewFrame();
            ImGui::Begin("Design Agent");
            target = ImGui::GetWindowDrawList();
            draw(*target);
            ImGui::End();
            ImGui::Render();

            outColors.clear();
            for (ImDrawVert const & vert : target->VtxBuffer)
            {
                outColors.push_back(vert.col);
            }
            return boundTextureIds(*target);
        }

        /// @brief True when any captured vertex carries the RGB hue of `color`
        bool containsHue(std::vector<ImU32> const & colors, ImU32 color)
        {
            ImU32 const hue = color & 0x00FFFFFFu;
            return std::any_of(colors.begin(), colors.end(), [hue](ImU32 const drawn) {
                return (drawn & 0x00FFFFFFu) == hue;
            });
        }
    } // namespace

    TEST_F(DrawListFixture, DrawCircularThumb_WithHighTextureHandle_KeepsEveryBit)
    {
        std::vector<ImU32> colors;
        std::vector<ImTextureID> const ids
          = textureIdsInFrame([](ImDrawList & drawList) {
                agentWidgets::drawCircularThumb(
                  drawList, ImVec2(32.f, 32.f), 12.f, static_cast<ImTextureID>(kHighHandle));
            },
                              colors);

        // The thumb ring is drawn after the image, so the list ends on the unbound id again.
        ASSERT_FALSE(ids.empty());
        EXPECT_EQ(ids.back(), ImTextureID(0));
        EXPECT_NE(std::find(ids.begin(), ids.end(), ImTextureID(kHighHandle)), ids.end());
    }

    TEST_F(DrawListFixture, DrawCircularThumb_WithNoHandle_DrawsPlaceholderWithoutTexture)
    {
        // The placeholder branch draws filled circles and an icon glyph, so it must not bind a
        // texture. It runs inside a frame because ImGui only initialises a draw list for drawing.
        std::vector<ImU32> colors;
        std::vector<ImTextureID> const ids
          = textureIdsInFrame([](ImDrawList & drawList) {
                agentWidgets::drawCircularThumb(drawList, ImVec2(32.f, 32.f), 12.f, 0u);
            },
                              colors);

        EXPECT_TRUE(ids.empty() || std::all_of(ids.begin(), ids.end(), [](ImTextureID id) {
            return id == ImTextureID(0);
        }));
    }

    TEST_F(DrawListFixture, DrawRowBand_WhenSelected_DrawsTheSelectionColourAndNeverTheAccent)
    {
        // A selected alternative, configuration or element is a choice, not a failure, so the band
        // carries the selection colour. The shipped theme accent is red and reads as broken.
        std::vector<ImU32> colors;
        textureIdsInFrame([](ImDrawList & drawList) {
            agentWidgets::drawBand(drawList, ImVec2(4.f, 4.f), ImVec2(120.f, 28.f), true, false);
        },
                          colors);

        // Only the hue is compared: ImGui multiplies the fill alpha with the style alpha.
        ImU32 const accent = ImGui::GetColorU32(ImGui::GetStyleColorVec4(ImGuiCol_SliderGrab));
        ImU32 const selection = ImGui::GetColorU32(selectionColor());
        EXPECT_NE(selection, accent) << "the theme accent must not double as the selection colour";
        EXPECT_TRUE(containsHue(colors, selection));
        EXPECT_FALSE(containsHue(colors, accent));
    }

    TEST_F(DrawListFixture, DrawRowBand_WhenOnlyHovered_DrawsNoSignalColour)
    {
        // A hover only says where the mouse is, so it stays in the neutral text colour.
        std::vector<ImU32> colors;
        textureIdsInFrame([](ImDrawList & drawList) {
            agentWidgets::drawBand(drawList, ImVec2(4.f, 4.f), ImVec2(120.f, 28.f), false, true);
        },
                          colors);

        EXPECT_FALSE(containsHue(colors, ImGui::GetColorU32(colorError())));
        EXPECT_FALSE(containsHue(colors, ImGui::GetColorU32(colorWarn())));
        EXPECT_FALSE(containsHue(colors, ImGui::GetColorU32(selectionColor())));
    }
} // namespace gladius::ui::tests
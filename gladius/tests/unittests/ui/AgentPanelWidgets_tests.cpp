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

        /// @brief Runs `draw` against a window's draw list, so the handle is measured where the
        ///        renderer would read it rather than at the call site
        template <typename Draw>
        std::vector<ImTextureID> textureIdsInFrame(Draw && draw)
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

            return boundTextureIds(*target);
        }
    } // namespace

    TEST_F(DrawListFixture, DrawCircularThumb_WithHighTextureHandle_KeepsEveryBit)
    {
        std::vector<ImTextureID> const ids
          = textureIdsInFrame([](ImDrawList & drawList) {
                agentWidgets::drawCircularThumb(
                  drawList, ImVec2(32.f, 32.f), 12.f, static_cast<ImTextureID>(kHighHandle));
            });

        // The thumb ring is drawn after the image, so the list ends on the unbound id again.
        ASSERT_FALSE(ids.empty());
        EXPECT_EQ(ids.back(), ImTextureID(0));
        EXPECT_NE(std::find(ids.begin(), ids.end(), ImTextureID(kHighHandle)), ids.end());
    }

    TEST_F(DrawListFixture, DrawCircularThumb_WithNoHandle_DrawsPlaceholderWithoutTexture)
    {
        // The placeholder branch draws filled circles and an icon glyph, so it must not bind a
        // texture. It runs inside a frame because ImGui only initialises a draw list for drawing.
        std::vector<ImTextureID> const ids
          = textureIdsInFrame([](ImDrawList & drawList) {
                agentWidgets::drawCircularThumb(drawList, ImVec2(32.f, 32.f), 12.f, 0u);
            });

        EXPECT_TRUE(ids.empty() || std::all_of(ids.begin(), ids.end(), [](ImTextureID id) {
            return id == ImTextureID(0);
        }));
    }
} // namespace gladius::ui::tests
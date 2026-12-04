/**
 * @file OverflowMenuBar_render_tests.cpp
 * @brief Backend-less ImGui tests for the auto-collapsing menu bar.
 * @details The preview window's bar keeps its controls reachable on phone-width windows only while
 *          everything it draws stays inside the space that is left at the current cursor position.
 *          Measuring the whole inner window instead let the "..." button land past the window edge,
 *          which hid the quality tier, quality and view controls on a phone.
 */

#include "ui/OverflowMenuBar.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <IconsFontAwesome5.h>
#include <imgui_internal.h>

#include <algorithm>
#include <string>
#include <vector>

namespace gladius::ui::tests
{
    namespace
    {
        /// @brief Where a registered item landed, window-local to the menu bar
        struct ItemFacts
        {
            /// @brief True while the item was drawn in the bar rather than in the "..." menu
            bool inlineInBar = false;
            float minX = 0.f;
            float maxX = 0.f;
        };

        /// @brief Layout facts read back from one rendered menu bar frame
        struct BarFrameFacts
        {
            /// @brief One entry per registered item, in registration order
            std::vector<ItemFacts> items;
            /// @brief True when the bar could not show every registered item inline
            bool collapsed = false;
            /// @brief Right edge of the "..." button while the bar collapsed, else 0
            float ellipsisMaxX = 0.f;
            /// @brief Right edge of the space the bar may draw into, window-local
            float contentMaxX = 0.f;
        };

        /**
         * @brief Renders a menu bar the way RenderWindow::renderMenuBar does: every item is
         *        registered with the overflow helper, which decides what stays inline.
         */
        class BarFrame
        {
          public:
            BarFrame(float windowWidth, std::vector<std::string> labels)
              : m_windowWidth(windowWidth)
              , m_labels(std::move(labels))
            {
            }

            /// @brief Renders twice so the helper has last-frame widths, returns the settled frame.
            BarFrameFacts const & render()
            {
                renderOnce();
                renderOnce();
                return m_facts;
            }

            /// @brief How many registered items the bar showed inline in the last rendered frame.
            int inlineItemCount() const
            {
                return static_cast<int>(
                  std::count_if(m_facts.items.begin(),
                                m_facts.items.end(),
                                [](ItemFacts const & item) { return item.inlineInBar; }));
            }

          private:
            void renderOnce()
            {
                ImGuiIO & io = ImGui::GetIO();
                io.DisplaySize = ImVec2(m_windowWidth, 300.f);
                io.DeltaTime = 1.f / 60.f;
                ImGui::NewFrame();

                ImGui::SetNextWindowSize(ImVec2(m_windowWidth, 300.f));
                ImGui::Begin("Preview", nullptr, ImGuiWindowFlags_MenuBar);
                if (!ImGui::BeginMenuBar())
                {
                    ImGui::End();
                    return;
                }

                m_facts = BarFrameFacts{};
                m_facts.items.assign(m_labels.size(), ItemFacts{});
                m_barWindow = ImGui::GetCurrentWindow();

                OverflowMenuBar overflow;
                overflow.begin("TestBar");
                for (std::size_t i = 0; i < m_labels.size(); ++i)
                {
                    std::string const label = m_labels[i];
                    overflow.item(
                      label.c_str(),
                      [this, i, label]
                      {
                          ImGui::MenuItem(label.c_str());
                          // The same renderer also runs inside the "..." menu; only the rects the
                          // bar itself drew say anything about whether the bar overflowed.
                          if (ImGui::GetCurrentWindow() == m_barWindow)
                          {
                              m_facts.items[i].inlineInBar = true;
                              m_facts.items[i].minX = ImGui::GetItemRectMin().x - m_barWindow->Pos.x;
                              m_facts.items[i].maxX = ImGui::GetItemRectMax().x - m_barWindow->Pos.x;
                          }
                      });
                }
                overflow.end();

                m_facts.contentMaxX = ImGui::GetWindowContentRegionMax().x;
                std::size_t const inlineCount
                  = static_cast<std::size_t>(
                      std::count_if(m_facts.items.begin(),
                                    m_facts.items.end(),
                                    [](ItemFacts const & item) { return item.inlineInBar; }));
                m_facts.collapsed = inlineCount < m_facts.items.size();
                if (m_facts.collapsed)
                {
                    // end() left the "..." button as the last thing it drew in the bar.
                    m_facts.ellipsisMaxX = ImGui::GetItemRectMax().x - m_barWindow->Pos.x;
                }

                ImGui::EndMenuBar();
                ImGui::End();
                ImGui::Render();
            }

            ImGuiWindow * m_barWindow = nullptr;
            float m_windowWidth = 0.f;
            std::vector<std::string> m_labels;
            BarFrameFacts m_facts;
        };

        /// @brief Backend-less ImGui context, enough to submit widgets and read back their rects
        class OverflowBarFixture : public ::testing::Test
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

            ImGuiContext * m_context = nullptr;
        };

        /// @brief The items the preview bar registers with the helper, in bar order
        std::vector<std::string> barLabels()
        {
            // The web preview bar (advanced options off) registers these, in this order.
            return {"Views",
                    "Projection: Perspective",
                    ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View",
                    ICON_FA_CROSSHAIRS "\tPermanent Centering",
                    "Rendering Options"};
        }

        /// @brief Whatever the bar did draw has to stay inside the bar's own space
        void expectNothingDrawnPastWindow(BarFrameFacts const & facts)
        {
            for (auto const & item : facts.items)
            {
                if (!item.inlineInBar)
                {
                    continue;
                }
                EXPECT_GE(item.minX, 0.f);
                EXPECT_LE(item.maxX, facts.contentMaxX);
            }
            if (facts.collapsed)
            {
                // A "..." button outside the window is invisible and un-clickable, which is what
                // hid the controls behind it.
                EXPECT_GE(facts.ellipsisMaxX, 0.f);
                EXPECT_LE(facts.ellipsisMaxX, facts.contentMaxX);
            }
        }
    } // namespace

    TEST_F(OverflowBarFixture, End_WideWindow_KeepsEveryItemInline)
    {
        BarFrame wide(1200.f, barLabels());
        BarFrameFacts const & facts = wide.render();

        EXPECT_FALSE(facts.collapsed);
        for (auto const & item : facts.items)
        {
            EXPECT_TRUE(item.inlineInBar);
        }
        expectNothingDrawnPastWindow(facts);
    }

    TEST_F(OverflowBarFixture, End_PhoneWidth_CollapsesAndStaysInsideWindow)
    {
        BarFrame phone(430.f, barLabels());
        BarFrameFacts const & facts = phone.render();

        // Narrow enough that the bar cannot show everything it was given.
        EXPECT_TRUE(facts.collapsed);
        expectNothingDrawnPastWindow(facts);
    }

    TEST_F(OverflowBarFixture, End_NarrowerThanFirstItem_StillStaysInsideWindow)
    {
        BarFrame tiny(160.f, barLabels());
        BarFrameFacts const & facts = tiny.render();

        EXPECT_TRUE(facts.collapsed);
        expectNothingDrawnPastWindow(facts);
    }

    TEST_F(OverflowBarFixture, End_RepeatedFrames_AtPhoneWidth_KeepTheSameItemsInline)
    {
        // Items folded into "..." are never measured inline, so a zero width for them made the
        // next frame believe they fit again and the bar flipped between both layouts each frame.
        BarFrame phone(430.f, barLabels());
        phone.render();
        int const settled = phone.inlineItemCount();

        for (int frame = 0; frame < 4; ++frame)
        {
            SCOPED_TRACE("frame " + std::to_string(frame));
            phone.render();
            EXPECT_EQ(settled, phone.inlineItemCount());
        }
    }

    TEST_F(OverflowBarFixture, End_AcrossWindowWidths_NeverDrawsPastTheBar)
    {
        // The regression: the bar was measured against the whole inner window, so with the view
        // and projection menus already drawn it kept placing items past the window edge instead of
        // collapsing into "...".
        for (float const width : {240.f, 430.f, 700.f, 1200.f})
        {
            BarFrame bar(width, barLabels());
            BarFrameFacts const & facts = bar.render();
            SCOPED_TRACE("window width " + std::to_string(width));
            expectNothingDrawnPastWindow(facts);
        }
    }

} // namespace gladius::ui::tests

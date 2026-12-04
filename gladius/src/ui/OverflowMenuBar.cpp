#include "OverflowMenuBar.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>

namespace gladius::ui
{
    namespace
    {
        /// Width a bar item takes: text plus the item and frame padding ImGui adds.
        float estimateItemWidth(std::string const & label)
        {
            auto const & style = ImGui::GetStyle();
            // Tab separated labels start with an icon the font draws as a glyph.
            auto const text = label.find('\t') == std::string::npos
                                ? label
                                : label.substr(label.find('\t') + 1);
            return ImGui::CalcTextSize(text.c_str()).x + style.ItemSpacing.x +
                   style.FramePadding.x * 2.f;
        }

        /// Width the "..." button takes at the end of the bar.
        float overflowButtonWidth()
        {
            auto const & style = ImGui::GetStyle();
            return ImGui::CalcTextSize(ICON_FA_ELLIPSIS_H).x + style.ItemSpacing.x * 2.f +
                   style.FramePadding.x * 2.f;
        }
    } // namespace

    std::unordered_map<ImGuiID, OverflowMenuBar::BarState> OverflowMenuBar::s_barStates;

    void OverflowMenuBar::begin(char const * id)
    {
        m_items.clear();
        m_barId = ImGui::GetID(id);
    }

    void OverflowMenuBar::item(char const * label, std::function<void()> render)
    {
        m_items.push_back({label, std::move(render)});
    }

    void OverflowMenuBar::end()
    {
        if (m_items.empty())
        {
            return;
        }

        auto & state = s_barStates[m_barId];

        // Room left in the bar from where it currently is, not the whole inner
        // window width. Items rendered before the overflow bar (for example the
        // view and projection menus) have already taken part of that space, and
        // ignoring them let the "..." collapse off the window edge.
        float const availableWidth =
          ImGui::GetWindowContentRegionMax().x - ImGui::GetCursorPosX();

        float const overflowBtnWidth = overflowButtonWidth();

        // Determine which items fit inline using previous-frame measurements.
        // On the very first frame (no measurements yet) estimate from label text.
        int overflowStart = static_cast<int>(m_items.size()); // all fit by default
        {
            float accum = 0.f;
            for (int i = 0; i < static_cast<int>(m_items.size()); ++i)
            {
                float w = 0.f;
                w = i < static_cast<int>(state.itemWidths.size()) && state.itemWidths[i] > 0.f
                        ? state.itemWidths[i]
                        : estimateItemWidth(m_items[i].label);

                float const reservedForOverflow =
                  (i + 1 < static_cast<int>(m_items.size())) ? overflowBtnWidth : 0.f;

                if (accum + w + reservedForOverflow > availableWidth)
                {
                    overflowStart = i;
                    break;
                }
                accum += w;
            }
        }

        // Resize measurement storage
        state.itemWidths.resize(m_items.size(), 0.f);

        // Render inline items and measure their widths
        for (int i = 0; i < overflowStart; ++i)
        {
            float const beforeX = ImGui::GetCursorPosX();
            m_items[i].render();
            float const afterX = ImGui::GetCursorPosX();
            state.itemWidths[i] = afterX - beforeX;
        }

        // Collapsed items are never measured inline, so keep a label based estimate for
        // them. Leaving them at zero makes the next frame think they fit, which flips the
        // bar between collapsed and expanded every frame.
        for (int i = overflowStart; i < static_cast<int>(m_items.size()); ++i)
        {
            state.itemWidths[i] = estimateItemWidth(m_items[i].label);
        }

        // Render overflow menu if there are items that didn't fit
        if (overflowStart < static_cast<int>(m_items.size()))
        {
            if (ImGui::BeginMenu(ICON_FA_ELLIPSIS_H))
            {
                for (int i = overflowStart; i < static_cast<int>(m_items.size()); ++i)
                {
                    m_items[i].render();
                }
                ImGui::EndMenu();
            }
        }
    }

} // namespace gladius::ui

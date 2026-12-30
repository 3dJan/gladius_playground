#include "RenderWindow.h"

#include <algorithm>
#include <cstdint>
#include <string>

#include <IconsFontAwesome5.h>
#include "Document.h"
#include "ShortcutManager.h"
#include "imgui.h"

namespace gladius::ui
{
    namespace
    {
        constexpr ImVec2 TOOLBAR_BUTTON_SIZE{28.f, 28.f};
        constexpr ImVec2 TOOLBAR_OFFSET{12.f, 12.f};
        constexpr float POPUP_GAP = 6.f;
        constexpr ImVec4 ACTIVE_BUTTON_COLOR{0.20f, 0.35f, 0.46f, 0.50f};
        constexpr ImVec4 ACTIVE_BUTTON_HOVERED_COLOR{0.23f, 0.39f, 0.51f, 0.60f};
        constexpr ImVec4 ACTIVE_BUTTON_PRESSED_COLOR{0.25f, 0.42f, 0.55f, 0.70f};

        ImVec2 offset(ImVec2 a, ImVec2 b)
        {
            return ImVec2{a.x + b.x, a.y + b.y};
        }

        std::string getShortcutLabel(std::shared_ptr<ShortcutManager> const & manager,
                                       char const * actionId)
        {
            if (manager && actionId != nullptr)
            {
                auto const shortcut = manager->getShortcut(std::string(actionId));
                if (!shortcut.isEmpty())
                {
                    return shortcut.toString();
                }
            }
            return {};
        }

        void setTooltipWithShortcut(char const * tooltip,
                                     std::shared_ptr<ShortcutManager> const & manager,
                                     char const * actionId)
        {
            auto const shortcut = getShortcutLabel(manager, actionId);
            if (shortcut.empty())
            {
                ImGui::SetItemTooltip("%s", tooltip);
            }
            else
            {
                ImGui::SetItemTooltip("%s\nShortcut: %s", tooltip, shortcut.c_str());
            }
        }

        bool toolbarButton(char const * icon,
                            char const * id,
                            char const * tooltip,
                            std::shared_ptr<ShortcutManager> const & shortcutManager,
                            char const * actionId,
                            bool active,
                            bool first)
        {
            if (!first)
            {
                ImGui::SameLine();
            }
            if (active)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, ACTIVE_BUTTON_COLOR);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ACTIVE_BUTTON_HOVERED_COLOR);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ACTIVE_BUTTON_PRESSED_COLOR);
            }
            // Wide icon glyphs would otherwise be clipped by the default frame padding;
            // zero padding + centered button text keeps every icon centered in its button.
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.f, 0.f));
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));
            std::string const label = std::string(icon) + "##" + id;
            bool const pressed = ImGui::Button(label.c_str(), TOOLBAR_BUTTON_SIZE);
            ImGui::PopStyleVar(2);
            if (active)
            {
                ImGui::PopStyleColor(3);
            }
            setTooltipWithShortcut(tooltip, shortcutManager, actionId);
            return pressed;
        }

        ImVec2 popupAnchorBelowLastItem()
        {
            ImVec2 const min = ImGui::GetItemRectMin();
            ImVec2 const max = ImGui::GetItemRectMax();
            return ImVec2{min.x, max.y + POPUP_GAP};
        }
    } // anonymous namespace

    std::uint32_t RenderWindow::getRenderingFlags() const
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return m_core->getResourceContext()->getRenderingSettings().flags;
        }
#endif
        return m_neutralRenderSettings.flags;
    }

    void RenderWindow::setRenderingFlags(std::uint32_t flags)
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            m_core->getResourceContext()->getRenderingSettings().flags = flags;
            invalidateView();
            return;
        }
#endif
        m_neutralRenderSettings.flags = flags;
        invalidateViewDueToRenderSettingsChange();
    }

    void RenderWindow::renderViewportToolbar(ImVec2 viewportPos, ImVec2 viewportSize)
    {
        (void) viewportSize;
        ImGuiWindowFlags const windowFlags = ImGuiWindowFlags_NoDecoration |
                                            ImGuiWindowFlags_AlwaysAutoResize |
                                            ImGuiWindowFlags_NoSavedSettings |
                                            ImGuiWindowFlags_NoFocusOnAppearing |
                                            ImGuiWindowFlags_NoNav;
        ImGui::SetNextWindowPos(offset(viewportPos, TOOLBAR_OFFSET), ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.11f, 0.12f, 0.14f, 0.72f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 1.0f, 1.0f, 0.12f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.f, 6.f));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.f, 0.f));

        if (ImGui::Begin("##ViewportToolbar", nullptr, windowFlags))
        {
            bool previewPopupRequested = false;
            bool visibilityPopupRequested = false;
            bool settingsPopupRequested = false;
            ImVec2 previewAnchor{};
            ImVec2 visibilityAnchor{};
            ImVec2 settingsAnchor{};

            {
                bool const selectedNode = m_document != nullptr &&
                                           !m_document->getPreviewRenderTarget().isFullDocument();
                char const * const tooltip =
                  selectedNode ? "Preview: Selected Node\nClick to switch between Full Document and a selected node"
                                : "Preview: Full Document\nClick to switch between Full Document and a selected node";
                previewPopupRequested =
                  toolbarButton(ICON_FA_CUBE,
                                 "PreviewTarget",
                                 tooltip,
                                 m_shortcutManager,
                                 nullptr,
                                 selectedNode,
                                 true);
                previewAnchor = popupAnchorBelowLastItem();
            }

            {
                bool const orthographic =
                  m_camera.getProjectionMode() == compute::ProjectionMode::Orthographic;
                char const * const tooltip = orthographic ? "Projection: Orthographic"
                                                           : "Projection: Perspective";
                if (toolbarButton(ICON_FA_CAMERA,
                                   "ProjectionMode",
                                   tooltip,
                                   m_shortcutManager,
                                   "camera.perspectiveToggle",
                                   orthographic,
                                   false))
                {
                    togglePerspective();
                }
            }

            if (toolbarButton(ICON_FA_EXPAND_ARROWS_ALT,
                               "CenterView",
                               "Center View",
                               m_shortcutManager,
                               "camera.centerView",
                               false,
                               false))
            {
                centerView();
            }

            if (toolbarButton(ICON_FA_CROSSHAIRS,
                               "PermanentCentering",
                               "Permanent Centering",
                               m_shortcutManager,
                               "camera.togglePermanentCentering",
                               m_permanentCenteringEnabled,
                               false))
            {
                togglePermanentCentering();
            }

            {
                bool const cutAway = (getRenderingFlags() & RF_CUT_OFF_OBJECT) != 0u;
                if (toolbarButton(ICON_FA_CUT,
                                   "CrossSection",
                                   "Cross-Section / Cutaway",
                                   m_shortcutManager,
                                   nullptr,
                                   cutAway,
                                   false))
                {
                    setRenderingFlags(getRenderingFlags() ^ RF_CUT_OFF_OBJECT);
                    if (m_renderSettingsChangedCallback)
                    {
                        m_renderSettingsChangedCallback();
                    }
                }
            }

            {
                bool const visibilityActive =
                  (getRenderingFlags() &
                   (RF_SHOW_FINE_GRID | RF_SHOW_BUILDPLATE | RF_SHOW_COORDINATE_SYSTEM |
                    RF_SHOW_FIELD | RF_SHOW_STACK)) != 0u;
                visibilityPopupRequested =
                  toolbarButton(ICON_FA_TH_LARGE,
                                 "Visibility",
                                 "Grid / Bounding Box / Wireframe",
                                 m_shortcutManager,
                                 nullptr,
                                 visibilityActive,
                                 false);
                visibilityAnchor = popupAnchorBelowLastItem();
            }

            if (toolbarButton(ICON_FA_MARKER,
                               "PickComment",
                               "Pick / Comment\nClick a surface in the preview to inspect it",
                               m_shortcutManager,
                               nullptr,
                               m_pickComment.isEnabled(),
                               false))
            {
                m_pickComment.setEnabled(!m_pickComment.isEnabled());
            }

            {
                bool const popupOpen = ImGui::IsPopupOpen("ViewportSettings");
                settingsPopupRequested =
                  toolbarButton(ICON_FA_COG,
                                 "Settings",
                                 "Viewport Settings",
                                 m_shortcutManager,
                                 nullptr,
                                 popupOpen,
                                 false);
                settingsAnchor = popupAnchorBelowLastItem();
            }

            if (previewPopupRequested)
            {
                ImGui::OpenPopup("ViewportPreview");
            }
            ImGui::SetNextWindowPos(previewAnchor, ImGuiCond_Always);
            if (ImGui::BeginPopup("ViewportPreview"))
            {
                if (m_document != nullptr)
                {
                    auto const options = m_document->getPreviewRenderTargetOptions();
                    auto const activeTarget = m_document->getPreviewRenderTarget();
                    for (std::size_t i = 0; i < options.size(); ++i)
                    {
                        auto const & option = options[i];
                        if (i == 1)
                        {
                            ImGui::Separator();
                        }
                        std::string label;
                        if (option.depth > 0)
                        {
                            label.append(option.depth * 2, ' ');
                        }
                        label += option.label;
                        label += "##preview_target_" + std::to_string(i);
                        bool const selected = option.target.matchesSelection(activeTarget);
                        if (ImGui::MenuItem(label.c_str(), nullptr, selected) && !selected)
                        {
                            m_document->setPreviewRenderTarget(option.target);
                            invalidateViewDuetoModelUpdate();
                        }
                    }
                    if (options.empty())
                    {
                        ImGui::TextUnformatted("No selectable objects");
                    }
                }
                ImGui::EndPopup();
            }

            if (visibilityPopupRequested)
            {
                ImGui::OpenPopup("ViewportVisibility");
            }
            ImGui::SetNextWindowPos(visibilityAnchor, ImGuiCond_Always);
            if (ImGui::BeginPopup("ViewportVisibility"))
            {
                int flagsValue = static_cast<int>(getRenderingFlags());
                bool changed = false;
                changed |= ImGui::CheckboxFlags("Show Build Plate", &flagsValue, RF_SHOW_BUILDPLATE);
                changed |= ImGui::CheckboxFlags("Show Fine Grid", &flagsValue, RF_SHOW_FINE_GRID);
                changed |= ImGui::CheckboxFlags(
                  "Show Coordinate System", &flagsValue, RF_SHOW_COORDINATE_SYSTEM);
                changed |= ImGui::CheckboxFlags("Show Field", &flagsValue, RF_SHOW_FIELD);
                changed |= ImGui::CheckboxFlags("Show Stack", &flagsValue, RF_SHOW_STACK);
                if (changed)
                {
                    setRenderingFlags(static_cast<std::uint32_t>(flagsValue));
                    if (m_renderSettingsChangedCallback)
                    {
                        m_renderSettingsChangedCallback();
                    }
                }
                ImGui::EndPopup();
            }

            if (settingsPopupRequested)
            {
                ImGui::OpenPopup("ViewportSettings");
            }
            ImGui::SetNextWindowPos(settingsAnchor, ImGuiCond_Always);
            renderViewportSettingsPopup(m_neutralBackendActive);
        }
        ImGui::End();
        ImGui::PopStyleVar(5);
        ImGui::PopStyleColor(2);
    }
}

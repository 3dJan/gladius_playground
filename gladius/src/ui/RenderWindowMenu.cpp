#include "RenderWindow.h"

#include <cstdint>
#include <string>

#include <IconsFontAwesome5.h>
#include "Document.h"
#include "OverflowMenuBar.h"
#include "ShortcutManager.h"
#include "Widgets.h"
#include "compute/ComputeBackendSettings.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif
#include "imgui.h"
#include "RenderTranslucencyControls.h"

namespace gladius::ui
{

    void RenderWindow::renderMenuBar(bool includeAdvancedOptions)
    {
        if (!ImGui::BeginMenuBar())
        {
            return;
        }

        OverflowMenuBar overflow;
        overflow.begin("RenderWindowBar");

#ifndef __EMSCRIPTEN__
        overflow.item("Pick / Comment", [&] { m_pickComment.renderMenu(); });
#endif

        // Registered through the overflow bar as well: at phone width even the
        // first item has to be able to collapse, otherwise nothing is reachable.
        overflow.item("Views",
                      [&]
                      {
                          if (ImGui::BeginMenu("Views"))
                          {
                              if (ImGui::MenuItem("Front"))
                              {
                                  setFrontView();
                              }
                              if (ImGui::MenuItem("Back"))
                              {
                                  setBackView();
                              }
                              if (ImGui::MenuItem("Left"))
                              {
                                  setLeftView();
                              }
                              if (ImGui::MenuItem("Right"))
                              {
                                  setRightView();
                              }
                              if (ImGui::MenuItem("Top"))
                              {
                                  setTopView();
                              }
                              if (ImGui::MenuItem("Bottom"))
                              {
                                  setBottomView();
                              }
                              ImGui::Separator();
                              if (ImGui::MenuItem("Isometric"))
                              {
                                  setIsometricView();
                              }
                              ImGui::EndMenu();
                          }
                      });

        std::vector<PreviewRenderTargetOption> previewOptions;
        PreviewRenderTarget activePreviewTarget;
        std::string previewMenuLabel;
        if (m_document != nullptr)
        {
            previewOptions = m_document->getPreviewRenderTargetOptions();
            activePreviewTarget = m_document->getPreviewRenderTarget();

            std::string displayLabel =
              activePreviewTarget.label.empty() ? "Full Document" : activePreviewTarget.label;
            constexpr std::size_t maxLabelLength = 28;
            if (displayLabel.size() > maxLabelLength)
            {
                displayLabel = displayLabel.substr(0, maxLabelLength - 3) + "...";
            }
            previewMenuLabel = "Preview: " + displayLabel + "###preview_target_menu";

            overflow.item(
              previewMenuLabel.c_str(),
              [&]
              {
                  bool const hasSelectableItems = previewOptions.size() > 1;
                  if (ImGui::BeginMenu(previewMenuLabel.c_str(), hasSelectableItems))
                  {
                      for (std::size_t i = 0; i < previewOptions.size(); ++i)
                      {
                          auto const & option = previewOptions[i];
                          if (i == 1)
                          {
                              ImGui::Separator();
                          }

                          std::string itemLabel;
                          if (option.depth > 0)
                          {
                              itemLabel.append(option.depth * 2, ' ');
                          }
                          itemLabel += option.label;
                          itemLabel += "##preview_target_" + std::to_string(i);

                          bool const isSelected =
                            option.target.matchesSelection(activePreviewTarget);
                          if (ImGui::MenuItem(itemLabel.c_str(), nullptr, isSelected))
                          {
                              if (!isSelected)
                              {
                                  m_document->setPreviewRenderTarget(option.target);
                                  invalidateViewDuetoModelUpdate();
                              }
                          }
                      }
                      ImGui::EndMenu();
                  }
                  else if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                  {
                      if (!hasSelectableItems)
                      {
                          ImGui::SetTooltip("No selectable objects or components in document");
                      }
                      else if (!activePreviewTarget.label.empty())
                      {
                          ImGui::SetTooltip("Preview target: %s",
                                            activePreviewTarget.label.c_str());
                      }
                  }
              });
        }

        auto const projectionLabel =
          m_camera.getProjectionMode() == compute::ProjectionMode::Perspective
            ? "Projection: Perspective"
            : "Projection: Orthographic";

        // Registered like every other bar item: OverflowMenuBar decides per frame
        // whether it still fits inline or has to collapse into the "..." menu,
        // which is what keeps the bar usable on phone-width windows.
        overflow.item(projectionLabel,
                      [&]
                      {
                          if (ImGui::MenuItem(projectionLabel))
                          {
                              togglePerspective();
                          }
                      });

        overflow.item(ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View",
                      [&]
                      {
                          if (ImGui::MenuItem(reinterpret_cast<char const *>(
                                ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View")))
                          {
                              // Requesting the centering unconditionally is what the render loop
                              // expects: it re-probes the bounding box every frame and keeps the
                              // request pending until usable bounds arrive.
                              centerView();
                          }
                      });

        overflow.item(ICON_FA_CROSSHAIRS "\tPermanent Centering",
                      [&]
                      {
                          if (ImGui::MenuItem(reinterpret_cast<char const *>(
                                                ICON_FA_CROSSHAIRS "\tPermanent Centering"),
                                              nullptr,
                                              m_permanentCenteringEnabled))
                          {
                              togglePermanentCentering();
                          }

                          if (ImGui::IsItemHovered())
                          {
                              std::string shortcutText = "No shortcut assigned";
                              if (m_shortcutManager)
                              {
                                  auto const shortcut = m_shortcutManager->getShortcut(
                                    "camera.togglePermanentCentering");
                                  if (!shortcut.isEmpty())
                                  {
                                      shortcutText = shortcut.toString();
                                  }
                              }

                              ImGui::SetTooltip(
                                "Automatically center view when model changes, camera moves, or "
                                "viewport resizes\nShortcut: %s",
                                shortcutText.c_str());
                          }
                      });

        if (includeAdvancedOptions)
        {
            overflow.item(ICON_FA_ROBOT "\tHQ",
                          [&]
                          {
                              bool const wasHighQualityEnabled = m_enableHQRendering;
                              toggleButton(
                                {reinterpret_cast<char const *>(ICON_FA_ROBOT "\tHQ")},
                                &m_enableHQRendering);
                              if (wasHighQualityEnabled != m_enableHQRendering &&
                                  m_renderSettingsChangedCallback)
                              {
                                  m_renderSettingsChangedCallback();
                              }
                          });
        }

        overflow.item("Rendering Options",
                      [&]
                      {
#if defined(GLADIUS_ENABLE_OPENCL)
                          bool const hasOpenCLCore = m_core != nullptr;
#else
                          bool const hasOpenCLCore = false;
#endif
                          int renderingFlags = 0;
                          float quality = m_renderWindowState.renderQuality;
#if defined(GLADIUS_ENABLE_OPENCL)
                          if (hasOpenCLCore)
                          {
                              renderingFlags = static_cast<int>(
                                m_core->getResourceContext()->getRenderingSettings().flags);
                              quality = m_core->getResourceContext()->getRenderingSettings().quality;
                          }
#endif
                          if (!hasOpenCLCore && m_neutralBackendActive)
                          {
                              renderingFlags = static_cast<int>(m_neutralRenderSettings.flags);
                              quality = m_neutralRenderSettings.quality;
                          }

                          bool flagsChanged = false;
                          bool settingsChanged = false;
                          // Named rather than "...": the overflow bar already has its own
                          // "..." button, and two unnamed levels in a row is unreadable.
                          if (ImGui::BeginMenu("Settings"))
                          {
                              flagsChanged |= ImGui::CheckboxFlags(
                                "Show Build Plate", &renderingFlags, RF_SHOW_BUILDPLATE);
                              flagsChanged |= ImGui::CheckboxFlags(
                                "Cut Off Object", &renderingFlags, RF_CUT_OFF_OBJECT);
                              flagsChanged |= ImGui::CheckboxFlags(
                                "Show Field", &renderingFlags, RF_SHOW_FIELD);
                              flagsChanged |= ImGui::CheckboxFlags(
                                "Show Stack", &renderingFlags, RF_SHOW_STACK);
                              flagsChanged |= ImGui::CheckboxFlags(
                                "Show Coordinate System", &renderingFlags, RF_SHOW_COORDINATE_SYSTEM);
                              flagsChanged |= ImGui::CheckboxFlags(
                                "Show Fine Grid", &renderingFlags, RF_SHOW_FINE_GRID);

                              // Commit these flags before the translucency control edits
                              // the same settings object below.
                              if (flagsChanged)
                              {
#if defined(GLADIUS_ENABLE_OPENCL)
                                  if (hasOpenCLCore)
                                  {
                                      m_core->getResourceContext()->getRenderingSettings().flags =
                                        renderingFlags;
                                  }
#endif
                                  if (!hasOpenCLCore && m_neutralBackendActive)
                                  {
                                      m_neutralRenderSettings.flags =
                                        static_cast<std::uint32_t>(renderingFlags);
                                  }
                              }

                              // Separate from the snapshot flags: the gate is applied per frame
                              // after the acceleration policy adds RF_USE_PRECOMPUTED_SDF.
                              if (ImGui::Checkbox(
                                    "Precomputed SDF Acceleration",
                                    &m_precomputedSdfAccelerationEnabled))
                              {
                                  savePrecomputedSdfAccelerationEnabled(
                                    m_precomputedSdfAccelerationEnabled);
                                  settingsChanged = true;
                                  invalidateViewDueToRenderSettingsChange();
                              }
                              if (ImGui::IsItemHovered())
                              {
                                  ImGui::SetTooltip(
                                    "Let rendered frames sample the prebaked 3D SDF texture to "
                                    "skip empty-space rays. Disable to force the exact analytic "
                                    "march on every frame.");
                              }

                              ImGui::Separator();
                              ImGui::SetNextItemWidth(150.f * m_uiScale);
                              bool const qualityChanged =
                                ImGui::SliderFloat("Quality", &quality, 0.1f, 2.0f);

                              if (ImGui::IsItemHovered())
                              {
                                  ImGui::SetTooltip(
                                    "Rendering quality (0.1 = Fast, 2.0 = Highest Quality)");
                              }
                              if (qualityChanged)
                              {
#if defined(GLADIUS_ENABLE_OPENCL)
                                  if (hasOpenCLCore)
                                  {
                                      m_core->getResourceContext()->getRenderingSettings().quality =
                                        quality;
                                  }
#endif
                                  if (!hasOpenCLCore && m_neutralBackendActive)
                                  {
                                      m_neutralRenderSettings.quality = quality;
                                  }
                                  setRenderQuality(quality);
                                  settingsChanged = true;
                                  invalidateView();
                              }
                              m_renderWindowState.renderQuality = quality;

                              if (renderAmbientOcclusionMenuSection())
                              {
                                  settingsChanged = true;
                                  invalidateViewDueToRenderSettingsChange();
                              }

                              if (renderShadowMenuSection())
                              {
                                  settingsChanged = true;
                                  invalidateViewDueToRenderSettingsChange();
                              }

                              if (renderFieldMenuSection())
                              {
                                  settingsChanged = true;
                                  invalidateViewDueToRenderSettingsChange();
                              }

                              if (renderTranslucencyMenuSection())
                              {
                                  settingsChanged = true;
                                  invalidateView();
                              }

                              if (renderQualityTierMenuSection())
                              {
                                  settingsChanged = true;
                                  invalidateViewDueToRenderSettingsChange();
                              }

                              if (renderRayMarchMenuSection())
                              {
                                  settingsChanged = true;
                                  invalidateViewDueToRenderSettingsChange();
                              }

                              if (includeAdvancedOptions)
                              {
                                  ImGui::Separator();
                                  if (ImGui::BeginMenu("Realtime Raymarch"))
                                  {
                                      auto config = m_renderUpdateCoordinator.realtimeConfig();
                                      auto const setMode =
                                        [&](async_rendering::RealtimeRaymarchMode mode)
                                      {
                                          config.mode = mode;
                                          m_renderUpdateCoordinator.configureRealtime(config);
                                          saveRealtimeRaymarchMode(mode);
                                      };

                                      if (ImGui::MenuItem(
                                            "Auto",
                                            nullptr,
                                            config.mode == async_rendering::RealtimeRaymarchMode::Auto))
                                      {
                                          setMode(async_rendering::RealtimeRaymarchMode::Auto);
                                      }
                                      if (ImGui::MenuItem(
                                            "Off",
                                            nullptr,
                                            config.mode == async_rendering::RealtimeRaymarchMode::Off))
                                      {
                                          setMode(async_rendering::RealtimeRaymarchMode::Off);
                                      }
                                      if (ImGui::MenuItem(
                                            "Force",
                                            nullptr,
                                            config.mode == async_rendering::RealtimeRaymarchMode::Force))
                                      {
                                          setMode(async_rendering::RealtimeRaymarchMode::Force);
                                      }

                                      ImGui::Separator();
                                      ImGui::Text("Budget: %.1f ms", config.targetFrameTimeMs);
                                      if (ImGui::IsItemHovered())
                                      {
                                          ImGui::SetTooltip(
                                            "Auto attempts full-resolution async raymarching when "
                                            "recent timings fit this budget; otherwise Gladius "
                                            "falls back to low-res preview/progressive rendering.");
                                      }
                                      ImGui::EndMenu();
                                  }
                              }

                              ImGui::EndMenu();
                          }

                          if (flagsChanged)
                          {
                              settingsChanged = true;
                              invalidateView();
                          }
                          if (settingsChanged && m_renderSettingsChangedCallback)
                          {
                              m_renderSettingsChangedCallback();
                          }
                      });

        overflow.end();

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core && m_core->isAnyCompilationInProgressNonBlocking())
        {
            ImGui::TextUnformatted("Compilation in progress");
        }
#endif

        ImGui::EndMenuBar();
    }
} // namespace gladius::ui

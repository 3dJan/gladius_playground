#include "RenderWindow.h"

#include <algorithm>
#include <cstdint>
#include <string>

#include "Document.h"
#include "compute/ComputeBackendSettings.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif
#include "imgui.h"
#include "RenderTranslucencyControls.h"

namespace gladius::ui
{

    void RenderWindow::renderViewportSettingsPopup(bool includeAdvancedOptions)
    {
        ImVec2 const displaySize = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowSizeConstraints(
          ImVec2(0.f, 0.f),
          ImVec2(std::min(560.f, displaySize.x * 0.5f), displaySize.y * 0.75f));
        if (!ImGui::BeginPopup("ViewportSettings"))
        {
            return;
        }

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
            renderingFlags =
              static_cast<int>(m_core->getResourceContext()->getRenderingSettings().flags);
            quality = m_core->getResourceContext()->getRenderingSettings().quality;
        }
#endif
        if (!hasOpenCLCore && m_neutralBackendActive)
        {
            renderingFlags = static_cast<int>(m_neutralRenderSettings.flags);
            quality = m_neutralRenderSettings.quality;
        }

        ImGui::TextDisabled("Rendering Options");

        bool flagsChanged = false;
        bool settingsChanged = false;
        flagsChanged |=
          ImGui::CheckboxFlags("Show Build Plate", &renderingFlags, RF_SHOW_BUILDPLATE);
        flagsChanged |= ImGui::CheckboxFlags("Cut Off Object", &renderingFlags, RF_CUT_OFF_OBJECT);
        flagsChanged |= ImGui::CheckboxFlags("Show Field", &renderingFlags, RF_SHOW_FIELD);
        flagsChanged |= ImGui::CheckboxFlags("Show Stack", &renderingFlags, RF_SHOW_STACK);
        flagsChanged |= ImGui::CheckboxFlags(
          "Show Coordinate System", &renderingFlags, RF_SHOW_COORDINATE_SYSTEM);
        flagsChanged |=
          ImGui::CheckboxFlags("Show Fine Grid", &renderingFlags, RF_SHOW_FINE_GRID);

        // Commit these flags before the translucency control edits the same settings object below.
        if (flagsChanged)
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            if (hasOpenCLCore)
            {
                m_core->getResourceContext()->getRenderingSettings().flags = renderingFlags;
            }
#endif
            if (!hasOpenCLCore && m_neutralBackendActive)
            {
                m_neutralRenderSettings.flags = static_cast<std::uint32_t>(renderingFlags);
            }
        }

        // Separate from the snapshot flags: the gate is applied per frame after the acceleration
        // policy adds RF_USE_PRECOMPUTED_SDF.
        if (ImGui::Checkbox("Precomputed SDF Acceleration",
                             &m_precomputedSdfAccelerationEnabled))
        {
            savePrecomputedSdfAccelerationEnabled(m_precomputedSdfAccelerationEnabled);
            settingsChanged = true;
            invalidateViewDueToRenderSettingsChange();
        }
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip(
              "Let rendered frames sample the prebaked 3D SDF texture to skip empty-space rays. "
              "Disable to force the exact analytic march on every frame.");
        }

        ImGui::Separator();
        ImGui::SetNextItemWidth(150.f * m_uiScale);
        bool const qualityChanged = ImGui::SliderFloat("Quality", &quality, 0.1f, 2.0f);
        if (ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Rendering quality (0.1 = Fast, 2.0 = Highest Quality)");
        }
        if (qualityChanged)
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            if (hasOpenCLCore)
            {
                m_core->getResourceContext()->getRenderingSettings().quality = quality;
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
            ImGui::TextDisabled("Realtime Raymarch");
            auto config = m_renderUpdateCoordinator.realtimeConfig();
            auto const setMode = [&](async_rendering::RealtimeRaymarchMode mode)
            {
                config.mode = mode;
                m_renderUpdateCoordinator.configureRealtime(config);
                saveRealtimeRaymarchMode(mode);
            };

            int mode = static_cast<int>(config.mode);
            bool modeChanged = false;
            modeChanged |= ImGui::RadioButton(
              "Auto", &mode, static_cast<int>(async_rendering::RealtimeRaymarchMode::Auto));
            modeChanged |= ImGui::RadioButton(
              "Off", &mode, static_cast<int>(async_rendering::RealtimeRaymarchMode::Off));
            modeChanged |= ImGui::RadioButton(
              "Force", &mode, static_cast<int>(async_rendering::RealtimeRaymarchMode::Force));
            if (modeChanged)
            {
                setMode(static_cast<async_rendering::RealtimeRaymarchMode>(mode));
            }

            ImGui::Text("Budget: %.1f ms", config.targetFrameTimeMs);
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip(
                  "Auto attempts full-resolution async raymarching when recent timings fit this "
                  "budget; otherwise Gladius falls back to low-res preview/progressive rendering.");
            }

            ImGui::Separator();
            bool const wasHighQualityEnabled = m_enableHQRendering;
            if (ImGui::Checkbox("High Quality (HQ)", &m_enableHQRendering) &&
                wasHighQualityEnabled != m_enableHQRendering && m_renderSettingsChangedCallback)
            {
                m_renderSettingsChangedCallback();
            }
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

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core && m_core->isAnyCompilationInProgressNonBlocking())
        {
            ImGui::TextUnformatted("Compilation in progress");
        }
#endif

        ImGui::EndPopup();
    }
} // namespace gladius::ui

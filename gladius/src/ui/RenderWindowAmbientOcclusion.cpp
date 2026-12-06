/// @file RenderWindowAmbientOcclusion.cpp
/// @brief Exposes the ambient-occlusion knobs on the neutral render snapshot.

#include "RenderWindow.h"

#include "imgui.h"

namespace gladius::ui
{
    compute::AmbientOcclusionConfig RenderWindow::readActiveAmbientOcclusion() const
    {
        return compute::readAmbientOcclusion(m_neutralRenderSettings);
    }

    bool RenderWindow::applyActiveAmbientOcclusion(compute::AmbientOcclusionConfig const & config)
    {
        return compute::applyAmbientOcclusion(m_neutralRenderSettings, config);
    }

    bool RenderWindow::renderAmbientOcclusionMenuSection()
    {
        // The WebGPU marcher owns the shading of this snapshot, so there is nothing to edit
        // until it actually owns the view.
        if (!m_neutralBackendActive)
        {
            return false;
        }

        ImGui::Separator();
        auto & settings = m_neutralRenderSettings;
        if (!renderAmbientOcclusionControls(settings, settings.ambientOcclusionEnabled,
                                           150.f * m_uiScale))
        {
            return false;
        }
        compute::setAmbientOcclusionEnabled(settings, settings.ambientOcclusionEnabled);
        return true;
    }
} // namespace gladius::ui

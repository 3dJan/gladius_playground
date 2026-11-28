/// @file RenderWindowRayMarch.cpp
/// @brief Bridges the ray-march budget widgets to whichever render backend owns the view.

#include "RenderWindow.h"

#include "imgui.h"

#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif

namespace gladius::ui
{
    compute::RayMarchConfig RenderWindow::readActiveRayMarch() const
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return compute::readRayMarch(m_core->getResourceContext()->getRenderingSettings());
        }
#endif
        return compute::readRayMarch(m_neutralRenderSettings);
    }

    bool RenderWindow::applyActiveRayMarch(compute::RayMarchConfig const & config)
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return compute::applyRayMarch(m_core->getResourceContext()->getRenderingSettings(),
                                          config);
        }
#endif
        return compute::applyRayMarch(m_neutralRenderSettings, config);
    }

    compute::RayMarchConfig RenderWindow::getRayMarchSettings() const
    {
        return readActiveRayMarch();
    }

    void RenderWindow::setRayMarchSettings(compute::RayMarchConfig const & config)
    {
        applyActiveRayMarch(config);
    }

    bool RenderWindow::renderRayMarchMenuSection()
    {
        // Both backends march, but only once one of them actually owns the view - before that
        // there is no settings object to push the state into.
        bool hasBackend = m_neutralBackendActive;
#if defined(GLADIUS_ENABLE_OPENCL)
        hasBackend = hasBackend || (m_core != nullptr);
#endif
        if (!hasBackend)
        {
            return false;
        }

        ImGui::Separator();
        ImGui::TextDisabled("Ray marching");
        auto edited = readActiveRayMarch();
        return renderRayMarchControls(edited, 150.f * m_uiScale) && applyActiveRayMarch(edited);
    }
} // namespace gladius::ui

/// @file RenderWindowShadow.cpp
/// @brief Bridges the soft-shadow knobs to whichever render backend owns the view.

#include "RenderWindow.h"

#include "RenderShadowControls.h"
#include "compute/ShadowConfig.h"
#include "imgui.h"

#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif

namespace gladius::ui
{
    compute::ShadowConfig RenderWindow::readActiveShadow() const
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return compute::readShadow(m_core->getResourceContext()->getRenderingSettings());
        }
#endif
        return compute::readShadow(m_neutralRenderSettings);
    }

    bool RenderWindow::applyActiveShadow(compute::ShadowConfig const & config)
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return compute::applyShadow(
              m_core->getResourceContext()->getRenderingSettings(), config);
        }
#endif
        return compute::applyShadow(m_neutralRenderSettings, config);
    }

    bool RenderWindow::renderShadowMenuSection()
    {
        // Both marchers shade with the term, but only once one of them actually owns the
        // view - before that there is no settings object to push the state into.
        bool hasBackend = m_neutralBackendActive;
#if defined(GLADIUS_ENABLE_OPENCL)
        hasBackend = hasBackend || (m_core != nullptr);
#endif
        if (!hasBackend)
        {
            return false;
        }

        ImGui::Separator();
        auto & settings = m_neutralRenderSettings;
        if (!renderShadowControls(settings, 150.f * m_uiScale))
        {
            return false;
        }
        compute::setShadowEnabled(settings, settings.shadowsEnabled);
        return true;
    }
} // namespace gladius::ui
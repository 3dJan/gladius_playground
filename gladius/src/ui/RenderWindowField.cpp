/// @file RenderWindowField.cpp
/// @brief Bridges the field-overlay knobs to whichever render backend owns the view.

#include "RenderWindow.h"

#include "RenderFieldControls.h"
#include "compute/FieldConfig.h"
#include "imgui.h"

#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif

namespace gladius::ui
{
    compute::FieldConfig RenderWindow::readActiveField() const
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return compute::readField(m_core->getResourceContext()->getRenderingSettings());
        }
#endif
        return compute::readField(m_neutralRenderSettings);
    }

    bool RenderWindow::applyActiveField(compute::FieldConfig const & config)
    {
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            return compute::applyField(
              m_core->getResourceContext()->getRenderingSettings(), config);
        }
#endif
        return compute::applyField(m_neutralRenderSettings, config);
    }

    bool RenderWindow::renderFieldMenuSection()
    {
        // Both backends draw the overlay, but only once one of them actually owns the view -
        // before that there is no settings object to push the state into.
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
        // The flags are the source of truth; mirror them into the checkbox cache first so the
        // widgets show what the running backend actually draws.
        settings.fieldOverlayEnabled = compute::isFieldOverlayEnabled(settings);
        settings.stackOverlayEnabled = compute::isStackOverlayEnabled(settings);
        return renderFieldControls(settings, 150.f * m_uiScale);
    }
} // namespace gladius::ui
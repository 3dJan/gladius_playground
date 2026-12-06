#pragma once

#include "compute/RenderContracts.h"

namespace gladius::ui
{
    /**
     * @brief Draw the soft-shadow enable toggle and tuning sliders.
     * @param settings edited in place; shadowsEnabled maps to RENDER_FLAG_DISABLE_SHADOWS
     * @param itemWidth width of the sliders in pixels
     * @return true when the user changed any value
     */
    bool renderShadowControls(compute::RenderSettingsSnapshot & settings, float itemWidth);
} // namespace gladius::ui
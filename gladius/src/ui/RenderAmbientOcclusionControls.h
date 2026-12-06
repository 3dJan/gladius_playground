#pragma once

#include "compute/AmbientOcclusionConfig.h"

namespace gladius::ui
{
    /**
     * @brief Draw the ambient-occlusion enable toggle and tuning sliders.
     * @param settings edited in place; @p enabled maps to RENDER_FLAG_DISABLE_AO
     * @param itemWidth width of the sliders in pixels
     * @return true when the user changed any value
     */
    bool renderAmbientOcclusionControls(compute::RenderSettingsSnapshot & settings,
                                        bool & enabled,
                                        float itemWidth);
} // namespace gladius::ui
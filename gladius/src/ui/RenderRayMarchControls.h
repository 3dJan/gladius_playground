#pragma once

#include "compute/RayMarchConfig.h"

namespace gladius::ui
{
    /**
     * @brief Draw the ray-march budget sliders into the current ImGui window.
     * @param config edited in place
     * @param itemWidth width of the sliders in pixels
     * @return true when the user changed any value
     */
    bool renderRayMarchControls(compute::RayMarchConfig & config, float itemWidth);
} // namespace gladius::ui

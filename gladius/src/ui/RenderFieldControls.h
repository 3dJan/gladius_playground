#pragma once

#include "compute/FieldConfig.h"

namespace gladius::ui
{
    /**
     * @brief Draw the field-overlay toggles and tuning sliders.
     * @param settings edited in place; the two toggles map to RF_SHOW_FIELD and RF_SHOW_STACK
     * @param itemWidth width of the sliders in pixels
     * @return true when the user changed any value
     */
    bool renderFieldControls(compute::RenderSettingsSnapshot & settings, float itemWidth);
} // namespace gladius::ui
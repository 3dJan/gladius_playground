#pragma once

#include "../slicer/GridContourBuilder.h"

#include <cstddef>
#include <vector>

namespace gladius::design
{
    /**
     * @brief Powder-bed metrics computed from a stack of XY SDF slices.
     * @details A trapped cavity is a void region (positive SDF) that cannot be reached from the
     *          grid border through in-plane or slice-to-slice void connectivity: powder inside it
     *          can never flow out. An evacuation opening is the narrowest exterior-connected void
     *          channel that touches such a cavity.
     */
    struct PowderBedMetrics
    {
        double trappedCavityVolumeMm3 = 0.0;
        /// @brief True when at least one enclosed cavity was detected
        bool hasClosedCavities = false;
        /// @brief Smallest opening area feeding a cavity (DBL_MAX-like sentinel when no cavity)
        double minEvacuationOpeningAreaMm2 = 0.0;
    };

    /**
     * @brief Compute powder evacuation metrics for a validated slice stack.
     * @param slices XY SDF grids, negative distances inside material
     * @param sliceHeightsMm strictly increasing slice heights matching the slices
     */
    [[nodiscard]] PowderBedMetrics computePowderBedMetrics(std::vector<slicer::SdfGrid> const & slices,
                                                            std::vector<float> const & sliceHeightsMm);
} // namespace gladius::design

#pragma once

#include "compute/RenderContracts.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace gladius::webgpu
{
    inline constexpr std::uint32_t SLICE_WORKGROUP_WIDTH = 16u;
    inline constexpr std::uint32_t SLICE_WORKGROUP_HEIGHT = 16u;
    inline constexpr std::size_t PACKED_PIXEL_SIZE_BYTES = sizeof(std::uint32_t);

    struct SliceDispatchSize
    {
        std::uint32_t workgroupsX{};
        std::uint32_t workgroupsY{};
        std::size_t outputSizeBytes{};
    };

    namespace detail
    {
        /// @brief Shared dispatch arithmetic for a given workgroup tile shape.
        [[nodiscard]] constexpr std::optional<SliceDispatchSize>
        calculateDispatchSize(std::uint32_t width, std::uint32_t height,
                              std::uint32_t workgroupWidth, std::uint32_t workgroupHeight) noexcept
        {
            if (width == 0u || height == 0u || workgroupWidth == 0u || workgroupHeight == 0u)
            {
                return std::nullopt;
            }

            auto const pixelCount = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
            if (pixelCount / width != height || pixelCount > (SIZE_MAX / PACKED_PIXEL_SIZE_BYTES))
            {
                return std::nullopt;
            }

            return SliceDispatchSize{
              .workgroupsX = ((width - 1u) / workgroupWidth) + 1u,
              .workgroupsY = ((height - 1u) / workgroupHeight) + 1u,
              .outputSizeBytes = pixelCount * PACKED_PIXEL_SIZE_BYTES};
        }
    }

    /**
     * @brief Calculates a safe 16x16 workgroup dispatch and packed output size.
     */
    [[nodiscard]] constexpr std::optional<SliceDispatchSize>
    calculateSliceDispatchSize(std::uint32_t width, std::uint32_t height) noexcept
    {
        return detail::calculateDispatchSize(width, height, SLICE_WORKGROUP_WIDTH, SLICE_WORKGROUP_HEIGHT);
    }

    /**
     * @brief Resolves the pixel budget of one frame row band.
     * @param platformDefaultPixels Backend's shipped band size for the current platform and scene.
     * @param requestedPixels Requested band size; 0 asks for the platform default.
     * @return The band size to dispatch, never above @p platformDefaultPixels.
     *
     * A quality tier asks for smaller bands to regain cancellation granularity in the browser; it
     * must never be able to grow a band past the limit the backend chose for driver and event-loop
     * safety.
     */
    [[nodiscard]] constexpr std::uint32_t
    resolveFrameBandPixels(std::uint32_t platformDefaultPixels,
                           std::uint32_t requestedPixels) noexcept
    {
        return requestedPixels == 0u ? platformDefaultPixels
                                     : std::min(platformDefaultPixels, requestedPixels);
    }

    /**
     * @brief Calculates the dispatch for an explicit workgroup tile shape.
     *
     * The packed output size is independent of the tile shape; only the workgroup counts change.
     */
    [[nodiscard]] constexpr std::optional<SliceDispatchSize>
    calculateSliceDispatchSize(std::uint32_t width, std::uint32_t height,
                               compute::WorkgroupShape const shape) noexcept
    {
        if (!shape.isValid())
        {
            return std::nullopt;
        }
        return detail::calculateDispatchSize(width, height, shape.width, shape.height);
    }
}
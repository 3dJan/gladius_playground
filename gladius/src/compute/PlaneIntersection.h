#pragma once

#include "RenderContracts.h"
#include "types.h"

#include <array>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace gladius::compute
{
    /**
     * @brief Rendering mode for plane-intersection inspection.
     */
    enum class PlaneIntersectionMode : std::uint32_t
    {
        Shaded = 1u,
        DistanceField = 2u
    };

    /**
     * @brief Caller specification for a plane-intersection inspection render.
     *
     * Either @ref preset ("xy", "xz", "yz") with optional @ref offsetMm, or an arbitrary
     * @ref originMm and @ref normal may be provided.
     */
    struct PlaneIntersectionSpec
    {
        std::string preset{};
        std::optional<float> offsetMm{};
        std::array<float, 3> originMm{0.0f, 0.0f, 0.0f};
        std::array<float, 3> normal{0.0f, 0.0f, 1.0f};
        std::optional<std::array<float, 3>> upHint{};
        PlaneIntersectionMode mode{PlaneIntersectionMode::DistanceField};
        std::uint32_t width{512u};
        std::uint32_t height{512u};
        float spanMm{0.0f};
        float gridSpacingMm{10.0f};
        bool drawScaleBar{true};
    };

    /**
     * @brief Fully resolved plane basis, camera, render settings, and scale metadata.
     */
    struct ResolvedPlaneIntersection
    {
        std::array<float, 3> originMm{};
        std::array<float, 3> normal{};
        std::array<float, 3> right{};
        std::array<float, 3> up{};
        PlaneIntersectionMode mode{PlaneIntersectionMode::DistanceField};
        std::uint32_t width{512u};
        std::uint32_t height{512u};
        float widthMm{0.0f};
        float heightMm{0.0f};
        float mmPerPixel{0.0f};
        float gridSpacingMm{10.0f};
        RenderCamera camera{};
        RenderSettingsSnapshot settings{};

        /**
         * @brief Serialize plane basis and scale/coordinate metadata to JSON.
         */
        [[nodiscard]] nlohmann::json toMetadataJson() const;
    };

    /**
     * @brief Resolve a @ref PlaneIntersectionSpec against model bounds into camera, settings, and metadata.
     * @throws std::invalid_argument on invalid preset, zero normal, or non-positive dimensions.
     */
    [[nodiscard]] ResolvedPlaneIntersection resolvePlaneIntersection(
      PlaneIntersectionSpec const & spec,
      RenderBounds const & bounds);

    /**
     * @brief Overlay a mm scale bar, resolution readout, and X/Y/Z axis triad onto a PNG image.
     */
    void annotatePlaneIntersectionPng(gladius::PlainImage & pngImage,
                                      ResolvedPlaneIntersection const & resolved);
} // namespace gladius::compute

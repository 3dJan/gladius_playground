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
     * @brief Geometric metrics derived from a 2D plane intersection's signed distance field.
     */
    struct PlaneIntersectionMetrics
    {
        bool available{false};
        double filledAreaMm2{0.0};
        double contourLengthMm{0.0};
        double perimeterToAreaRatio{0.0};
        std::uint32_t sampleWidth{0u};
        std::uint32_t sampleHeight{0u};

        [[nodiscard]] nlohmann::json toJson() const;
    };

    /**
     * @brief Compute filled area (mm^2) and contour length (mm) from a 2D SDF grid on the plane.
     */
    [[nodiscard]] PlaneIntersectionMetrics computePlaneIntersectionMetrics(
      std::vector<float> const & sdfValues,
      std::uint32_t width,
      std::uint32_t height,
      float widthMm,
      float heightMm);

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

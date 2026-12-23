#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <compare>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gladius::compute
{
    struct AmbientOcclusionConfig;

    /// Backend-neutral copies of RenderingFlags from kernel/types.h.
    inline constexpr std::uint32_t RENDER_FLAG_CUT_OFF_OBJECT = 1u << 1u;
    inline constexpr std::uint32_t RENDER_FLAG_SHOW_FIELD = 1u << 2u;
    inline constexpr std::uint32_t RENDER_FLAG_SHOW_STACK = 1u << 3u;
    inline constexpr std::uint32_t RENDER_FLAG_SHOW_COORDINATE_SYSTEM = 1u << 4u;
    inline constexpr std::uint32_t RENDER_FLAG_SHOW_FINE_GRID = 1u << 11u;
    /// Coarse soft-shadow march (10 taps instead of 32); mirrors RF_FAST_SHADOW.
    inline constexpr std::uint32_t RENDER_FLAG_FAST_SHADOW = 1u << 6u;
    /// 4-tap ambient occlusion instead of 8-tap; mirrors RF_FAST_AO.
    inline constexpr std::uint32_t RENDER_FLAG_FAST_AO = 1u << 7u;
    inline constexpr std::uint32_t RENDER_FLAG_DISABLE_SHADOWS = 1u << 16u;
    inline constexpr std::uint32_t RENDER_FLAG_DISABLE_AO = 1u << 17u;
    inline constexpr std::uint32_t RENDER_FLAG_ENABLE_TRANSLUCENCY = 1u << 20u;

    /// Ray-march step budget shipped for a high-quality frame, and the range a caller may ask
    /// for. The upper bound is also the ceiling the WebGPU backend accepts per dispatch.
    inline constexpr std::uint32_t DEFAULT_RAY_STEPS = 4096u;
    inline constexpr std::uint32_t DEFAULT_PREVIEW_RAY_STEPS = 800u;
    inline constexpr float DEFAULT_TRAVEL_DISTANCE_MM = 100000.0f;
    inline constexpr std::uint32_t MIN_RAY_STEPS = 64u;
    inline constexpr std::uint32_t MAX_RAY_STEPS = 8192u;
    inline constexpr std::uint32_t MIN_PREVIEW_RAY_STEPS = 32u;

    /// Ambient-occlusion defaults and the ranges a caller may ask for. Mirrored by
    /// AmbientOcclusionConfig, which owns the clamping helpers.
    inline constexpr std::uint32_t MIN_AO_TAPS = 2u;
    inline constexpr std::uint32_t MAX_AO_TAPS = 16u;
    inline constexpr std::uint32_t DEFAULT_AO_TAPS = 8u;
    inline constexpr std::uint32_t DEFAULT_AO_FAST_TAPS = 4u;
    inline constexpr float DEFAULT_AO_START_DISTANCE_MM = 0.01f;
    inline constexpr float MIN_AO_START_DISTANCE_MM = 0.0f;
    inline constexpr float MAX_AO_START_DISTANCE_MM = 1.0f;
    inline constexpr float DEFAULT_AO_TAP_SPACING_MM = 0.03f;
    inline constexpr float DEFAULT_AO_FAST_TAP_SPACING_MM = 0.06f;
    inline constexpr float MIN_AO_TAP_SPACING_MM = 0.005f;
    inline constexpr float MAX_AO_TAP_SPACING_MM = 0.5f;
    inline constexpr float DEFAULT_AO_INTENSITY = 3.0f;
    inline constexpr float MIN_AO_INTENSITY = 0.0f;
    inline constexpr float MAX_AO_INTENSITY = 10.0f;

    /// Soft-shadow defaults and the ranges a caller may ask for. Mirrored by ShadowConfig,
    /// which owns the clamping helpers.
    inline constexpr std::uint32_t MIN_SHADOW_TAPS = 4u;
    inline constexpr std::uint32_t MAX_SHADOW_TAPS = 64u;
    inline constexpr std::uint32_t DEFAULT_SHADOW_TAPS = 32u;
    inline constexpr std::uint32_t DEFAULT_SHADOW_FAST_TAPS = 10u;
    // Penumbra softness w for the adaptive rmshadows marcher. The knob is the world-space width
    // the penumbra transition spans; 10 mm reads as a soft but contact-accurate shadow on the
    // 400 mm build plate.
    inline constexpr float DEFAULT_SHADOW_SOFTNESS_MM = 30.0f;
    inline constexpr float DEFAULT_SHADOW_FAST_SOFTNESS_MM = 30.0f;
    inline constexpr float MIN_SHADOW_SOFTNESS_MM = 0.5f;
    inline constexpr float MAX_SHADOW_SOFTNESS_MM = 64.0f;
    inline constexpr float DEFAULT_SHADOW_EXIT_THRESHOLD = 0.005f;
    inline constexpr float DEFAULT_SHADOW_FAST_EXIT_THRESHOLD = 0.02f;
    inline constexpr float MIN_SHADOW_EXIT_THRESHOLD = 0.0001f;
    inline constexpr float MAX_SHADOW_EXIT_THRESHOLD = 0.1f;

    /// Field-overlay defaults and the ranges a caller may ask for. Mirrored by FieldConfig,
    /// which owns the clamping helpers.
    inline constexpr float DEFAULT_FIELD_SLICE_THICKNESS_MM = 1.0f;
    inline constexpr float MIN_FIELD_SLICE_THICKNESS_MM = 0.05f;
    inline constexpr float MAX_FIELD_SLICE_THICKNESS_MM = 20.0f;
    inline constexpr float DEFAULT_FIELD_STACK_HEIGHT_MM = 2.5f;
    inline constexpr float MIN_FIELD_STACK_HEIGHT_MM = 0.2f;
    inline constexpr float MAX_FIELD_STACK_HEIGHT_MM = 100.0f;
    inline constexpr float DEFAULT_FIELD_STACK_THICKNESS_MM = 0.5f;
    inline constexpr float MIN_FIELD_STACK_THICKNESS_MM = 0.05f;
    inline constexpr float MAX_FIELD_STACK_THICKNESS_MM = 20.0f;

    /**
     * @brief Backend-neutral feature flags exposed by a physical renderer.
     */
    enum class RendererCapability : std::uint32_t
    {
        None = 0u,
        AnalyticRendering = 1u << 0u,
        ProgressiveRendering = 1u << 1u,
        LowResolutionPreview = 1u << 2u,
        PrecomputedSdf = 1u << 3u,
        MeshSdf = 1u << 4u,
        BeamLattice = 1u << 5u,
        ImageSampling = 1u << 6u,
        VdbSampling = 1u << 7u,
        Contours = 1u << 8u,
        Export = 1u << 9u,
        FramePresentation = 1u << 10u,
        BoundingBoxDetermination = 1u << 11u,
        /// High-quality paths march through the solid and attenuate by the graph's
        /// translucency channel. Preview paths stay opaque even on such a backend.
        TranslucentRendering = 1u << 12u,
    };

    [[nodiscard]] constexpr RendererCapability operator|(RendererCapability const left,
                                                          RendererCapability const right) noexcept
    {
        return static_cast<RendererCapability>(static_cast<std::uint32_t>(left) |
                                                static_cast<std::uint32_t>(right));
    }

    [[nodiscard]] constexpr bool hasCapability(RendererCapability const capabilities,
                                               RendererCapability const required) noexcept
    {
        return (static_cast<std::uint32_t>(capabilities) & static_cast<std::uint32_t>(required)) ==
               static_cast<std::uint32_t>(required);
    }

    enum class ProjectionMode : std::uint32_t
    {
        Perspective = 0u,
        Orthographic = 1u
    };

    /**
     * @brief Immutable camera basis used by both OpenCL and WebGPU render adapters.
     */
    struct RenderCamera
    {
        std::array<float, 3> eyePosition{0.0f, 0.0f, 2.0f};
        std::array<float, 3> forwardDirection{0.0f, 0.0f, -1.0f};
        std::array<float, 3> rightDirection{1.0f, 0.0f, 0.0f};
        std::array<float, 3> upDirection{0.0f, 1.0f, 0.0f};
        ProjectionMode projection{ProjectionMode::Perspective};

        [[nodiscard]] bool isValid() const noexcept
        {
            bool const validProjection =
              projection == ProjectionMode::Perspective || projection == ProjectionMode::Orthographic;
            return validProjection && hasFiniteComponents(eyePosition) &&
                   hasNonZeroFiniteComponents(forwardDirection) &&
                   hasNonZeroFiniteComponents(rightDirection) && hasNonZeroFiniteComponents(upDirection);
        }

      private:
        [[nodiscard]] static bool hasFiniteComponents(std::array<float, 3> const & value) noexcept
        {
            return std::isfinite(value[0]) && std::isfinite(value[1]) && std::isfinite(value[2]);
        }

        [[nodiscard]] static bool hasNonZeroFiniteComponents(std::array<float, 3> const & value) noexcept
        {
            auto const squaredLength = value[0] * value[0] + value[1] * value[1] + value[2] * value[2];
            return hasFiniteComponents(value) && std::isfinite(squaredLength) && squaredLength > 0.0f;
        }
    };

    /**
     * @brief World-space model bounds used by clipping and SDF visualization overlays.
     */
    struct RenderBounds
    {
        // An omitted model bound must not accidentally become the build volume. Use the named
        // RenderEvaluationDomain below when a finite dispatch domain is required.
        std::array<float, 3> min{};
        std::array<float, 3> max{};

        [[nodiscard]] bool isFiniteOrdered() const noexcept
        {
            auto const hasFiniteComponents = [](std::array<float, 3> const & value)
            {
                return std::isfinite(value[0]) && std::isfinite(value[1]) &&
                       std::isfinite(value[2]);
            };

            return hasFiniteComponents(min) && hasFiniteComponents(max) && max[0] >= min[0] &&
                   max[1] >= min[1] && max[2] >= min[2];
        }

        [[nodiscard]] bool hasPositiveExtent(float const epsilon = 0.0f) const noexcept
        {
            return isFiniteOrdered() && std::isfinite(epsilon) && epsilon >= 0.0f &&
                   max[0] - min[0] > epsilon && max[1] - min[1] > epsilon &&
                   max[2] - min[2] > epsilon;
        }

        [[nodiscard]] bool isValid() const noexcept
        {
            return hasPositiveExtent();
        }

        [[nodiscard]] RenderBounds expanded(float const margin) const noexcept
        {
            return {.min = {min[0] - margin, min[1] - margin, min[2] - margin},
                    .max = {max[0] + margin, max[1] + margin, max[2] + margin}};
        }
    };

    /**
     * @brief Finite world-space domain used to evaluate or dispatch a model.
     *
     * This is deliberately distinct from RenderBounds: a domain describes where an evaluator is
     * allowed to search, not the geometry that was found there.
     */
    struct RenderEvaluationDomain
    {
        std::array<float, 3> min{0.0f, 0.0f, 0.0f};
        std::array<float, 3> max{400.0f, 400.0f, 400.0f};

        [[nodiscard]] bool isFiniteOrdered() const noexcept
        {
            auto const hasFiniteComponents = [](std::array<float, 3> const & value)
            {
                return std::isfinite(value[0]) && std::isfinite(value[1]) &&
                       std::isfinite(value[2]);
            };

            return hasFiniteComponents(min) && hasFiniteComponents(max) && max[0] >= min[0] &&
                   max[1] >= min[1] && max[2] >= min[2];
        }

        [[nodiscard]] bool isValid() const noexcept
        {
            return isFiniteOrdered() && max[0] > min[0] && max[1] > min[1] && max[2] > min[2];
        }

        [[nodiscard]] RenderEvaluationDomain expanded(float const margin) const noexcept
        {
            return {.min = {min[0] - margin, min[1] - margin, min[2] - margin},
                    .max = {max[0] + margin, max[1] + margin, max[2] + margin}};
        }
    };

    /**
     * @brief Backend-neutral rendering mode corresponding to the current user-visible quality path.
     */
    enum class RenderMode
    {
        FullModel,
        Hybrid,
        PrecomputedSdf,
        DistanceInitialized,
    };

    /**
     * @brief Compute workgroup tile shape for a frame dispatch.
     *
     * WebGPU allows at most 256 invocations per workgroup, so width * height must not
     * exceed 256. Backends fall back to their own default when this is not set.
     */
    struct WorkgroupShape
    {
        std::uint32_t width{16u};
        std::uint32_t height{16u};

        [[nodiscard]] constexpr bool isValid() const noexcept
        {
            return width > 0u && height > 0u && width <= 256u && height <= 256u &&
                   width * height <= 256u;
        }

        [[nodiscard]] constexpr bool isDefault() const noexcept
        {
            return width == 16u && height == 16u;
        }

        [[nodiscard]] std::string toString() const
        {
            return std::to_string(width) + "x" + std::to_string(height);
        }
    };

    /**
     * @brief Copy of the rendering values consumed by a single backend dispatch.
     */
    struct RenderSettingsSnapshot
    {
        float timeSeconds{};
        float sliceHeight{};
        std::uint32_t flags{RENDER_FLAG_ENABLE_TRANSLUCENCY | RENDER_FLAG_SHOW_FINE_GRID};
        RenderMode mode{RenderMode::FullModel};
        /// Compute workgroup tile shape for frame dispatch; 16x16 keeps the shipped behavior.
        WorkgroupShape workgroupShape{};
        float quality{1.0f};
        float normalOffset{0.001f};
        float meshEarlyExitDistanceSquared{};
        float meshInflationDistance{};
        float meshFwnBeta{4.0f};
        float meshFwnFarFieldFactor{};
        float weightDistanceToNeighbor{};
        float weightMidpoint{};
        std::uint32_t maxRaySteps{DEFAULT_RAY_STEPS};
        /// Step budget used for interactive preview dispatches, always <= @ref maxRaySteps.
        std::uint32_t previewMaxRaySteps{DEFAULT_PREVIEW_RAY_STEPS};
        float maxTravelDistance{DEFAULT_TRAVEL_DISTANCE_MM};
        /// Reference thickness used to turn the authored translucency alpha into a
        /// Beer-Lambert attenuation coefficient. Matches the filament optical model.
        float translucencyReferenceThicknessMm{0.44f};
        /// Step size used while the ray travels through the solid.
        float translucencyInteriorStepSize{2.0f};
        /// Upper bound on interior steps per shell.
        std::uint32_t translucencyMaxInteriorSteps{4096u};
        /// Front-to-back accumulation stops once the remaining transmittance drops below this.
        float translucencyFloor{0.001f};
        /// Upper bound on shaded surfaces per ray while translucency is active.
        std::uint32_t translucencyMaxSurfaces{8u};

        /// Optional explicit orthographic view-plane width in mm (0 = auto-fit to model bounds).
        float orthoWidthMm{0.0f};
        /// Optional explicit orthographic view-plane height in mm (0 = auto-fit from orthoWidthMm/aspect).
        float orthoHeightMm{0.0f};

        /// Plane-intersection inspection mode:
        /// 0 = disabled, 1 = shaded half-space clip, 2 = 2D SDF distance field on plane.
        std::uint32_t planeIntersectionMode{0u};
        /// World-space point on the intersection plane (mm).
        std::array<float, 3> planeOriginMm{0.0f, 0.0f, 0.0f};
        /// Unit normal of the intersection plane; half-space dot(p - origin, normal) <= 0 is kept.
        std::array<float, 3> planeNormal{0.0f, 0.0f, 1.0f};
        /// Grid spacing in mm when rendering a coordinate/scale grid overlay on the plane (0 = disabled).
        float planeGridSpacingMm{10.0f};

        /// Ambient-occlusion offset of the innermost tap from the surface (mm).
        float aoStartDistanceMm{DEFAULT_AO_START_DISTANCE_MM};
        /// Ambient-occlusion distance between consecutive taps (mm).
        float aoTapSpacingMm{DEFAULT_AO_TAP_SPACING_MM};
        /// Ambient-occlusion distance between taps while RENDER_FLAG_FAST_AO is set (mm).
        float aoFastTapSpacingMm{DEFAULT_AO_FAST_TAP_SPACING_MM};
        /// Ambient-occlusion occlusion-to-darkening multiplier.
        float aoIntensity{DEFAULT_AO_INTENSITY};
        /// Ambient-occlusion tap count for a full-quality frame.
        std::uint32_t aoTapCount{DEFAULT_AO_TAPS};
        /// Ambient-occlusion tap count while RENDER_FLAG_FAST_AO is set.
        std::uint32_t aoFastTapCount{DEFAULT_AO_FAST_TAPS};
        /// Cached state of the "Ambient Occlusion" settings checkbox. Mirrors
        /// RENDER_FLAG_DISABLE_AO so the widget can be drawn against a plain bool.
        bool ambientOcclusionEnabled{true};

        /// Soft-shadow tap count for a full-quality frame.
        std::uint32_t shadowTapCount{DEFAULT_SHADOW_TAPS};
        /// Soft-shadow tap count while RENDER_FLAG_FAST_SHADOW is set.
        std::uint32_t shadowFastTapCount{DEFAULT_SHADOW_FAST_TAPS};
        /// Penumbra softness (mm) of the adaptive shadow marcher.
        float shadowSoftnessMm{DEFAULT_SHADOW_SOFTNESS_MM};
        /// Penumbra softness (mm) while RENDER_FLAG_FAST_SHADOW is set.
        float shadowFastSoftnessMm{DEFAULT_SHADOW_FAST_SOFTNESS_MM};
        /// Minimum shadow-march result before the marcher stops early.
        float shadowExitThreshold{DEFAULT_SHADOW_EXIT_THRESHOLD};
        /// Minimum shadow-march result before the marcher stops while RENDER_FLAG_FAST_SHADOW is set.
        float shadowFastExitThreshold{DEFAULT_SHADOW_FAST_EXIT_THRESHOLD};
        /// Cached state of the "Shadows" settings checkbox. Mirrors
        /// RENDER_FLAG_DISABLE_SHADOWS so the widget can be drawn against a plain bool.
        bool shadowsEnabled{true};

        /// Thickness of the slab carrying the distance-field colouring (mm).
        float fieldSliceThicknessMm{DEFAULT_FIELD_SLICE_THICKNESS_MM};
        /// Vertical repeat distance of the print-stack ghosts (mm).
        float fieldStackHeightMm{DEFAULT_FIELD_STACK_HEIGHT_MM};
        /// Thickness of one print-stack ghost slab (mm).
        float fieldStackThicknessMm{DEFAULT_FIELD_STACK_THICKNESS_MM};
        /// Cached state of the "Show Distance Field" checkbox. Mirrors
        /// RENDER_FLAG_SHOW_FIELD so the widget can be drawn against a plain bool.
        /// Both default to false because neither overlay is part of the default flag set.
        bool fieldOverlayEnabled{false};
        /// Cached state of the "Show Print Stack" checkbox. Mirrors
        /// RENDER_FLAG_SHOW_STACK so the widget can be drawn against a plain bool.
        bool stackOverlayEnabled{false};

        [[nodiscard]] bool isValid() const noexcept
        {
            return workgroupShape.isValid() && std::isfinite(timeSeconds) && std::isfinite(sliceHeight) &&
               std::isfinite(quality) &&
                   quality >= 0.0f && std::isfinite(normalOffset) && normalOffset > 0.0f &&
                   std::isfinite(meshEarlyExitDistanceSquared) && meshEarlyExitDistanceSquared >= 0.0f &&
                   std::isfinite(meshInflationDistance) && std::isfinite(meshFwnBeta) && meshFwnBeta > 0.0f &&
                   std::isfinite(meshFwnFarFieldFactor) && meshFwnFarFieldFactor >= 0.0f &&
                   std::isfinite(weightDistanceToNeighbor) && std::isfinite(weightMidpoint) &&
                   maxRaySteps > 0u && previewMaxRaySteps > 0u &&
                   std::isfinite(maxTravelDistance) && maxTravelDistance > 0.0f &&
                   std::isfinite(translucencyReferenceThicknessMm) && translucencyReferenceThicknessMm > 0.0f &&
                   std::isfinite(translucencyInteriorStepSize) && translucencyInteriorStepSize > 0.0f &&
                   translucencyMaxInteriorSteps > 0u && std::isfinite(translucencyFloor) &&
                   translucencyFloor >= 0.0f && translucencyFloor < 1.0f && translucencyMaxSurfaces > 0u &&
                   std::isfinite(orthoWidthMm) && orthoWidthMm >= 0.0f &&
                   std::isfinite(orthoHeightMm) && orthoHeightMm >= 0.0f &&
                   planeIntersectionMode <= 2u &&
                   std::isfinite(planeGridSpacingMm) && planeGridSpacingMm >= 0.0f &&
                   std::isfinite(aoStartDistanceMm) && aoStartDistanceMm >= 0.0f &&
                   std::isfinite(aoTapSpacingMm) && aoTapSpacingMm > 0.0f &&
                   std::isfinite(aoFastTapSpacingMm) && aoFastTapSpacingMm > 0.0f &&
                   std::isfinite(aoIntensity) && aoIntensity >= 0.0f &&
                   aoTapCount >= MIN_AO_TAPS && aoTapCount <= MAX_AO_TAPS &&
                   aoFastTapCount >= MIN_AO_TAPS && aoFastTapCount <= MAX_AO_TAPS &&
                   std::isfinite(shadowSoftnessMm) && shadowSoftnessMm > 0.0f &&
                   std::isfinite(shadowFastSoftnessMm) && shadowFastSoftnessMm > 0.0f &&
                   std::isfinite(shadowExitThreshold) && shadowExitThreshold > 0.0f &&
                   std::isfinite(shadowFastExitThreshold) && shadowFastExitThreshold > 0.0f &&
                   shadowTapCount >= MIN_SHADOW_TAPS && shadowTapCount <= MAX_SHADOW_TAPS &&
                   shadowFastTapCount >= MIN_SHADOW_TAPS && shadowFastTapCount <= MAX_SHADOW_TAPS &&
                   std::isfinite(fieldSliceThicknessMm) && fieldSliceThicknessMm > 0.0f &&
                   std::isfinite(fieldStackHeightMm) && fieldStackHeightMm > 0.0f &&
                   std::isfinite(fieldStackThicknessMm) && fieldStackThicknessMm > 0.0f;
        }
    };

    /**
     * @brief Camera-space view-plane scales used to construct primary rays.
     *
     * Perspective mode treats these as direction coefficients. Orthographic mode treats them as
     * world-space spans applied to normalized screen coordinates in [-0.5, 0.5].
     */
    struct RenderFrustum
    {
        float horizontalScale{0.5f};
        float verticalScale{0.5f};

        [[nodiscard]] bool isValid() const noexcept
        {
            return std::isfinite(horizontalScale) && horizontalScale > 0.0f &&
                   std::isfinite(verticalScale) && verticalScale > 0.0f;
        }
    };

    /**
     * @brief Viewport extent and inclusive-exclusive row range for a progressive render submission.
     */
    struct RenderViewport
    {
        std::uint32_t width{};
        std::uint32_t height{};
        std::uint32_t firstRow{};
        std::uint32_t endRow{};

        [[nodiscard]] bool isValid() const noexcept
        {
            return width > 0u && height > 0u && firstRow < endRow && endRow <= height;
        }

        [[nodiscard]] std::size_t pixelCount() const noexcept
        {
            if (!isValid())
            {
                return 0u;
            }

            auto const rowCount = static_cast<std::size_t>(endRow - firstRow);
            auto const pixelCount = static_cast<std::size_t>(width) * rowCount;
            return pixelCount / width == rowCount ? pixelCount : 0u;
        }
    };

    /**
     * @brief Values used to reject results produced for stale model, view, or parameter state.
     */
    struct RenderFreshnessStamp
    {
        std::uint64_t sceneGeneration{};
        std::uint64_t viewGeneration{};
        std::uint64_t parameterGeneration{};
        std::uint64_t resourceGeneration{};
        std::uint64_t evaluationGeneration{};

        auto operator<=>(RenderFreshnessStamp const &) const = default;

        [[nodiscard]] bool hasSameModelGeneration(RenderFreshnessStamp const & other) const noexcept
        {
            return sceneGeneration == other.sceneGeneration &&
                   parameterGeneration == other.parameterGeneration &&
                   resourceGeneration == other.resourceGeneration &&
                   evaluationGeneration == other.evaluationGeneration;
        }
    };

    /**
     * @brief API-neutral immutable request for a frame or progressive row range.
     */
    struct RenderRequest
    {
        RenderCamera camera{};
        RenderFrustum frustum{};
        RenderSettingsSnapshot settings{};
        std::optional<RenderBounds> modelBounds{};
        /// Upper bound on the error of `modelBounds`, propagated to the frame shader so
        /// conservative optimizations (e.g. background-ray skipping) stay sound.
        std::optional<float> boundsErrorBound{};
        RenderViewport viewport{};
        RenderFreshnessStamp freshness{};
        /// Ask the backend to report GPU timing for this frame. Backends without support ignore it.
        bool collectGpuTiming{false};
        /// Ask the shader to report ray-march step counters. Backends without support ignore it.
        bool collectMetrics{false};
        /// When true, backends that support direct GPU texture presentation may omit CPU pixel
        /// readback and populate `RenderFrame::gpuOutputHandle` instead of `RenderFrame::pixels`.
        bool skipCpuReadback{false};
        /**
         * @brief Largest pixel area a backend should pack into one frame compute dispatch.
         * @details 0 keeps the backend's shipped per-platform default. Quality tiers use this to
         *          trade browser fence round trips against cancellation granularity.
         */
        std::uint32_t maxPixelsPerDispatch{0u};

        [[nodiscard]] bool isValid() const noexcept
        {
            return camera.isValid() && frustum.isValid() && settings.isValid() &&
                   (!modelBounds.has_value() || modelBounds->isValid()) && viewport.isValid();
        }
    };

    /**
     * @brief Packed RGBA8 rows returned by a completed renderer submission.
     */
    struct RenderFrame
    {
        std::uint32_t width{};
        std::uint32_t height{};
        std::uint32_t firstRow{};
        std::uint32_t endRow{};
        RenderFreshnessStamp freshness{};
        std::vector<std::uint32_t> pixels;
        /// Optional opaque backend GPU output handle populated when `RenderRequest::skipCpuReadback`
        /// is honoured, allowing a same-device presenter to copy directly on the GPU.
        std::shared_ptr<void> gpuOutputHandle;

        [[nodiscard]] bool isValid() const noexcept
        {
            RenderViewport const viewport{.width = width,
                                          .height = height,
                                          .firstRow = firstRow,
                                          .endRow = endRow};
            return viewport.isValid() &&
                   (gpuOutputHandle != nullptr || pixels.size() == viewport.pixelCount());
        }
    };
}

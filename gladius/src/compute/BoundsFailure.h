#pragma once

#include "compute/BoundingBoxContracts.h"

#include <array>
#include <nlohmann/json.hpp>
#include <string>

namespace gladius::compute
{
    /// @brief Half extent of the nominal design domain in millimetres.
    /// @details Implicit surfaces are sampled inside a finite region around the origin. Geometry
    ///          that reaches that region is clipped to flat faces there, which looks like a clean
    ///          model on screen, so every layer that reports or frames bounds needs the same value.
    inline constexpr double kDesignDomainHalfExtentMm = 50.0;

    /// @brief Build volume the analytic backend reports when nothing was measured.
    /// @details Camera framing needs *a* finite box, so an unmeasured model is framed with this
    ///          placeholder. Callers that report size to a human or a model must say so, otherwise
    ///          an invented 400 mm box reads like a measurement.
    inline constexpr RenderBounds kPlaceholderBuildVolume{
      .min = {0.0f, 0.0f, 0.0f}, .max = {400.0f, 400.0f, 400.0f}};

    /// @brief Frame an inspection capture with when a probe gave nothing usable.
    /// @details Matches the nominal design domain, so the fallback image is at the same scale the
    ///          model is meant to be built at instead of an arbitrary box.
    inline constexpr RenderBounds kDesignDomainCaptureBounds{
      .min = {static_cast<float>(-kDesignDomainHalfExtentMm),
              static_cast<float>(-kDesignDomainHalfExtentMm),
              static_cast<float>(-kDesignDomainHalfExtentMm)},
      .max = {static_cast<float>(kDesignDomainHalfExtentMm),
              static_cast<float>(kDesignDomainHalfExtentMm),
              static_cast<float>(kDesignDomainHalfExtentMm)}};

    /// @brief True when `bounds` is exactly the unmeasured placeholder build volume.
    [[nodiscard]] inline bool isPlaceholderBuildVolume(RenderBounds const & bounds) noexcept
    {
        return bounds.min == kPlaceholderBuildVolume.min && bounds.max == kPlaceholderBuildVolume.max;
    }

    /**
     * @brief Plain-data explanation of a bounds probe the scene cannot be trusted to.
     * @details An unbounded implicit surface is the common case: the probe finds surface samples
     *          right up against its own domain, so the reported box is cut off. Rendering such a
     *          probe is legitimate for inspection (the box only frames the camera and enables
     *          early-outs), as long as the caller is told the box is clipped and what to change.
     */
    struct BoundsFailureDiagnostic
    {
        /// @brief Stable name of the probe status, e.g. "failed".
        std::string status;
        /// @brief Stable name of the probe error, e.g. "domain_clipped".
        std::string errorCode;
        /// @brief Box the probe measured before clipping, `[minx,miny,minz,maxx,maxy,maxz]`.
        std::array<double, 6> clippedBoundsMm{};
        bool hasClippedBounds{};
        /// @brief Domain the probe sampled, `[minx,miny,minz,maxx,maxy,maxz]`.
        std::array<double, 6> probeDomainMm{};
        /// @brief Millimetres the measured box reaches past the nominal design domain per face.
        std::array<double, 6> offDomainMm{};
        std::string message;
        /// @brief Repair the agent can act on, empty when the outcome needs no model change.
        std::string fix;

        [[nodiscard]] nlohmann::json toJson() const;
        /// @brief One-line "code: message -> fix" form for the agent context.
        [[nodiscard]] std::string toText() const;
    };

    /**
     * @brief Describes why a bounds result is not usable and how to fix the model.
     * @param result Bounds result with a non-ready or non-authoritative outcome.
     * @param domainHalfExtentMm Half extent the off-domain distances are measured against.
     */
    [[nodiscard]] BoundsFailureDiagnostic describeBoundsFailure(
      BoundsResult const & result, double domainHalfExtentMm = kDesignDomainHalfExtentMm);

    /**
     * @brief Short, actionable explanation of why a bounds result cannot be used for an export.
     * @details Built from the actual probe domain and measured box in the result rather than from
     *          internal status names, so the text tells the user which region was sampled and
     *          what to change.
     */
    [[nodiscard]] std::string formatBoundsFailureForUser(BoundsResult const & result);

    /**
     * @brief Box an inspection capture can frame with, falling back to `fallback` when nothing was measured.
     * @details Uses the measured (clipped) bounds when the probe found surface samples, so the
     *          rendered image shows geometry running up to the edge of the frame instead of failing.
     */
    [[nodiscard]] RenderBounds resolveCaptureBounds(BoundsResult const & result,
                                                    RenderBounds const & fallback);

    /**
     * @brief True when the outcome is the clipped-domain case: surface was found, only its extent
     *        is truncated by the probe domain.
     */
    [[nodiscard]] bool isDomainClipped(BoundsResult const & result) noexcept;
}

#pragma once

#include "compute/RenderContracts.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>

namespace gladius::compute
{
    /**
     * @brief State of a model-bounds result, independent of submission lifetime.
     */
    enum class BoundsResultStatus
    {
        Pending,
        Ready,
        Stale,
        Empty,
        Invalid,
        Unavailable,
        Failed,
        Cancelled,
    };

    /**
     * @brief Physical or semantic source of a bounds result.
     */
    enum class BoundsSource
    {
        None,
        StaticGraph,
        ResourceMetadata,
        GpuProbe,
        CertifiedAdaptive,
        BuildVolumeFallback,
    };

    /**
     * @brief Guarantee provided by the bounds calculation.
     */
    enum class BoundsGuarantee
    {
        None,
        NumericalOpenClParity,
        ExactMetadata,
        CertifiedConservative,
        Approximate,
        BuildVolumeFallback,
    };

    /**
     * @brief Stable classification for failures and non-ready outcomes.
     */
    enum class BoundsErrorCode
    {
        None,
        InvalidRequest,
        NoScene,
        NoSurface,
        UnsupportedGraph,
        UnsupportedResource,
        InvalidResource,
        NoFiniteDomain,
        DomainClipped,
        DispatchFailed,
        ReadbackFailed,
        DeviceLost,
        Timeout,
        Cancelled,
        Stale,
        Unavailable,
        Internal,
    };

    /**
     * @brief Terminal state of a physical bounds submission.
     */
    enum class BoundsSubmissionStatus
    {
        Pending,
        Succeeded,
        Cancelled,
        Failed,
    };

    /// @brief Surface tolerance used by an authoritative probe, matching the shipped probe kernel.
    inline constexpr float DEFAULT_BOUNDS_SURFACE_THRESHOLD = 0.0001f;

    /// @brief How often a clipped probe domain is expanded and re-probed before giving up.
    /// @details Two expansions grow the default 1200 mm span to 2400 mm and then 4800 mm, which
    ///          covers any bounded model a 3D printer can consume without letting an unbounded
    ///          surface pay for an arbitrary number of full probes.
    inline constexpr std::size_t MAX_BOUNDS_PROBE_EXPANSIONS = 2u;

    /**
     * @brief OpenCL-compatible sampling and projection policy for a bounds request.
     */
    struct BoundsProbeSettings
    {
        std::array<std::uint32_t, 3> resolution{256u, 256u, 256u};
        std::array<std::uint32_t, 3> tileSize{64u, 64u, 64u};
        float isoValue{};
        float surfaceThreshold{DEFAULT_BOUNDS_SURFACE_THRESHOLD};
        float maxTravelDistance{20.0f};
        std::uint32_t maxIterations{30u};
        float minStepSize{0.0001f};
        float initialSdfRejection{50.0f};
        float residualTolerance{0.01f};
        bool allowMetadataFallback{true};
        bool requireConservativeResult{};

        [[nodiscard]] bool isValid() const noexcept
        {
            auto const hasPositiveExtent = [](std::array<std::uint32_t, 3> const & value)
            {
                return value[0] > 0u && value[1] > 0u && value[2] > 0u;
            };

            return hasPositiveExtent(resolution) && hasPositiveExtent(tileSize) &&
                   std::isfinite(isoValue) && std::isfinite(surfaceThreshold) &&
                   surfaceThreshold > 0.0f && std::isfinite(maxTravelDistance) &&
                   maxTravelDistance > 0.0f && maxIterations > 0u && std::isfinite(minStepSize) &&
                   minStepSize > 0.0f && std::isfinite(initialSdfRejection) &&
                   initialSdfRejection > 0.0f && std::isfinite(residualTolerance) &&
                   residualTolerance >= 0.0f;
        }
    };

    /**
     * @brief Sampling density a bounds request asks for.
     *
     * A coarse probe exists only to unblock framing and cropping while the authoritative probe runs;
     * it is never a substitute for one, so the two are separate submissions rather than one result
     * that gets refined in place.
     */
    enum class BoundsProbeDensity
    {
        /// @brief Full-resolution probe that produces the authoritative, cacheable answer.
        Authoritative,
        /// @brief Reduced-resolution probe published as an approximate, non-authoritative box.
        InterimCoarse,
    };

    /**
     * @brief Default coarse grid edge for an @ref BoundsProbeDensity::InterimCoarse probe.
     * @details 64 samples per axis over the 1200 mm default domain is a 18.75 mm cell, which is
     *          already far finer than the accuracy camera framing needs, while costing ~1/64th of
     *          the authoritative probe's samples and ~1/4096th of its post-pass cells.
     */
    inline constexpr std::uint32_t DEFAULT_INTERIM_BOUNDS_RESOLUTION = 64u;

    /// @brief Smallest coarse grid edge a probe request may ask for.
    inline constexpr std::uint32_t MIN_INTERIM_BOUNDS_RESOLUTION = 16u;

    /// @brief Largest coarse grid edge a probe request may ask for.
    inline constexpr std::uint32_t MAX_INTERIM_BOUNDS_RESOLUTION = 128u;
    /**
     * @brief Surface tolerance a coarse probe needs before it can see thin features at all.
     * @details A probe detects the surface only where a sample falls inside the tolerance or where a
     *          cell edge straddles it. On an 18.75 mm cell the shipped sub-micrometre tolerance is
     *          smaller than the sampling error, so a plate thinner than one cell produces neither and
     *          the coarse probe reports "empty" for a model that is plainly present. One full cell of
     *          tolerance is enough on its own: the nearest grid sample to any surface point is at most
     *          sqrt(3)/2 cells away, so every feature near cell size is detected, and the box stays
     *          conservative at the density that was actually sampled, which is all framing needs.
     */
    [[nodiscard]] inline float coarseSurfaceThreshold(RenderEvaluationDomain const & domain,
                                                      std::uint32_t const resolution) noexcept
    {
        float largestCellStep{};
        for (std::size_t axis = 0u; axis < domain.min.size(); ++axis)
        {
            auto const step = resolution == 0u
                                ? std::numeric_limits<float>::quiet_NaN()
                                : (domain.max[axis] - domain.min[axis]) / static_cast<float>(resolution);
            largestCellStep = std::max(largestCellStep, step);
        }
        // A degenerate domain keeps the shipped tolerance so the probe still reports the non-finite
        // domain outcome instead of a generic invalid request.
        return largestCellStep > 0.0f && std::isfinite(largestCellStep) ? largestCellStep
                                                                        : DEFAULT_BOUNDS_SURFACE_THRESHOLD;
    }

    /**
     * @brief Immutable request for model-bounds determination.
     */
    struct BoundsRequest
    {
        RenderFreshnessStamp freshness{};
        RenderEvaluationDomain probeDomain{.min = {-400.0f, -400.0f, -400.0f},
                                          .max = {800.0f, 800.0f, 800.0f}};
        BoundsProbeSettings probeSettings{};
        BoundsProbeDensity density{BoundsProbeDensity::Authoritative};
        /// @brief Grid edge length used when @ref density is InterimCoarse.
        std::uint32_t interimResolution {DEFAULT_INTERIM_BOUNDS_RESOLUTION};
        /**
         * @brief Largest sample count packed into one probe dispatch and readback fence.
         * @details 0 keeps the backend default. Sample cost scales with graph complexity, so this
         *          is the unit of GPU time a probe gives up between cancellations.
         */
        std::uint32_t batchPoints {};
        /// @brief Probe-grid layers analysed per cooperative post-pass step. 0 keeps the default.
        std::uint32_t analysisSlabsPerStep {};
        /**
         * @brief Wall-clock budget one @ref IBoundsSubmission::progress call may spend advancing.
         * @details Batching alone leaves the probe paced one dispatch per UI frame, so a large grid
         *          takes as many frames as it has batches. A time budget keeps the same chunk size
         *          while finishing in a bounded number of frames. 0 keeps one batch per call.
         */
        float pumpBudgetMs {};

        [[nodiscard]] bool isValid() const noexcept
        {
            return freshness.sceneGeneration != 0u && probeDomain.isValid() &&
                   probeSettings.isValid();
        }
    };

    /// @brief Stable machine-readable name of a bounds outcome, for tool output and agent feedback.
    [[nodiscard]] inline char const * toString(BoundsResultStatus const status) noexcept
    {
        switch (status)
        {
        case BoundsResultStatus::Pending: return "pending";
        case BoundsResultStatus::Ready: return "ready";
        case BoundsResultStatus::Stale: return "stale";
        case BoundsResultStatus::Empty: return "empty";
        case BoundsResultStatus::Invalid: return "invalid";
        case BoundsResultStatus::Unavailable: return "unavailable";
        case BoundsResultStatus::Failed: return "failed";
        case BoundsResultStatus::Cancelled: return "cancelled";
        }
        return "unknown";
    }

    /// @brief Stable machine-readable name of a bounds failure, for tool output and agent feedback.
    [[nodiscard]] inline char const * toString(BoundsErrorCode const code) noexcept
    {
        switch (code)
        {
        case BoundsErrorCode::None: return "none";
        case BoundsErrorCode::InvalidRequest: return "invalid_request";
        case BoundsErrorCode::NoScene: return "no_scene";
        case BoundsErrorCode::NoSurface: return "no_surface";
        case BoundsErrorCode::UnsupportedGraph: return "unsupported_graph";
        case BoundsErrorCode::UnsupportedResource: return "unsupported_resource";
        case BoundsErrorCode::InvalidResource: return "invalid_resource";
        case BoundsErrorCode::NoFiniteDomain: return "no_finite_domain";
        case BoundsErrorCode::DomainClipped: return "domain_clipped";
        case BoundsErrorCode::DispatchFailed: return "dispatch_failed";
        case BoundsErrorCode::ReadbackFailed: return "readback_failed";
        case BoundsErrorCode::DeviceLost: return "device_lost";
        case BoundsErrorCode::Timeout: return "timeout";
        case BoundsErrorCode::Cancelled: return "cancelled";
        case BoundsErrorCode::Stale: return "stale";
        case BoundsErrorCode::Unavailable: return "unavailable";
        case BoundsErrorCode::Internal: return "internal";
        }
        return "unknown";
    }

    /// @brief Stable machine-readable name of a bounds guarantee, for tool output and agent feedback.
    [[nodiscard]] inline char const * toString(BoundsGuarantee const guarantee) noexcept
    {
        switch (guarantee)
        {
        case BoundsGuarantee::None: return "none";
        case BoundsGuarantee::NumericalOpenClParity: return "numerical_opencl_parity";
        case BoundsGuarantee::ExactMetadata: return "exact_metadata";
        case BoundsGuarantee::CertifiedConservative: return "certified_conservative";
        case BoundsGuarantee::Approximate: return "approximate";
        case BoundsGuarantee::BuildVolumeFallback: return "build_volume_fallback";
        }
        return "unknown";
    }

    /**
     * @brief Compact diagnostics collected while determining bounds.
     */
    struct BoundsDiagnostics
    {
        std::uint64_t probeCount{};
        std::uint64_t projectedCount{};
        std::uint64_t acceptedCount{};
        std::uint64_t tileCount{};
        std::uint32_t refinementDepth{};
        bool encounteredNonFinite{};
        bool touchedProbeDomain{};
        bool usedMetadataFallback{};
        /**
         * @brief Wall time spent waiting on the GPU probe, in milliseconds.
         * @details Separated from @ref analyzeMs because the two costs scale differently: the probe
         *          scales with graph complexity per sample, the post-pass only with sample count.
         */
        double probeMs{};
        /// @brief Wall time spent in the CPU post-pass (sample scan and surface projection), in ms.
        double analyzeMs{};
        /// @brief Number of separate resumable steps the post-pass was split into.
        std::uint32_t analysisStepCount{};
        std::string message;
    };

    /**
     * @brief Backend-neutral result for one bounds request.
     */
    struct BoundsResult
    {
        BoundsResultStatus status{BoundsResultStatus::Pending};
        std::optional<RenderBounds> modelBounds{};
        RenderEvaluationDomain probeDomain{};
        RenderFreshnessStamp freshness{};
        BoundsSource source{BoundsSource::None};
        BoundsGuarantee guarantee{BoundsGuarantee::None};
        BoundsErrorCode errorCode{BoundsErrorCode::None};
        bool authoritative{};
        bool touchesProbeDomain{};
        float errorBound{std::numeric_limits<float>::quiet_NaN()};
        BoundsDiagnostics diagnostics{};

        /// @brief True when the probe's measurement is a usable numeric extent.
        [[nodiscard]] bool isNumeric() const
        {
            return modelBounds.has_value() && modelBounds->isFiniteOrdered();
        }

        [[nodiscard]] bool isUsable() const noexcept
        {
            return status == BoundsResultStatus::Ready && authoritative &&
                   source != BoundsSource::BuildVolumeFallback && modelBounds.has_value() &&
                   modelBounds->isValid() && std::isfinite(errorBound) && errorBound >= 0.0f;
        }

        /**
         * @brief True when the box is a trustworthy approximation, though not an authoritative one.
         * @details Callers may use this only for provisional work such as camera framing. It is
         *          deliberately separate from @ref isUsable so a coarse box can never reach the
         *          clipping plane, tile culling, or a precomputed SDF, all of which can visibly
         *          drop geometry when the box is too small.
         */
        [[nodiscard]] bool isUsableApproximation() const noexcept
        {
            return status == BoundsResultStatus::Ready &&
                   guarantee == BoundsGuarantee::Approximate && !authoritative &&
                   source != BoundsSource::BuildVolumeFallback && modelBounds.has_value() &&
                   modelBounds->isValid() && std::isfinite(errorBound) && errorBound >= 0.0f;
        }

        [[nodiscard]] bool isCurrentFor(RenderFreshnessStamp const & requested) const noexcept
        {
            return isUsable() && freshness.hasSameModelGeneration(requested);
        }

        [[nodiscard]] bool isTerminal() const noexcept
        {
            return status != BoundsResultStatus::Pending && status != BoundsResultStatus::Stale;
        }
    };

    /**
     * @brief Probe domain for an authoritative pass derived from a coarse hint.
     * @details The coarse box can fall short of the true surface by up to its own error bound, so
     *          it is padded by that amount before being trusted, then clamped to the default
     *          domain. Returns nullopt when the hint is unusable (no numeric box, clipped, or no
     *          finite error bound) or when it already spans the default domain.
     */
    [[nodiscard]] inline std::optional<RenderEvaluationDomain>
    tightenedProbeDomain(BoundsResult const & coarse,
                         RenderEvaluationDomain const & defaultDomain = {
                           .min = {-400.0f, -400.0f, -400.0f},
                           .max = {800.0f, 800.0f, 800.0f}})
    {
        if (!coarse.isNumeric() || coarse.touchesProbeDomain || !std::isfinite(coarse.errorBound))
        {
            return std::nullopt;
        }
        float const padding = std::max(coarse.errorBound, 1.0f) * 1.5f;
        RenderEvaluationDomain const tightened{
          .min = {std::max(coarse.modelBounds->min[0] - padding, defaultDomain.min[0]),
                  std::max(coarse.modelBounds->min[1] - padding, defaultDomain.min[1]),
                  std::max(coarse.modelBounds->min[2] - padding, defaultDomain.min[2])},
          .max = {std::min(coarse.modelBounds->max[0] + padding, defaultDomain.max[0]),
                  std::min(coarse.modelBounds->max[1] + padding, defaultDomain.max[1]),
                  std::min(coarse.modelBounds->max[2] + padding, defaultDomain.max[2])}};
        if (!tightened.isValid() ||
            (tightened.min == defaultDomain.min && tightened.max == defaultDomain.max))
        {
            return std::nullopt;
        }
        return tightened;
    }

    /**
     * @brief Probe domain for a retry after a probe was clipped by the current domain.
     * @details Extends each face the measured box reaches by the current span of that axis, so a
     *          bounded model that is larger than, or placed outside, the default domain is
     *          enclosed by the retry. Returns nullopt when the result carries no numeric box, its
     *          error bound is not finite, or no face is close enough to the domain edge to be the
     *          clipped one.
     */
    [[nodiscard]] inline std::optional<RenderEvaluationDomain>
    expandedProbeDomain(BoundsResult const & clipped,
                          RenderEvaluationDomain const & currentDomain)
    {
        if (!clipped.isNumeric() || !std::isfinite(clipped.errorBound))
        {
            return std::nullopt;
        }
        auto const tolerance = std::max(clipped.errorBound, 0.0f);
        RenderEvaluationDomain expanded = currentDomain;
        bool changed = false;
        for (std::size_t axis = 0u; axis < 3u; ++axis)
        {
            auto const span = currentDomain.max[axis] - currentDomain.min[axis];
            if (!std::isfinite(span) || span <= 0.0f)
            {
                return std::nullopt;
            }
            if (clipped.modelBounds->min[axis] <= currentDomain.min[axis] + tolerance)
            {
                expanded.min[axis] = currentDomain.min[axis] - span;
                changed = true;
            }
            if (clipped.modelBounds->max[axis] >= currentDomain.max[axis] - tolerance)
            {
                expanded.max[axis] = currentDomain.max[axis] + span;
                changed = true;
            }
        }
        if (!changed || !expanded.isValid())
        {
            return std::nullopt;
        }
        return expanded;
    }

    /**
     * @brief Next-stage probe domain for iterative local refinement.
     * @details Tightens around a valid non-clipped result only when its error bound still exceeds
     *          `targetErrorBoundMm` and the new domain's max axis span shrinks by at least 30%.
     */
    [[nodiscard]] inline std::optional<RenderEvaluationDomain>
    refinedProbeDomain(BoundsResult const & currentResult,
                       RenderEvaluationDomain const & currentDomain,
                       float targetErrorBoundMm = 0.25f)
    {
        if (!currentResult.isNumeric() || currentResult.touchesProbeDomain
            || !std::isfinite(currentResult.errorBound)
            || currentResult.errorBound <= targetErrorBoundMm)
        {
            return std::nullopt;
        }
        auto const candidate = tightenedProbeDomain(currentResult, currentDomain);
        if (!candidate.has_value())
        {
            return std::nullopt;
        }
        auto const maxSpan = [](RenderEvaluationDomain const & domain) {
            return std::max({domain.max[0] - domain.min[0],
                             domain.max[1] - domain.min[1],
                             domain.max[2] - domain.min[2]});
        };
        if (maxSpan(*candidate) >= maxSpan(currentDomain) * 0.7f)
        {
            return std::nullopt;
        }
        return candidate;
    }
}
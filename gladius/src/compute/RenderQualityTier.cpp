#include "compute/RenderQualityTier.h"

#include <algorithm>
#include <cmath>

namespace gladius::compute
{
    namespace
    {
        /**
         * @brief Throughput cutoffs for a sample whose busy time came from GPU timestamps.
         *
         * Calibrated on the @ref QualityTierCalibration convention (march steps over the fastest
         * measured band). Timestamped bands measure the march alone, which is how the native gtest
         * corpus measures 3-13 Gsteps/s on an Apple AGX desktop.
         */
        inline constexpr double LOW_TIER_STEPS_PER_SECOND = 1.0e9;
        /// @brief Measured steps/s at or below which a timestamped device is laptop/iGPU class.
        inline constexpr double MEDIUM_TIER_STEPS_PER_SECOND = 2.5e9;

        /**
         * @brief Throughput cutoffs for a sample whose busy time was a queue lifetime.
         *
         * A browser build cannot timestamp the march, so a band's busy time is the lifetime of its
         * queue submission and also carries the submission and readback cost: the same Apple AGX
         * desktop that measures 3-13 Gsteps/s natively measures 0.8-1.3 Gsteps/s in Chrome. Those
         * two bases are not comparable, so each gets its own cutoffs: a desktop browser has to clear
         * 300 Msteps/s to escape phone settings and 2 Gsteps/s to earn High. The queue-lifetime Low
         * cutoff is provisional - it has not been confirmed against a real phone yet, so a phone
         * that measures in between simply keeps the Medium the static signals already chose rather
         * than being pushed into settings it may not need.
         *
         * The in-page benchmark harness reports a much smaller @c stepsPerSecond for the same
         * hardware: it divides one frame's steps by the queue lifetime at 256^2/512^2, where fixed
         * submission overhead dominates. That figure is only comparable across runs of the harness
         * and must not be fed to these thresholds.
         */
        inline constexpr double LOW_TIER_QUEUE_STEPS_PER_SECOND = 300.0e6;
        /// @brief Measured steps/s at or below which a queue-lifetime device is laptop/iGPU class.
        inline constexpr double MEDIUM_TIER_QUEUE_STEPS_PER_SECOND = 2.0e9;

        /**
         * @brief Maps a measured throughput to a tier using the cutoffs of its measurement basis.
         */
        RenderQualityTier tierFromThroughput(double stepsPerSecond, bool gpuTimestampsAvailable) noexcept
        {
            auto const lowCutoff = gpuTimestampsAvailable ? LOW_TIER_STEPS_PER_SECOND
                                                          : LOW_TIER_QUEUE_STEPS_PER_SECOND;
            auto const mediumCutoff = gpuTimestampsAvailable ? MEDIUM_TIER_STEPS_PER_SECOND
                                                             : MEDIUM_TIER_QUEUE_STEPS_PER_SECOND;

            if (stepsPerSecond <= lowCutoff)
            {
                return RenderQualityTier::Low;
            }
            if (stepsPerSecond <= mediumCutoff)
            {
                return RenderQualityTier::Medium;
            }
            return RenderQualityTier::High;
        }
    }

    std::optional<double> marchStepsPerSecond(std::uint64_t const totalSteps,
                                              double const gpuBusyMs) noexcept
    {
        if (totalSteps == 0ull || !(gpuBusyMs > 0.0) || !std::isfinite(gpuBusyMs))
        {
            return std::nullopt;
        }
        return static_cast<double>(totalSteps) / (gpuBusyMs / 1000.0);
    }

    double canonicalGpuBusyMs(double const gpuPassMs,
                              bool const gpuTimestampsAvailable,
                              double const submitToWorkDoneMs) noexcept
    {
        if (gpuTimestampsAvailable && gpuPassMs > 0.0 && std::isfinite(gpuPassMs))
        {
            return gpuPassMs;
        }
        return submitToWorkDoneMs > 0.0 && std::isfinite(submitToWorkDoneMs) ? submitToWorkDoneMs : 0.0;
    }

    std::optional<double> QualityTierCalibration::addSample(std::uint64_t const steps,
                                                            double const busyMs) noexcept
    {
        if (m_sampled)
        {
            return std::nullopt;
        }
        if (busyMs < MIN_SAMPLE_MS || busyMs > MAX_SAMPLE_MS)
        {
            return std::nullopt;
        }
        // The first frames of a session sit behind pipeline compilation and the precomputed-SDF
        // prebake that were queued ahead of them, so their queue lifetime describes the startup
        // backlog rather than the device.
        if (m_usableSamples < MIN_WARMUP_SAMPLES)
        {
            ++m_usableSamples;
            return std::nullopt;
        }
        ++m_usableSamples;
        m_steps += steps;
        m_busyMs += busyMs;
        auto const rate = marchStepsPerSecond(steps, busyMs);
        if (rate.has_value() && *rate > m_bestStepsPerSecond)
        {
            m_bestStepsPerSecond = *rate;
            m_bestBandSteps = steps;
            m_bestBandBusyMs = busyMs;
        }
        if (m_usableSamples < MIN_SAMPLES || m_busyMs < MIN_BUSY_MS)
        {
            return std::nullopt;
        }
        if (m_bestStepsPerSecond <= 0.0)
        {
            return std::nullopt;
        }
        m_sampled = true;
        m_measuredStepsPerSecond = m_bestStepsPerSecond;
        return m_measuredStepsPerSecond;
    }

    char const * qualityTierToString(RenderQualityTier tier) noexcept
    {
        switch (tier)
        {
        case RenderQualityTier::Low:
            return "low";
        case RenderQualityTier::Medium:
            return "medium";
        case RenderQualityTier::High:
            return "high";
        }
        return "high";
    }

    RenderQualityTier qualityTierFromString(std::string const & value)
    {
        if (value == "low")
        {
            return RenderQualityTier::Low;
        }
        if (value == "medium")
        {
            return RenderQualityTier::Medium;
        }
        return RenderQualityTier::High;
    }

    char const * qualityTierSelectionToString(QualityTierSelection selection) noexcept
    {
        switch (selection)
        {
        case QualityTierSelection::Auto:
            return "auto";
        case QualityTierSelection::Low:
            return "low";
        case QualityTierSelection::Medium:
            return "medium";
        case QualityTierSelection::High:
            return "high";
        }
        return "auto";
    }

    QualityTierSelection qualityTierSelectionFromString(std::string const & value)
    {
        if (value == "low")
        {
            return QualityTierSelection::Low;
        }
        if (value == "medium")
        {
            return QualityTierSelection::Medium;
        }
        if (value == "high")
        {
            return QualityTierSelection::High;
        }
        return QualityTierSelection::Auto;
    }

    RenderQualityTier chooseQualityTier(GpuDeviceProfile const & profile,
                                        QualityTierSelection selection)
    {
        if (selection != QualityTierSelection::Auto)
        {
            switch (selection)
            {
            case QualityTierSelection::Low:
                return RenderQualityTier::Low;
            case QualityTierSelection::Medium:
                return RenderQualityTier::Medium;
            case QualityTierSelection::High:
                return RenderQualityTier::High;
            case QualityTierSelection::Auto:
                break;
            }
        }

        // A direct measurement is the only signal that reflects real throughput, so it outranks
        // every static heuristic.
        if (profile.measuredStepsPerSecond > 0.0)
        {
            return tierFromThroughput(profile.measuredStepsPerSecond, profile.gpuTimestampsAvailable);
        }

        // A build that cannot time the GPU pass cannot rule out a slow device, so it starts one
        // tier conservative; the measured sample promotes it once calibration completes.
        auto const unmeasurable = !profile.gpuTimestampsAvailable;

        if (profile.mobileClass || profile.compactSurface)
        {
            return RenderQualityTier::Low;
        }

        // Narrow subgroups mean less per-thread latency hiding for a long-step marcher.
        auto const narrowSubgroups = profile.subgroupMaxSize > 0u && profile.subgroupMaxSize <= 16u;
        if (profile.available && (narrowSubgroups || unmeasurable))
        {
            return RenderQualityTier::Medium;
        }

        return RenderQualityTier::High;
    }

    QualityTierSettings settingsForQualityTier(RenderQualityTier tier) noexcept
    {
        QualityTierSettings settings{};
        switch (tier)
        {
        case RenderQualityTier::High:
            // Every value is a no-op: the shipped desktop path is unchanged.
            settings.maxFramePixels = 16u * 1024u * 1024u;
            break;
        case RenderQualityTier::Medium:
            settings.renderScaleFactor = 0.85f;
            settings.previewScaleFactor = 0.8f;
            settings.maxRaySteps = 2048u;
            settings.previewMaxRaySteps = 600u;
            // Shadows dominate the cost profile: 19.5M shadow taps against 2.96M AO taps at
            // 1024^2, so the cheap tap counts buy the most back for the least visible loss.
            settings.shadingFlags = RENDER_FLAG_FAST_SHADOW | RENDER_FLAG_FAST_AO;
            settings.prebakeGridSize = 128u;
            settings.browserDispatchPixels = 32u * 1024u;
            settings.browserCanvasDprCap = 2.0f;
            settings.maxFramePixels = 4u * 1024u * 1024u;
            settings.maxPreviewPixels = 2u * 1024u * 1024u;
            // A coarse probe only has to be finer than framing needs: 64 samples over the
            // 1200 mm default domain is a 18.75 mm cell. Fewer, larger fence units keep the
            // queue round trips down, and a bigger post-pass step is affordable on a desktop CPU.
            settings.boundsProbeResolution = 64u;
            settings.boundsBatchPoints = 64u * 1024u;
            settings.boundsAnalysisSlabsPerStep = 16u;
            settings.boundsPumpBudgetMs = 8.0f;
            settings.prebakeVoxelsPerSlab = 128u * 1024u;
            break;
        case RenderQualityTier::Low:
            settings.renderScaleFactor = 0.6f;
            settings.previewScaleFactor = 0.6f;
            settings.maxRaySteps = 1024u;
            settings.previewMaxRaySteps = 400u;
            settings.shadingFlags = RENDER_FLAG_FAST_SHADOW | RENDER_FLAG_FAST_AO;
            settings.prebakeGridSize = 64u;
            settings.browserDispatchPixels = 16u * 1024u;
            settings.browserCanvasDprCap = 1.5f;
            settings.maxFramePixels = 2u * 1024u * 1024u;
            settings.maxPreviewPixels = 700u * 1024u;
            // Phone budgets: the numbers below are estimates, not measured device constants. What
            // matters is the shape - a coarse probe that costs 1/64th the samples, a post-pass
            // stepped in 4-layer slabs, and one bounded slice of work per UI frame.
            settings.boundsProbeResolution = 48u;
            settings.boundsBatchPoints = 32u * 1024u;
            settings.boundsAnalysisSlabsPerStep = 4u;
            settings.boundsPumpBudgetMs = 4.0f;
            settings.prebakeVoxelsPerSlab = 48u * 1024u;
            break;
        }
        return settings;
    }

    void applyQualityTierSettings(RenderSettingsSnapshot & settings,
                                  QualityTierSettings const & tier) noexcept
    {
        if (tier.maxRaySteps != 0u)
        {
            // The tier is a ceiling: a user who already asked for fewer steps keeps them.
            auto const candidate = settings.maxRaySteps == 0u
                                     ? tier.maxRaySteps
                                     : std::min(settings.maxRaySteps, tier.maxRaySteps);
            settings.maxRaySteps = std::clamp(candidate, MIN_RAY_STEPS, MAX_RAY_STEPS);
        }
        if (tier.previewMaxRaySteps != 0u)
        {
            auto const candidate = settings.previewMaxRaySteps == 0u
                                     ? tier.previewMaxRaySteps
                                     : std::min(settings.previewMaxRaySteps, tier.previewMaxRaySteps);
            settings.previewMaxRaySteps =
              std::clamp(candidate, MIN_PREVIEW_RAY_STEPS, MAX_RAY_STEPS);
        }
        // Keep the preview budget inside the full-frame budget, which snapshot validity requires.
        settings.previewMaxRaySteps = std::min(settings.previewMaxRaySteps, settings.maxRaySteps);
        settings.flags |= tier.shadingFlags;
    }

    bool fitViewportToPixelBudget(std::uint32_t const width,
                                  std::uint32_t const height,
                                  std::uint32_t const maxPixels,
                                  std::uint32_t & outWidth,
                                  std::uint32_t & outHeight) noexcept
    {
        outWidth = width;
        outHeight = height;
        if (width == 0u || height == 0u || maxPixels == 0u)
        {
            return false;
        }

        auto const pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
        if (pixels <= maxPixels)
        {
            return true;
        }

        auto const scale = std::sqrt(static_cast<long double>(maxPixels) /
                                     static_cast<long double>(pixels));
        outWidth = std::max(1u, static_cast<std::uint32_t>(std::lround(static_cast<long double>(width) * scale)));
        outHeight = std::max(1u, static_cast<std::uint32_t>(std::lround(static_cast<long double>(height) * scale)));

        // Rounding up on both edges can exceed the budget by a pixel; shrink one edge instead.
        while (static_cast<std::uint64_t>(outWidth) * outHeight > maxPixels &&
               (outWidth > 1u || outHeight > 1u))
        {
            if (outWidth >= outHeight)
            {
                outWidth -= 1u;
            }
            else
            {
                outHeight -= 1u;
            }
        }

        return outWidth >= 1u && outHeight >= 1u;
    }
}

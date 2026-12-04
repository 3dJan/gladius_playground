#pragma once

#include "RenderContracts.h"

#include <cstdint>
#include <optional>
#include <string>

namespace gladius::compute
{
    /// @brief Coarse device class the ray-march budget is chosen for.
    enum class RenderQualityTier
    {
        /// Phone/tablet GPU and browsers without GPU timestamps.
        Low,
        /// Laptop iGPU, small-window desktop browser, Arm SBC class.
        Medium,
        /// Desktop dGPU class. Reproduces the shipped desktop settings exactly.
        High,
    };

    [[nodiscard]] char const * qualityTierToString(RenderQualityTier tier) noexcept;

    /// @brief Parses a persisted or query-supplied tier name; unknown values give @c Auto.
    [[nodiscard]] RenderQualityTier qualityTierFromString(std::string const & value);

    /// @brief User-selectable tier; @c Auto derives the tier from the device profile.
    enum class QualityTierSelection
    {
        Auto,
        Low,
        Medium,
        High,
    };

    [[nodiscard]] char const * qualityTierSelectionToString(QualityTierSelection selection) noexcept;
    [[nodiscard]] QualityTierSelection qualityTierSelectionFromString(std::string const & value);

    /**
     * @brief Backend-neutral description of how fast the current GPU is.
     *
     * Deliberately free of any WebGPU type so the tier policy is unit-testable without a device
     * and shared by the native and browser builds.
     */
    struct GpuDeviceProfile
    {
        /// @brief True when the driver reported usable limits; otherwise desktop defaults are kept.
        bool available{false};
        /// @brief Driver-reported phone/tablet GPU family.
        bool mobileClass{false};
        /**
         * @brief True when the UI is drawn on a compact (phone-sized or touch) surface.
         * @details GPU names cannot provide this: Apple reports "Apple GPU"/AGX on both iPhone and
         *          M-series Macs, so name matching would degrade desktop Macs too.
         */
        bool compactSurface{false};
        /// @brief True when the build cannot measure GPU-pass duration (Emscripten today).
        bool gpuTimestampsAvailable{true};
        /// @brief Reported sub-cores per subgroup; 0 when unknown.
        std::uint32_t subgroupMaxSize{0u};

        /**
         * @brief Measured march throughput in the canonical unit of @ref marchStepsPerSecond;
         *        0 when uncalibrated.
         * @details Populated from completed frame metrics and frame timing, so it reflects the
         *          shader and settings in use, not just the adapter.
         */
        double measuredStepsPerSecond{0.0};
    };

    /**
     * @brief Every per-tier render budget in one place.
     *
     * These are tunable data, not logic: they were chosen from the desktop WebGPU baseline
     * (specs/031-webgpu-raymarch-performance) and must be re-measured on device before being
     * adjusted further.
     */
    struct QualityTierSettings
    {
        /**
         * @brief Multiplier on top of the user's `quality` setting for the full frame.
         * @details 1.0 leaves the shipped desktop resolution untouched; the tiers below scale it
         *          down. Kept relative so the user slider stays authoritative.
         */
        float renderScaleFactor{1.0f};
        /// @brief Multiplier on top of the interactive preview scale the coordinator chooses.
        float previewScaleFactor{1.0f};

        /// @brief Full-frame march step budget; 0 keeps whatever the user configured.
        std::uint32_t maxRaySteps{0u};
        /// @brief Interactive preview step budget; 0 keeps whatever the user configured.
        std::uint32_t previewMaxRaySteps{0u};

        /// @brief Extra march flags for every frame; High keeps this empty.
        /// @details Interactive previews already get the full preview flag set from
        ///          WebGPUFrameAccelerationPolicy, so this only has to cover the settled frames.
        std::uint32_t shadingFlags{0u};

        /// @brief Precomputed-SDF grid edge in voxels; 0 keeps the shipped heuristic.
        std::uint32_t prebakeGridSize{0u};
        /**
         * @brief Edge length of the coarse bounds probe that unblocks camera framing.
         * @details Bounds cost is the product of sample count and per-sample graph complexity, so
         *          this is the knob that scales with the 3MF rather than the device. The
         *          authoritative probe is deliberately untouched and stays at full resolution.
         */
        std::uint32_t boundsProbeResolution{0u};
        /**
         * @brief Z layers of the bounds post-pass analysed per cooperative step.
         * @details A step is one UI frame of the post-pass, so a smaller value spreads the same
         *          total work over more frames. 0 keeps the shipped step size.
         */
        std::uint32_t boundsAnalysisSlabsPerStep{0u};
        /**
         * @brief Largest sample count packed into one bounds-probe dispatch and readback fence.
         * @details On tile-based GPUs every command-buffer switch has a fixed cost, so this trades
         *          round trips against how often the probe can be cancelled or yield to a frame.
         *          0 keeps the shipped batch size.
         */
        std::uint32_t boundsBatchPoints{0u};
        /**
         * @brief Wall-clock budget in milliseconds one UI frame may spend driving the bounds task.
         * @details Bounds steps that are already runnable (post-pass slabs) would otherwise all run
         *          back to back inside a single frame. 0 leaves the task unthrottled.
         */
        float boundsPumpBudgetMs{0.0f};
        /**
         * @brief Target voxels the prebake bakes per dispatch and fence.
         * @details A slab count silently changes meaning with grid size; a voxel target keeps one
         *          GPU submission a bounded unit of time whatever the grid. 0 keeps the shipped
         *          slice count.
         */
        std::uint32_t prebakeVoxelsPerSlab{0u};
        /**
         * @brief Largest row band the browser path packs into one compute dispatch and fence.
         * @details 0 keeps the shipped behaviour of dispatching the whole frame at once. One
         *          knob is enough: a fence is only issued per dispatch, so a larger band is
         *          exactly the same trade of fewer round trips against coarser cancellation.
         */
        std::uint32_t browserDispatchPixels{0u};
        /**
         * @brief Highest canvas device-pixel ratio the tier allows in the browser shell.
         * @details 0 keeps the device ratio. A phone reports 3x, which multiplies the whole
         *          UI pass cost without a visible gain on a small panel.
         */
        float browserCanvasDprCap{0.0f};
        /// @brief Largest frame area this tier is allowed to render.
        std::uint32_t maxFramePixels{16u * 1024u * 1024u};
        /// @brief Largest interactive-preview area this tier is allowed to render.
        std::uint32_t maxPreviewPixels{10u * 1024u * 1024u};
    };

    /**
     * @brief Derives the tier from a device profile.
     *
     * Adapter limits describe capability, not speed, so a measured throughput sample outranks the
     * static heuristic whenever one exists. Without any signal the result is @c High, which keeps
     * existing desktop behaviour unchanged.
     */
    [[nodiscard]] RenderQualityTier chooseQualityTier(GpuDeviceProfile const & profile,
                                                      QualityTierSelection selection);

    /**
     * @brief Device throughput in the canonical unit shared by @ref GpuDeviceProfile and the
     *        browser benchmark harness: ray-march steps per second of GPU busy time.
     * @param totalSteps March steps attributed to the frame(s) (FrameMetrics::totalSteps).
     * @param gpuBusyMs  GPU busy time of the same frames, milliseconds.
     * @return Steps per second, or nothing when the inputs cannot describe a rate.
     *
     * Two timing sources exist and they are deliberately interchangeable here:
     * - @c FrameTiming::gpuPassMs, from GPU timestamp queries. Native only; today's browser build
     *   has no timestamp query support.
     * - @c FrameTiming::submitToWorkDoneMs, the queue lifetime. Available everywhere, and it
     *   includes submission overhead, so it is a slight underestimate on desktops.
     *
     * @details Steps are used instead of frames because frame cost is policy dependent: a High tier
     *          frame costs several times the steps of a Low tier frame, so frames per second cannot
     *          compare two devices or two tiers.
     *
     * @note The @c stepsPerSecond field of @c tools/webbench/run_web_bench.py divides one frame's
     *       steps by that frame's queue lifetime at a small fixed resolution, where submission
     *       overhead dominates. The formula matches @ref GpuDeviceProfile::measuredStepsPerSecond,
     *       the measurement window does not, so harness output is comparable across harness runs
     *       only - compare it with @c scripts/web_bench_compare.py, not with the tier thresholds.
     */
    [[nodiscard]] std::optional<double> marchStepsPerSecond(std::uint64_t totalSteps,
                                                            double gpuBusyMs) noexcept;

    /**
     * @brief Bounded throughput measurement that turns submitted frames into a tier sample.
     * @details A single frame is too noisy to decide a tier with, and one frame's cost depends on how
     *          much of the frame was even rendered. The window therefore collects several full-quality
     *          frames and reports the fastest of them: every known error in this measurement basis -
     *          submission, the readback fence, the browser's deferred completion callback - can only
     *          make a frame look slower than the device is, so the best frame is the closest estimate
     *          of throughput and the average is not. Only full-quality frames may be added: preview
     *          frames are deliberately tiny, so fixed submission overhead would dominate their rate.
     */
    class QualityTierCalibration
    {
      public:
        /// @brief Number of full-quality frames whose counters were claimed.
        [[nodiscard]] std::uint32_t claimedFrames() const noexcept
        {
            return m_claimedFrames;
        }
        /// @brief True when enough device time has been measured to describe a rate.
        [[nodiscard]] bool isSampled() const noexcept
        {
            return m_sampled;
        }
        /// @brief Device milliseconds measured in the window so far.
        [[nodiscard]] double sampledBusyMs() const noexcept
        {
            return m_busyMs;
        }
        /// @brief March steps counted in the window so far.
        [[nodiscard]] std::uint64_t sampledSteps() const noexcept
        {
            return m_steps;
        }
        /// @brief Bands the window accepted as samples, warmup included.
        [[nodiscard]] std::uint32_t usableSamples() const noexcept
        {
            return m_usableSamples;
        }
        /// @brief Steps of the band the reported rate came from.
        [[nodiscard]] std::uint64_t bestBandSteps() const noexcept
        {
            return m_bestBandSteps;
        }
        /// @brief Device milliseconds of the band the reported rate came from.
        [[nodiscard]] double bestBandBusyMs() const noexcept
        {
            return m_bestBandBusyMs;
        }
        /// @brief The completed rate; 0 until the sample is complete.
        [[nodiscard]] double measuredStepsPerSecond() const noexcept
        {
            return m_measuredStepsPerSecond;
        }
        /**
         * @brief True when the next frame's counters should be collected.
         * @details The window stays open until it holds @c MIN_SAMPLES usable frames beyond the warmup
         *          and @c MIN_BUSY_MS of device time, so it costs roughly that much measured rendering
         *          rather than a fixed frame count. The @c maxFrames ceiling keeps it a startup cost if
         *          a device never reaches that time.
         */
        [[nodiscard]] bool wantsSample(std::uint32_t maxFrames = DEFAULT_MAX_FRAMES) const noexcept
        {
            return !m_sampled && m_claimedFrames < maxFrames &&
                   (m_usableSamples < MIN_SAMPLES || m_busyMs < MIN_BUSY_MS);
        }
        /// @brief Records that a frame's counters were requested.
        void claimFrame() noexcept
        {
            ++m_claimedFrames;
        }
        /**
         * @brief Adds one completed frame to the window and evaluates the rate.
         * @return The completed rate once the window holds enough frames, otherwise nothing.
         * @details The first @c MIN_WARMUP_SAMPLES usable frames are ignored: the first frames of a
         *          session also wait behind pipeline compilation and the precomputed-SDF prebake that
         *          were queued ahead of them. Frames outside @c MIN_SAMPLE_MS..@c MAX_SAMPLE_MS are
         *          ignored too - queue lifetime is the timing basis wherever timestamp queries are
         *          unavailable, and it also covers the wait until the completion callback runs, so an
         *          idle gap in the browser produces an absurdly long "frame".
         */
        [[nodiscard]] std::optional<double> addSample(std::uint64_t steps, double busyMs) noexcept;

        /**
         * @brief Claims a window may spend, so calibration stays a bounded startup cost.
         * @details Set well above the number of claims needed for @c MIN_BUSY_MS, because a
         *          progressive sequence ends in bands too small to be worth a sample and those do
         *          not count towards the measured time.
         */
        static inline constexpr std::uint32_t DEFAULT_MAX_FRAMES = 256u;
        /**
         * @brief Device milliseconds that must be measured before the rate is trustworthy.
         * @details In a browser build each claimed band pays a submission and a readback fence on
         *          top of its march, so a short window reads as a device that is several times
         *          slower than it is. The window has to be long enough for the march to dominate.
         */
        static inline constexpr double MIN_BUSY_MS = 30.0;
        /// @brief Shortest single frame worth counting: below this, overhead dominates the rate.
        static inline constexpr double MIN_SAMPLE_MS = 2.0;
        /**
         * @brief Longest single frame worth counting: above this it contains idle time.
         * @details A frame is a band bounded by @c QualityTierSettings::browserDispatchPixels, so the
         *          slowest device still expected to render one needs well under a second; the real
         *          ceiling comes from the completion callback, which the browser delays while the tab
         *          is not in the foreground and the scheduler polls at roughly 1 Hz. Those waits are
         *          the outliers this drops, and they deflate the measured rate enough to demote a
         *          desktop to Low.
         */
        static inline constexpr double MAX_SAMPLE_MS = 250.0;
        /// @brief Usable frames ignored before measuring, to get past the startup backlog.
        /// @details One is enough: only the first frame waits behind the whole prebake and shader
        ///          compilation that were queued ahead of it.
        static inline constexpr std::uint32_t MIN_WARMUP_SAMPLES = 1u;
        /// @brief Usable frames the window must hold before its estimate counts.
        static inline constexpr std::uint32_t MIN_SAMPLES = 3u;

      private:
        std::uint32_t m_claimedFrames{0u};
        std::uint32_t m_usableSamples{0u};
        std::uint64_t m_steps{0ull};
        double m_busyMs{0.0};
        double m_bestStepsPerSecond{0.0};
        std::uint64_t m_bestBandSteps{0ull};
        double m_bestBandBusyMs{0.0};
        double m_measuredStepsPerSecond{0.0};
        bool m_sampled{false};
    };

    /**
     * @brief Chooses the GPU busy time to use for a throughput sample.
     * @details Prefers the timestamp-query value, which excludes submission overhead. The queue
     *          lifetime is the fallback and the only option in a browser build, which today has no
     *          timestamp query support; it is a slight underestimate, so the calibration
     *          thresholds are derived from samples measured the same way.
     */
    [[nodiscard]] double canonicalGpuBusyMs(double gpuPassMs,
                                            bool gpuTimestampsAvailable,
                                            double submitToWorkDoneMs) noexcept;

    /// @brief The budgets a tier runs with.
    [[nodiscard]] QualityTierSettings settingsForQualityTier(RenderQualityTier tier) noexcept;

    /**
     * @brief Applies a tier's march budgets onto a frame settings snapshot.
     *
     * Only budgets the tier actually sets are touched: a zero step budget leaves the caller's
     * value alone, so a user-configured step count survives the high tier untouched. Preview
     * shading is left to @c applyFrameAccelerationSettings, which already disables shadows and AO
     * outright; adding the coarse flags here would be redundant for previews and is what settles
     * frames need.
     */
    void applyQualityTierSettings(RenderSettingsSnapshot & settings,
                                  QualityTierSettings const & tier) noexcept;

    /**
     * @brief Caps a viewport into the tier's pixel budget while preserving its aspect ratio.
     * @return false when either dimension would fall below one pixel.
     */
    [[nodiscard]] bool fitViewportToPixelBudget(std::uint32_t width,
                                                std::uint32_t height,
                                                std::uint32_t maxPixels,
                                                std::uint32_t & outWidth,
                                                std::uint32_t & outHeight) noexcept;
}

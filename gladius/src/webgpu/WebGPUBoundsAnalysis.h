#pragma once

#include "compute/BoundingBoxContracts.h"
#include "compute/RenderContracts.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace gladius::webgpu
{
    /// @brief Grid edge point counts (resolution + 1 per axis) and total sample count.
    struct ProbeGridDimensions
    {
        std::array<std::uint32_t, 3> points{};
        std::size_t count{};
    };

    /// @brief Grid dimensions for a probe request, or nullopt when the request is unsupportable.
    [[nodiscard]] std::optional<ProbeGridDimensions>
    calculateProbeGridDimensions(compute::BoundsRequest const & request);

    /// @brief Probe z layers analysed per analyzer step.
    inline constexpr std::size_t DEFAULT_ANALYSIS_SLICES_PER_STEP = 8u;

    /// @brief Largest probe grid the post-pass will attempt; larger requests are rejected.
    inline constexpr std::size_t MAX_PROBE_GRID_SAMPLES = 64u * 1024u * 1024u;

    /// @brief Accumulated outcome of a probe post-pass, before it is classified.
    struct ProbeGridAnalysis
    {
        /// @brief Surface extent, already widened by the cell diagonal when only interior samples
        ///        were found.
        compute::RenderBounds bounds{};
        float cellDiagonal{};
        bool hasUsableSurface{};
        bool hasNegativeSamples{};
        bool encounteredNonFinite{};
        std::uint64_t projectedCount{};
    };

    /**
     * @brief Resumable CPU post-pass that turns sampled probe values into model bounds.
     *
     * The pass is split by z layer so the caller can yield to the UI thread between layers: a 256^3
     * probe is ~17M samples followed by ~17M cell tests, which alone would freeze the frame for
     * hundreds of milliseconds. That post-pass, not the GPU probe, dominates bounds latency on slow
     * CPUs, and unlike the probe it does not shrink on its own.
     *
     * Splitting it by layer is result preserving: every accumulation is a min/max reduction plus a
     * counter sum, all associative and commutative, and the precomputed coordinate tables reuse the
     * same arithmetic as the unsplit pass.
     */
    class ProbeGridAnalyzer
    {
      public:
        ProbeGridAnalyzer(compute::BoundsRequest request,
                          ProbeGridDimensions dimensions,
                          std::vector<float> const & values);

        /**
         * @brief Runs up to @p slicesPerStep z layers of the post-pass.
         * @return True while more layers remain.
         */
        bool advance(std::size_t slicesPerStep = DEFAULT_ANALYSIS_SLICES_PER_STEP);

        [[nodiscard]] bool isComplete() const noexcept;

        /// @brief Number of @ref advance calls that did work, for diagnostics.
        [[nodiscard]] std::uint32_t getStepCount() const noexcept
        {
            return m_stepCount;
        }

        /// @brief Accumulated surface and classification inputs. Valid once @ref isComplete is true.
        [[nodiscard]] ProbeGridAnalysis analyze() const;

      private:
        struct Surface
        {
            compute::RenderBounds bounds{};
            bool hasValue{};

            void add(std::array<float, 3> const & point) noexcept;
        };

        [[nodiscard]] std::array<float, 3>
        pointAt(std::size_t x, std::size_t y, std::size_t z) const noexcept;
        [[nodiscard]] std::size_t sampleLayerCount() const noexcept;
        [[nodiscard]] std::size_t cellLayerCount() const noexcept;
        [[nodiscard]] float cellDiagonal() const noexcept;
        void advanceSampleLayer(std::size_t z);
        void advanceCellLayer(std::size_t z);

        compute::BoundsRequest m_request;
        ProbeGridDimensions m_dimensions;
        std::vector<float> const & m_values;

        /// @brief Per-axis world coordinates, computed once instead of per sample.
        std::vector<float> m_axisCoordinates[3];

        std::uint32_t m_stepCount{};
        std::size_t m_nextSampleLayer{};
        std::size_t m_nextCellLayer{};

        Surface m_surfaceBounds;
        Surface m_negativeSampleBounds;
        std::uint64_t m_projectedCount{};
        bool m_nonFinite{};
    };

    /**
     * @brief Turns an accumulated @ref ProbeGridAnalysis into the terminal @ref compute::BoundsResult.
     *
     * Shared by the resumable and one-shot paths so a chunked post-pass cannot classify differently
     * from an unsplit one. @p result carries the probing diagnostics in; they are preserved except
     * for a non-finite probe, which discards them exactly as the unsplit pass always did.
     */
    [[nodiscard]] compute::BoundsResult
    classifyProbeAnalysis(compute::BoundsRequest const & request,
                          ProbeGridAnalysis const & analysis,
                          compute::BoundsResult result);
}

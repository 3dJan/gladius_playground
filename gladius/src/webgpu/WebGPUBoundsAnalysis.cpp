#include "webgpu/WebGPUBoundsAnalysis.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace gladius::webgpu
{
    namespace
    {
        [[nodiscard]] bool fitsProduct(std::size_t const left,
                                       std::size_t const right,
                                       std::size_t & result) noexcept
        {
            if (right != 0u && left > std::numeric_limits<std::size_t>::max() / right)
            {
                return false;
            }
            result = left * right;
            return true;
        }

        [[nodiscard]] constexpr std::size_t
        gridIndex(ProbeGridDimensions const & dimensions,
                  std::size_t const x,
                  std::size_t const y,
                  std::size_t const z) noexcept
        {
            return (z * static_cast<std::size_t>(dimensions.points[1]) + y) *
                       static_cast<std::size_t>(dimensions.points[0]) +
                   x;
        }

        [[nodiscard]] constexpr bool isSignCrossing(float const first,
                                                   float const second,
                                                   float const threshold) noexcept
        {
            return (first <= threshold && second >= -threshold) ||
                   (second <= threshold && first >= -threshold);
        }

        constexpr std::array<std::array<std::size_t, 2>, 12> EDGES{{
          {{0u, 1u}}, {{0u, 2u}}, {{0u, 4u}}, {{1u, 3u}}, {{1u, 5u}}, {{2u, 3u}},
          {{2u, 6u}}, {{3u, 7u}}, {{4u, 5u}}, {{4u, 6u}}, {{5u, 7u}}, {{6u, 7u}}}};

        constexpr std::array<std::array<std::size_t, 3>, 8> CORNER_OFFSETS{{
          {{0u, 0u, 0u}}, {{1u, 0u, 0u}}, {{0u, 1u, 0u}}, {{1u, 1u, 0u}},
          {{0u, 0u, 1u}}, {{0u, 1u, 1u}}, {{0u, 1u, 1u}}, {{1u, 1u, 1u}}}};
    } // namespace

    std::optional<ProbeGridDimensions>
    calculateProbeGridDimensions(compute::BoundsRequest const & request)
    {
        ProbeGridDimensions dimensions;
        std::size_t count = 1u;
        for (std::size_t axis = 0u; axis < 3u; ++axis)
        {
            if (request.probeSettings.resolution[axis] ==
                std::numeric_limits<std::uint32_t>::max())
            {
                return std::nullopt;
            }

            dimensions.points[axis] = request.probeSettings.resolution[axis] + 1u;
            if (!fitsProduct(count, static_cast<std::size_t>(dimensions.points[axis]), count) ||
                count > MAX_PROBE_GRID_SAMPLES)
            {
                return std::nullopt;
            }
        }

        dimensions.count = count;
        return dimensions;
    }

    void ProbeGridAnalyzer::Surface::add(std::array<float, 3> const & point) noexcept
    {
        if (!hasValue)
        {
            bounds.min = point;
            bounds.max = point;
            hasValue = true;
            return;
        }

        for (std::size_t axis = 0u; axis < 3u; ++axis)
        {
            bounds.min[axis] = std::min(bounds.min[axis], point[axis]);
            bounds.max[axis] = std::max(bounds.max[axis], point[axis]);
        }
    }

    ProbeGridAnalyzer::ProbeGridAnalyzer(compute::BoundsRequest request,
                                        ProbeGridDimensions dimensions,
                                        std::vector<float> const & values)
        : m_request{std::move(request)}
        , m_dimensions{dimensions}
        , m_values{values}
    {
        if (values.size() < m_dimensions.count)
        {
            throw std::invalid_argument("Probe grid analyzer needs one value per grid point");
        }

        // The unsplit pass recomputed these divides for every one of ~17M samples. The expression is
        // kept identical so the coordinates stay bit-identical.
        for (std::size_t axis = 0u; axis < 3u; ++axis)
        {
            auto const resolution = m_request.probeSettings.resolution[axis];
            auto const minimum = m_request.probeDomain.min[axis];
            auto const maximum = m_request.probeDomain.max[axis];
            auto & table = m_axisCoordinates[axis];
            table.resize(static_cast<std::size_t>(resolution) + 1u);
            for (std::size_t index = 0u; index <= static_cast<std::size_t>(resolution); ++index)
            {
                table[index] = minimum + (maximum - minimum) *
                                           (static_cast<float>(index) / static_cast<float>(resolution));
            }
        }
    }

    std::size_t ProbeGridAnalyzer::sampleLayerCount() const noexcept
    {
        return static_cast<std::size_t>(m_request.probeSettings.resolution[2]) + 1u;
    }

    std::size_t ProbeGridAnalyzer::cellLayerCount() const noexcept
    {
        return static_cast<std::size_t>(m_request.probeSettings.resolution[2]);
    }

    bool ProbeGridAnalyzer::isComplete() const noexcept
    {
        return m_nextSampleLayer >= sampleLayerCount() && m_nextCellLayer >= cellLayerCount();
    }

    std::array<float, 3> ProbeGridAnalyzer::pointAt(std::size_t const x,
                                                   std::size_t const y,
                                                   std::size_t const z) const noexcept
    {
        return {m_axisCoordinates[0][x], m_axisCoordinates[1][y], m_axisCoordinates[2][z]};
    }

    bool ProbeGridAnalyzer::advance(std::size_t const slicesPerStep)
    {
        if (isComplete())
        {
            return false;
        }
        if (slicesPerStep == 0u)
        {
            throw std::invalid_argument("Probe grid analyzer needs at least one layer per step");
        }

        ++m_stepCount;

        std::size_t processed = 0u;
        while (processed < slicesPerStep && m_nextSampleLayer < sampleLayerCount())
        {
            advanceSampleLayer(m_nextSampleLayer++);
            ++processed;
        }

        // The unsplit pass abandoned the surface projection as soon as it had seen a non-finite
        // distance, so its projection counter stayed at zero. Skipping the cell pass here keeps the
        // reported diagnostics identical, not just the bounds.
        if (m_nonFinite)
        {
            m_nextCellLayer = cellLayerCount();
        }

        while (processed < slicesPerStep && m_nextCellLayer < cellLayerCount())
        {
            advanceCellLayer(m_nextCellLayer++);
            ++processed;
        }

        return !isComplete();
    }

    void ProbeGridAnalyzer::advanceSampleLayer(std::size_t const z)
    {
        auto const & resolution = m_request.probeSettings.resolution;
        auto const threshold = m_request.probeSettings.surfaceThreshold;
        auto const rowStride = static_cast<std::size_t>(m_dimensions.points[0]);
        auto const planeStride = rowStride * static_cast<std::size_t>(m_dimensions.points[1]);

        for (std::size_t y = 0u; y <= static_cast<std::size_t>(resolution[1]); ++y)
        {
            auto const rowBase = z * planeStride + y * rowStride;
            for (std::size_t x = 0u; x <= static_cast<std::size_t>(resolution[0]); ++x)
            {
                auto const value = m_values[rowBase + x];
                if (!std::isfinite(value))
                {
                    m_nonFinite = true;
                    continue;
                }

                auto const point = pointAt(x, y, z);
                if (value < 0.0f)
                {
                    m_negativeSampleBounds.add(point);
                }
                if (std::abs(value) <= threshold)
                {
                    m_surfaceBounds.add(point);
                }
            }
        }
    }

    void ProbeGridAnalyzer::advanceCellLayer(std::size_t const z)
    {
        auto const & resolution = m_request.probeSettings.resolution;
        auto const threshold = m_request.probeSettings.surfaceThreshold;

        for (std::size_t y = 0u; y < static_cast<std::size_t>(resolution[1]); ++y)
        {
            for (std::size_t x = 0u; x < static_cast<std::size_t>(resolution[0]); ++x)
            {
                std::array<float, 8> cornerValues{};
                std::array<std::array<float, 3>, 8> cornerPoints{};
                float minimum = std::numeric_limits<float>::max();
                float maximum = std::numeric_limits<float>::lowest();
                for (std::size_t corner = 0u; corner < cornerValues.size(); ++corner)
                {
                    auto const & offset = CORNER_OFFSETS[corner];
                    cornerValues[corner] = m_values[gridIndex(m_dimensions,
                                                             x + offset[0],
                                                             y + offset[1],
                                                             z + offset[2])];
                    cornerPoints[corner] = pointAt(x + offset[0], y + offset[1], z + offset[2]);
                    minimum = std::min(minimum, cornerValues[corner]);
                    maximum = std::max(maximum, cornerValues[corner]);
                }

                if (minimum > threshold || maximum < -threshold)
                {
                    continue;
                }

                for (auto const & edge : EDGES)
                {
                    auto const first = edge[0];
                    auto const second = edge[1];
                    if (!isSignCrossing(cornerValues[first], cornerValues[second], threshold))
                    {
                        continue;
                    }

                    ++m_projectedCount;

                    auto const & firstPoint = cornerPoints[first];
                    auto const & secondPoint = cornerPoints[second];
                    auto const firstValue = cornerValues[first];
                    auto const secondValue = cornerValues[second];

                    if (std::abs(firstValue) <= threshold)
                    {
                        m_surfaceBounds.add(firstPoint);
                        continue;
                    }
                    if (std::abs(secondValue) <= threshold)
                    {
                        m_surfaceBounds.add(secondPoint);
                        continue;
                    }

                    auto const denominator = secondValue - firstValue;
                    float interpolation = 0.5f;
                    if (std::isfinite(denominator) &&
                        std::abs(denominator) > std::numeric_limits<float>::epsilon())
                    {
                        interpolation = std::clamp(-firstValue / denominator, 0.0f, 1.0f);
                    }

                    std::array<float, 3> point{};
                    for (std::size_t axis = 0u; axis < 3u; ++axis)
                    {
                        point[axis] = firstPoint[axis] +
                                      interpolation * (secondPoint[axis] - firstPoint[axis]);
                    }
                    m_surfaceBounds.add(point);
                }
            }
        }
    }

    float ProbeGridAnalyzer::cellDiagonal() const noexcept
    {
        auto const & resolution = m_request.probeSettings.resolution;
        auto const stepFor = [&](std::size_t const axis)
        {
            auto const extent = m_request.probeDomain.max[axis] - m_request.probeDomain.min[axis];
            return extent / static_cast<float>(resolution[axis]);
        };
        auto const stepX = stepFor(0u);
        auto const stepY = stepFor(1u);
        auto const stepZ = stepFor(2u);
        return std::sqrt(stepX * stepX + stepY * stepY + stepZ * stepZ);
    }

    ProbeGridAnalysis ProbeGridAnalyzer::analyze() const
    {
        ProbeGridAnalysis analysis;
        analysis.cellDiagonal = cellDiagonal();
        analysis.hasNegativeSamples = m_negativeSampleBounds.hasValue;
        analysis.encounteredNonFinite = m_nonFinite;
        analysis.projectedCount = m_projectedCount;

        auto accumulated = m_surfaceBounds;
        if (!accumulated.hasValue && m_negativeSampleBounds.hasValue)
        {
            accumulated.bounds = m_negativeSampleBounds.bounds.expanded(analysis.cellDiagonal);
            accumulated.hasValue = true;
        }

        analysis.bounds = accumulated.bounds;
        analysis.hasUsableSurface = accumulated.hasValue && accumulated.bounds.isValid();
        return analysis;
    }

    compute::BoundsResult classifyProbeAnalysis(compute::BoundsRequest const & request,
                                                ProbeGridAnalysis const & analysis,
                                                compute::BoundsResult result)
    {
        if (analysis.encounteredNonFinite)
        {
            // An untrustworthy probe discards the probing counters, exactly as the unsplit pass did.
            result.diagnostics = {};
            result.status = compute::BoundsResultStatus::Invalid;
            result.errorCode = compute::BoundsErrorCode::NoFiniteDomain;
            result.modelBounds.reset();
            result.authoritative = false;
            result.diagnostics.message =
              "WebGPU bounds probe produced a non-finite model distance";
            return result;
        }

        result.diagnostics.projectedCount = analysis.projectedCount;

        if (!analysis.hasUsableSurface)
        {
            if (analysis.hasNegativeSamples)
            {
                result.status = compute::BoundsResultStatus::Failed;
                result.errorCode = compute::BoundsErrorCode::DomainClipped;
                result.diagnostics.touchedProbeDomain = true;
                result.diagnostics.message =
                  "WebGPU bounds probe found model samples but no contained surface";
                return result;
            }

            result.status = compute::BoundsResultStatus::Empty;
            result.errorCode = compute::BoundsErrorCode::NoSurface;
            result.diagnostics.message = "WebGPU bounds probe found no surface";
            return result;
        }

        auto const threshold = request.probeSettings.surfaceThreshold;
        auto const interim = request.density == compute::BoundsProbeDensity::InterimCoarse;
        result.modelBounds = analysis.bounds;
        result.source = compute::BoundsSource::GpuProbe;
        result.guarantee = interim ? compute::BoundsGuarantee::Approximate
                                   : compute::BoundsGuarantee::NumericalOpenClParity;
        result.errorBound = analysis.cellDiagonal + threshold;
        result.touchesProbeDomain = [&]()
        {
            auto const tolerance = result.errorBound;
            return result.modelBounds->min[0] <= request.probeDomain.min[0] + tolerance ||
                   result.modelBounds->min[1] <= request.probeDomain.min[1] + tolerance ||
                   result.modelBounds->min[2] <= request.probeDomain.min[2] + tolerance ||
                   result.modelBounds->max[0] >= request.probeDomain.max[0] - tolerance ||
                   result.modelBounds->max[1] >= request.probeDomain.max[1] - tolerance ||
                   result.modelBounds->max[2] >= request.probeDomain.max[2] - tolerance;
        }();
        result.diagnostics.touchedProbeDomain = result.touchesProbeDomain;
        // Only an authoritative probe may claim authority over the extent; a coarse probe is a
        // hint for framing and nothing else.
        result.authoritative = !interim && !result.touchesProbeDomain;
        result.status = result.touchesProbeDomain ? compute::BoundsResultStatus::Failed
                                                   : compute::BoundsResultStatus::Ready;
        if (result.touchesProbeDomain)
        {
            result.errorCode = compute::BoundsErrorCode::DomainClipped;
            result.diagnostics.message =
              "WebGPU bounds probe reached the configured evaluation domain";
        }
        else
        {
            result.diagnostics.acceptedCount = result.diagnostics.projectedCount;
        }

        if (request.probeSettings.requireConservativeResult)
        {
            result.status = compute::BoundsResultStatus::Failed;
            result.errorCode = compute::BoundsErrorCode::UnsupportedGraph;
            result.authoritative = false;
            result.diagnostics.message =
              "WebGPU numerical bounds do not satisfy the requested conservative guarantee";
        }

        return result;
    }
}

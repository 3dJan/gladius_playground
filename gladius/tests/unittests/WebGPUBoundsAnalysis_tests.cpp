#include "webgpu/WebGPUBoundsAnalysis.h"

#include "compute/BoundingBoxContracts.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

namespace gladius::webgpu::tests
{
    namespace
    {
        [[nodiscard]] compute::BoundsRequest makeRequest(std::array<std::uint32_t, 3> const & resolution)
        {
            compute::BoundsRequest request;
            request.freshness = compute::RenderFreshnessStamp{.sceneGeneration = 1u,
                                                              .parameterGeneration = 1u};
            request.probeSettings.resolution = resolution;
            request.probeSettings.isoValue = 0.0f;
            request.probeSettings.surfaceThreshold = 0.05f;
            return request;
        }

        /// @brief Signed distance to an axis aligned box, sampled on the probe grid.
        [[nodiscard]] std::vector<float> sampleBox(compute::BoundsRequest const & request,
                                                    ProbeGridDimensions const & dimensions,
                                                    std::array<float, 3> const & center,
                                                    std::array<float, 3> const & halfExtent)
        {
            std::vector<float> values(dimensions.count);
            for (std::size_t z = 0u; z < dimensions.points[2]; ++z)
            {
                for (std::size_t y = 0u; y < dimensions.points[1]; ++y)
                {
                    for (std::size_t x = 0u; x < dimensions.points[0]; ++x)
                    {
                        auto const coordinate = [&](std::size_t const index,
                                                    std::size_t const axis)
                        {
                            auto const resolution = request.probeSettings.resolution[axis];
                            return request.probeDomain.min[axis] +
                                   (request.probeDomain.max[axis] - request.probeDomain.min[axis]) *
                                     (static_cast<float>(index) / static_cast<float>(resolution));
                        };

                        std::array<float, 3> const point{
                          coordinate(x, 0u), coordinate(y, 1u), coordinate(z, 2u)};
                        // Standard box SDF: length(max(q,0)) + min(max(q),0).
                        std::array<float, 3> q{};
                        for (std::size_t axis = 0u; axis < 3u; ++axis)
                        {
                            q[axis] = std::abs(point[axis] - center[axis]) - halfExtent[axis];
                        }
                        float outsideSquared = 0.0f;
                        for (auto const component : q)
                        {
                            outsideSquared += component > 0.0f ? component * component : 0.0f;
                        }
                        auto const largestInside = std::min(std::max(q[0], std::max(q[1], q[2])), 0.0f);
                        values[(z * dimensions.points[1] + y) * dimensions.points[0] + x] =
                          std::sqrt(outsideSquared) + largestInside;
                    }
                }
            }
            return values;
        }

        /// @brief Runs the post-pass to completion in one call, then classifies it.
        [[nodiscard]] compute::BoundsResult runWholeGrid(compute::BoundsRequest const & request,
                                                         std::vector<float> const & values)
        {
            auto const dimensions = calculateProbeGridDimensions(request);
            ProbeGridAnalyzer analyzer{request, *dimensions, values};
            while (analyzer.advance(std::numeric_limits<std::size_t>::max()))
            {
            }
            compute::BoundsResult result;
            result.probeDomain = request.probeDomain;
            result.freshness = request.freshness;
            return classifyProbeAnalysis(request, analyzer.analyze(), std::move(result));
        }

        /// @brief Runs the same post-pass in fixed-size z layer steps.
        [[nodiscard]] compute::BoundsResult runChunked(compute::BoundsRequest const & request,
                                                       std::vector<float> const & values,
                                                       std::size_t const slicesPerStep)
        {
            auto const dimensions = calculateProbeGridDimensions(request);
            ProbeGridAnalyzer analyzer{request, *dimensions, values};
            while (analyzer.advance(slicesPerStep))
            {
            }
            compute::BoundsResult result;
            result.probeDomain = request.probeDomain;
            result.freshness = request.freshness;
            return classifyProbeAnalysis(request, analyzer.analyze(), std::move(result));
        }

        void expectIdentical(compute::BoundsResult const & expected,
                             compute::BoundsResult const & actual)
        {
            EXPECT_EQ(expected.status, actual.status);
            EXPECT_EQ(expected.errorCode, actual.errorCode);
            EXPECT_EQ(expected.source, actual.source);
            EXPECT_EQ(expected.guarantee, actual.guarantee);
            EXPECT_EQ(expected.authoritative, actual.authoritative);
            EXPECT_EQ(expected.touchesProbeDomain, actual.touchesProbeDomain);
            // Failure outcomes leave errorBound unset, and NaN never compares equal.
            EXPECT_TRUE((std::isnan(expected.errorBound) && std::isnan(actual.errorBound)) ||
                        expected.errorBound == actual.errorBound);
            EXPECT_EQ(expected.diagnostics.projectedCount, actual.diagnostics.projectedCount);
            EXPECT_EQ(expected.diagnostics.acceptedCount, actual.diagnostics.acceptedCount);
            EXPECT_EQ(expected.diagnostics.encounteredNonFinite,
                      actual.diagnostics.encounteredNonFinite);
            EXPECT_EQ(expected.diagnostics.touchedProbeDomain,
                      actual.diagnostics.touchedProbeDomain);
            ASSERT_TRUE(expected.modelBounds.has_value() == actual.modelBounds.has_value());
            if (expected.modelBounds.has_value())
            {
                EXPECT_EQ(expected.modelBounds->min, actual.modelBounds->min);
                EXPECT_EQ(expected.modelBounds->max, actual.modelBounds->max);
            }
        }
    } // namespace

    TEST(ProbeGridAnalyzer, AdvancingByLayers_KeepsResultBitIdentical)
    {
        auto const request = makeRequest({24u, 20u, 16u});
        auto const dimensions = calculateProbeGridDimensions(request);
        ASSERT_TRUE(dimensions.has_value());
        auto const values = sampleBox(request, *dimensions, {-30.0f, 12.0f, 40.0f}, {45.0f, 18.0f, 30.0f});

        auto const expected = runWholeGrid(request, values);
        ASSERT_EQ(expected.status, compute::BoundsResultStatus::Ready);
        EXPECT_GT(expected.diagnostics.projectedCount, 0u);

        for (auto const slicesPerStep : {1u, 2u, 3u, 7u, 16u, 64u})
        {
            expectIdentical(expected, runChunked(request, values, slicesPerStep));
        }
    }

    TEST(ProbeGridAnalyzer, NonFiniteSample_KeepsInvalidOutcomeAndDiscardsCounters)
    {
        auto const request = makeRequest({12u, 12u, 12u});
        auto const dimensions = calculateProbeGridDimensions(request);
        auto values = sampleBox(request, *dimensions, {0.0f, 0.0f, 0.0f}, {20.0f, 20.0f, 20.0f});
        values[dimensions->count / 2u] = std::numeric_limits<float>::quiet_NaN();

        auto const expected = runWholeGrid(request, values);
        EXPECT_EQ(expected.status, compute::BoundsResultStatus::Invalid);
        EXPECT_EQ(expected.errorCode, compute::BoundsErrorCode::NoFiniteDomain);
        // The unsplit pass abandoned the cell scan on a non-finite sample, so no projections. It also
        // returned a fresh error outcome, which is why the flag itself is not carried through.
        EXPECT_FALSE(expected.diagnostics.encounteredNonFinite);
        EXPECT_EQ(expected.diagnostics.projectedCount, 0u);

        for (auto const slicesPerStep : {1u, 4u, 5u})
        {
            auto const actual = runChunked(request, values, slicesPerStep);
            EXPECT_EQ(actual.status, expected.status);
            EXPECT_EQ(actual.errorCode, expected.errorCode);
            EXPECT_EQ(actual.diagnostics.projectedCount, 0u);
            EXPECT_FALSE(actual.modelBounds.has_value());
        }
    }

    TEST(ProbeGridAnalyzer, GridWithoutSurface_KeepsEmptyOutcome)
    {
        auto const request = makeRequest({10u, 10u, 10u});
        auto const dimensions = calculateProbeGridDimensions(request);
        // Everything far outside the surface and positive, so nothing is sampled as interior.
        std::vector<float> values(dimensions->count, 25.0f);

        auto const expected = runWholeGrid(request, values);
        EXPECT_EQ(expected.status, compute::BoundsResultStatus::Empty);
        EXPECT_EQ(expected.errorCode, compute::BoundsErrorCode::NoSurface);
        for (auto const slicesPerStep : {1u, 3u, 11u})
        {
            expectIdentical(expected, runChunked(request, values, slicesPerStep));
        }
    }

    TEST(ProbeGridAnalyzer, SurfaceTouchingProbeDomain_ReportsDomainClipped)
    {
        // A box far larger than the probe domain, so the sampled surface reaches the domain edge.
        auto const request = makeRequest({12u, 12u, 12u});
        auto const dimensions = calculateProbeGridDimensions(request);
        auto const values = sampleBox(request,
                                      *dimensions,
                                      {(request.probeDomain.min[0] + request.probeDomain.max[0]) * 0.5f,
                                       (request.probeDomain.min[1] + request.probeDomain.max[1]) * 0.5f,
                                       (request.probeDomain.min[2] + request.probeDomain.max[2]) * 0.5f},
                                      {5'000.0f, 5'000.0f, 5'000.0f});

        auto const expected = runWholeGrid(request, values);
        EXPECT_EQ(expected.errorCode, compute::BoundsErrorCode::DomainClipped);
        EXPECT_FALSE(expected.authoritative);
        EXPECT_TRUE(expected.touchesProbeDomain);
        for (auto const slicesPerStep : {1u, 5u, 12u})
        {
            expectIdentical(expected, runChunked(request, values, slicesPerStep));
        }
    }

    TEST(ProbeGridAnalyzer, AdvancingAfterCompletion_DoesNoFurtherWork)
    {
        auto const request = makeRequest({16u, 16u, 16u});
        auto const dimensions = calculateProbeGridDimensions(request);
        auto const values = sampleBox(request, *dimensions, {5.0f, -5.0f, 15.0f}, {25.0f, 25.0f, 25.0f});
        ProbeGridAnalyzer analyzer{request, *dimensions, values};

        while (analyzer.advance(3u))
        {
        }
        EXPECT_TRUE(analyzer.isComplete());
        auto const stepCountAtCompletion = analyzer.getStepCount();
        EXPECT_GT(stepCountAtCompletion, 1u);
        EXPECT_FALSE(analyzer.advance(3u));
        EXPECT_EQ(analyzer.getStepCount(), stepCountAtCompletion);

        auto const first = analyzer.analyze();
        auto const second = analyzer.analyze();
        EXPECT_EQ(first.bounds.min, second.bounds.min);
        EXPECT_EQ(first.bounds.max, second.bounds.max);
        EXPECT_EQ(first.projectedCount, second.projectedCount);
        EXPECT_EQ(first.cellDiagonal, second.cellDiagonal);
    }

    TEST(ClassifyProbeAnalysis, InterimCoarseDensity_MarksApproximateAndNeverAuthoritative)
    {
        auto request = makeRequest({32u, 32u, 32u});
        request.density = compute::BoundsProbeDensity::InterimCoarse;
        request.interimResolution = 32u;
        auto const dimensions = calculateProbeGridDimensions(request);
        ASSERT_TRUE(dimensions.has_value());
        auto const values = sampleBox(request, *dimensions, {-10.0f, 5.0f, 20.0f}, {40.0f, 25.0f, 15.0f});

        auto const result = runWholeGrid(request, values);

        ASSERT_EQ(result.status, compute::BoundsResultStatus::Ready);
        EXPECT_EQ(result.guarantee, compute::BoundsGuarantee::Approximate);
        EXPECT_FALSE(result.authoritative);
        // A coarse box may frame the camera, but it must never satisfy the authoritative contract
        // that feeds the clipping plane, tile culling or the prebaked SDF.
        EXPECT_FALSE(result.isUsable());
        EXPECT_TRUE(result.isUsableApproximation());
        // Currentness is defined on top of isUsable(), so a coarse box is never a substitute.
        EXPECT_FALSE(result.isCurrentFor(request.freshness));

        auto authoritative = runWholeGrid(makeRequest({32u, 32u, 32u}), values);
        EXPECT_EQ(authoritative.guarantee, compute::BoundsGuarantee::NumericalOpenClParity);
        EXPECT_TRUE(authoritative.authoritative);
        EXPECT_TRUE(authoritative.isUsable());
        EXPECT_FALSE(authoritative.isUsableApproximation());
    }

    TEST(ClassifyProbeAnalysis, InterimCoarseThresholdOnSubCellPlate_YieldsUsableApproximation)
    {
        // A 4 mm plate offset from every grid plane: on a 18.75 mm cell no sample lands inside the
        // solid, so the shipped sub-micrometre tolerance cannot see it and reports "empty".
        auto request = makeRequest({64u, 64u, 64u});
        request.density = compute::BoundsProbeDensity::InterimCoarse;
        request.interimResolution = 64u;
        auto const dimensions = calculateProbeGridDimensions(request);
        ASSERT_TRUE(dimensions.has_value());
        auto const values = sampleBox(request, *dimensions, {0.0f, 0.0f, 10.0f}, {100.0f, 60.0f, 2.0f});

        request.probeSettings.surfaceThreshold = compute::DEFAULT_BOUNDS_SURFACE_THRESHOLD;
        auto const strict = runWholeGrid(request, values);
        EXPECT_EQ(strict.status, compute::BoundsResultStatus::Empty);

        request.probeSettings.surfaceThreshold =
          compute::coarseSurfaceThreshold(request.probeDomain, request.interimResolution);
        auto const coarse = runWholeGrid(request, values);

        EXPECT_EQ(coarse.status, compute::BoundsResultStatus::Ready);
        EXPECT_GT(coarse.diagnostics.projectedCount, 0u);
        EXPECT_TRUE(coarse.isUsableApproximation());
        ASSERT_TRUE(coarse.modelBounds.has_value());
        // The box has to stay inside its stated error bound, otherwise framing would trust it wrongly.
        EXPECT_NEAR(coarse.modelBounds->min[2], 8.0f, coarse.errorBound);
        EXPECT_NEAR(coarse.modelBounds->max[2], 12.0f, coarse.errorBound);
        EXPECT_NEAR(coarse.modelBounds->min[0], -100.0f, coarse.errorBound);
        EXPECT_NEAR(coarse.modelBounds->max[0], 100.0f, coarse.errorBound);
    }

    TEST(CalculateProbeGridDimensions, ResolutionAboveLimit_RejectsRequest)
    {
        auto const request = makeRequest({512u, 512u, 512u});
        EXPECT_FALSE(calculateProbeGridDimensions(request).has_value());

        auto const ok = makeRequest({128u, 128u, 128u});
        auto const dimensions = calculateProbeGridDimensions(ok);
        ASSERT_TRUE(dimensions.has_value());
        EXPECT_EQ(dimensions->count, 129u * 129u * 129u);
        EXPECT_EQ(dimensions->points[0], 129u);
    }
}

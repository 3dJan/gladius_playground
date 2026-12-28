#include "compute/BoundingBoxContracts.h"

#include <gtest/gtest.h>

#include <limits>

namespace gladius::compute::tests
{
    TEST(RenderBounds, DefaultValueIsNotAUsableModelBox)
    {
        RenderBounds const bounds;

        EXPECT_TRUE(bounds.isFiniteOrdered());
        EXPECT_FALSE(bounds.hasPositiveExtent());
        EXPECT_FALSE(bounds.isValid());
    }

    TEST(RenderBounds, ExpandedBoundsPreserveFiniteOrderedCoordinates)
    {
        RenderBounds const bounds{.min = {-2.0f, 1.0f, 3.0f}, .max = {4.0f, 5.0f, 9.0f}};

        auto const expanded = bounds.expanded(2.0f);

        EXPECT_EQ(expanded.min, (std::array<float, 3>{-4.0f, -1.0f, 1.0f}));
        EXPECT_EQ(expanded.max, (std::array<float, 3>{6.0f, 7.0f, 11.0f}));
        EXPECT_TRUE(expanded.isValid());
    }

    TEST(RenderEvaluationDomain, DefaultValueRepresentsTheNamedBuildVolume)
    {
        RenderEvaluationDomain const domain;

        EXPECT_TRUE(domain.isValid());
        EXPECT_EQ(domain.min, (std::array<float, 3>{0.0f, 0.0f, 0.0f}));
        EXPECT_EQ(domain.max, (std::array<float, 3>{400.0f, 400.0f, 400.0f}));
    }

    TEST(RenderFreshnessStamp, ModelGenerationIgnoresViewGeneration)
    {
        RenderFreshnessStamp first{.sceneGeneration = 4u,
                                   .viewGeneration = 7u,
                                   .parameterGeneration = 9u,
                                   .resourceGeneration = 11u,
                                   .evaluationGeneration = 13u};
        auto second = first;
        second.viewGeneration = 99u;

        EXPECT_TRUE(first.hasSameModelGeneration(second));

        second.resourceGeneration++;
        EXPECT_FALSE(first.hasSameModelGeneration(second));
    }

    TEST(BoundsRequest, DefaultsToTheExpandedOpenClProbeDomain)
    {
        BoundsRequest const request{.freshness = {.sceneGeneration = 1u}};

        EXPECT_TRUE(request.isValid());
        EXPECT_EQ(request.probeDomain.min, (std::array<float, 3>{-400.0f, -400.0f, -400.0f}));
        EXPECT_EQ(request.probeDomain.max, (std::array<float, 3>{800.0f, 800.0f, 800.0f}));
        EXPECT_EQ(request.probeSettings.resolution, (std::array<std::uint32_t, 3>{256u, 256u, 256u}));
        EXPECT_EQ(request.probeSettings.maxIterations, 30u);
    }

    namespace
    {
        BoundsResult numericCoarseResult(RenderBounds const & bounds, float const errorBound)
        {
            BoundsResult result;
            result.status = BoundsResultStatus::Ready;
            result.modelBounds = bounds;
            result.errorBound = errorBound;
            return result;
        }
    } // namespace

    TEST(TightenedProbeDomain, SmallCoarseBox_IsPaddedAndClampedToTheDefaultDomain)
    {
        auto const coarse =
          numericCoarseResult({.min = {-15.0f, -10.0f, 0.0f}, .max = {15.0f, 10.0f, 9.0f}}, 4.0f);

        auto const tightened = tightenedProbeDomain(coarse);

        ASSERT_TRUE(tightened.has_value());
        // Padding is 1.5 x the error bound (6 mm), clamped by the -400..800 default domain.
        EXPECT_EQ(tightened->min, (std::array<float, 3>{-21.0f, -16.0f, -6.0f}));
        EXPECT_EQ(tightened->max, (std::array<float, 3>{21.0f, 16.0f, 15.0f}));
    }

    TEST(TightenedProbeDomain, BoxAtTheDomainEdge_StaysInsideTheDefaultDomain)
    {
        auto const coarse = numericCoarseResult(
          {.min = {-395.0f, 0.0f, 0.0f}, .max = {20.0f, 20.0f, 20.0f}}, 10.0f);

        auto const tightened = tightenedProbeDomain(coarse);

        ASSERT_TRUE(tightened.has_value());
        EXPECT_EQ(tightened->min[0], -400.0f);
        EXPECT_EQ(tightened->max[0], 35.0f);
    }

    TEST(TightenedProbeDomain, ClippedOrUnnumericHint_ReturnsNothing)
    {
        auto clipped = numericCoarseResult({.min = {0.0f, 0.0f, 0.0f}, .max = {1.0f, 1.0f, 1.0f}},
                                           1.0f);
        clipped.touchesProbeDomain = true;
        EXPECT_FALSE(tightenedProbeDomain(clipped).has_value());

        BoundsResult empty;
        EXPECT_FALSE(tightenedProbeDomain(empty).has_value());

        auto noErrorBound =
          numericCoarseResult({.min = {0.0f, 0.0f, 0.0f}, .max = {1.0f, 1.0f, 1.0f}}, 0.0f);
        noErrorBound.errorBound = std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(tightenedProbeDomain(noErrorBound).has_value());
    }

    TEST(TightenedProbeDomain, HintSpanningTheDefaultDomain_ReturnsNothing)
    {
        auto const coarse = numericCoarseResult(
          {.min = {-400.0f, -400.0f, -400.0f}, .max = {800.0f, 800.0f, 800.0f}}, 200.0f);

        EXPECT_FALSE(tightenedProbeDomain(coarse).has_value());
    }

    TEST(ExpandedProbeDomain, ClippedFace_GrowsByTheCurrentSpanOfThatAxis)
    {
        RenderEvaluationDomain const domain{.min = {-400.0f, -400.0f, -400.0f},
                                             .max = {800.0f, 800.0f, 800.0f}};
        auto clipped = numericCoarseResult(
          {.min = {-400.0f, 100.0f, 100.0f}, .max = {200.0f, 200.0f, 200.0f}}, 8.0f);
        clipped.touchesProbeDomain = true;

        auto const expanded = expandedProbeDomain(clipped, domain);

        ASSERT_TRUE(expanded.has_value());
        EXPECT_EQ(expanded->min, (std::array<float, 3>{-1600.0f, -400.0f, -400.0f}));
        EXPECT_EQ(expanded->max, (std::array<float, 3>{800.0f, 800.0f, 800.0f}));
    }

    TEST(ExpandedProbeDomain, ClippedOnBothSides_GrowsBothFaces)
    {
        RenderEvaluationDomain const domain{.min = {-1.0f, -1.0f, -1.0f},
                                             .max = {1.0f, 1.0f, 1.0f}};
        auto clipped = numericCoarseResult(
          {.min = {-1.0f, 0.0f, 0.0f}, .max = {1.0f, 0.5f, 0.5f}}, 0.1f);
        clipped.touchesProbeDomain = true;

        auto const expanded = expandedProbeDomain(clipped, domain);

        ASSERT_TRUE(expanded.has_value());
        EXPECT_EQ(expanded->min, (std::array<float, 3>{-3.0f, -1.0f, -1.0f}));
        EXPECT_EQ(expanded->max, (std::array<float, 3>{3.0f, 1.0f, 1.0f}));
    }

    TEST(ExpandedProbeDomain, BoxNotTouchingTheDomain_ReturnsNothing)
    {
        RenderEvaluationDomain const domain{.min = {-1.0f, -1.0f, -1.0f},
                                             .max = {1.0f, 1.0f, 1.0f}};
        auto inside = numericCoarseResult(
          {.min = {-0.2f, -0.2f, -0.2f}, .max = {0.2f, 0.2f, 0.2f}}, 0.1f);

        EXPECT_FALSE(expandedProbeDomain(inside, domain).has_value());
    }

    TEST(ExpandedProbeDomain, UnnumericOrNonFiniteResult_ReturnsNothing)
    {
        RenderEvaluationDomain const domain{.min = {-1.0f, -1.0f, -1.0f},
                                             .max = {1.0f, 1.0f, 1.0f}};
        BoundsResult empty;
        EXPECT_FALSE(expandedProbeDomain(empty, domain).has_value());

        auto noErrorBound =
          numericCoarseResult({.min = {-1.0f, 0.0f, 0.0f}, .max = {1.0f, 1.0f, 1.0f}}, 1.0f);
        noErrorBound.errorBound = std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(expandedProbeDomain(noErrorBound, domain).has_value());
    }

    TEST(CoarseSurfaceThreshold, DefaultDomainAtCoarseResolution_KeepsOneWholeCell)
    {
        BoundsRequest const request{.freshness = {.sceneGeneration = 1u}};

        // 1200 mm / 64 samples = 18.75 mm, which is the only tolerance at which a coarse probe can
        // see a feature thinner than one cell.
        EXPECT_EQ(coarseSurfaceThreshold(request.probeDomain, DEFAULT_INTERIM_BOUNDS_RESOLUTION), 18.75f);
        EXPECT_EQ(coarseSurfaceThreshold(request.probeDomain, MAX_INTERIM_BOUNDS_RESOLUTION), 9.375f);
        // The coarse tolerance is always at least as wide as the shipped authoritative one, so a
        // coarse probe can never be stricter than the probe it stands in for.
        EXPECT_GT(coarseSurfaceThreshold(request.probeDomain, DEFAULT_INTERIM_BOUNDS_RESOLUTION),
                  DEFAULT_BOUNDS_SURFACE_THRESHOLD);
    }

    TEST(CoarseSurfaceThreshold, DegenerateResolutionOrDomain_KeepsShippedTolerance)
    {
        BoundsRequest const request{.freshness = {.sceneGeneration = 1u}};

        EXPECT_EQ(coarseSurfaceThreshold(request.probeDomain, 0u), DEFAULT_BOUNDS_SURFACE_THRESHOLD);

        RenderEvaluationDomain const flipped{.min = {1.0f, 1.0f, 1.0f}, .max = {-1.0f, -1.0f, -1.0f}};
        EXPECT_EQ(coarseSurfaceThreshold(flipped, 16u), DEFAULT_BOUNDS_SURFACE_THRESHOLD);
    }

    TEST(BoundsRequest, ZeroSceneGenerationIsInvalid)
    {
        BoundsRequest const request;

        EXPECT_FALSE(request.isValid());
    }

    TEST(BoundsResult, BuildVolumeFallbackIsNotUsable)
    {
        BoundsResult const result{.status = BoundsResultStatus::Ready,
                                  .modelBounds = RenderBounds{.min = {0.0f, 0.0f, 0.0f},
                                                              .max = {400.0f, 400.0f, 400.0f}},
                                  .source = BoundsSource::BuildVolumeFallback,
                                  .guarantee = BoundsGuarantee::BuildVolumeFallback,
                                  .authoritative = false};

        EXPECT_FALSE(result.isUsable());
    }

    TEST(BoundsResult, CurrentReadyResultRequiresMatchingModelGeneration)
    {
        RenderFreshnessStamp const freshness{.sceneGeneration = 2u,
                                             .viewGeneration = 3u,
                                             .parameterGeneration = 5u,
                                             .resourceGeneration = 7u,
                                             .evaluationGeneration = 11u};
        BoundsResult const result{.status = BoundsResultStatus::Ready,
                                  .modelBounds = RenderBounds{.min = {-1.0f, -2.0f, -3.0f},
                                                              .max = {1.0f, 2.0f, 3.0f}},
                                  .freshness = freshness,
                                  .source = BoundsSource::GpuProbe,
                                  .guarantee = BoundsGuarantee::NumericalOpenClParity,
                                  .authoritative = true,
                                  .errorBound = 0.0f};

        auto viewChanged = freshness;
        viewChanged.viewGeneration++;
        EXPECT_TRUE(result.isCurrentFor(viewChanged));

        auto parametersChanged = freshness;
        parametersChanged.parameterGeneration++;
        EXPECT_FALSE(result.isCurrentFor(parametersChanged));
    }

    TEST(BoundsResult, NonFiniteErrorBoundIsNotUsable)
    {
        BoundsResult const result{.status = BoundsResultStatus::Ready,
                                  .modelBounds = RenderBounds{.min = {0.0f, 0.0f, 0.0f},
                                                              .max = {1.0f, 1.0f, 1.0f}},
                                  .freshness = {.sceneGeneration = 1u},
                                  .source = BoundsSource::ResourceMetadata,
                                  .guarantee = BoundsGuarantee::ExactMetadata,
                                  .authoritative = true};

        EXPECT_TRUE(std::isnan(result.errorBound));
        EXPECT_FALSE(result.isUsable());
    }
}
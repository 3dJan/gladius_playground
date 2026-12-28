/**
 * @file BoundsFailure_tests.cpp
 * @brief Tests for the bounds diagnostics an unbounded implicit surface produces.
 */

#include "compute/BoundsFailure.h"

#include <gtest/gtest.h>

namespace gladius::compute::tests
{
    namespace
    {
        /// @brief Outcome the probe reports for a surface that runs past the sampled region.
        BoundsResult makeClippedResult()
        {
            BoundsResult result;
            result.status = BoundsResultStatus::Failed;
            result.errorCode = BoundsErrorCode::DomainClipped;
            result.probeDomain = {.min = {-400.0f, -400.0f, -400.0f},
                                  .max = {800.0f, 800.0f, 800.0f}};
            result.modelBounds = RenderBounds{.min = {-400.0f, -400.0f, -400.0f},
                                              .max = {400.0f, 400.0f, 400.0f}};
            result.touchesProbeDomain = true;
            result.diagnostics.touchedProbeDomain = true;
            result.diagnostics.message = "WebGPU bounds probe reached the configured evaluation domain";
            return result;
        }
    }

    TEST(ToString_BoundsErrorCode, DomainClipped_IsStableSnakeCase)
    {
        EXPECT_STREQ(toString(BoundsErrorCode::DomainClipped), "domain_clipped");
        EXPECT_STREQ(toString(BoundsErrorCode::NoSurface), "no_surface");
        EXPECT_STREQ(toString(BoundsResultStatus::Failed), "failed");
    }

    TEST(ResolveCaptureBounds, ClippedProbe_ReturnsMeasuredBox)
    {
        auto const result = makeClippedResult();

        auto const bounds = resolveCaptureBounds(result, kDesignDomainCaptureBounds);

        EXPECT_EQ(bounds.min, (std::array<float, 3>{-400.0f, -400.0f, -400.0f}));
        EXPECT_EQ(bounds.max, (std::array<float, 3>{400.0f, 400.0f, 400.0f}));
    }

    TEST(ResolveCaptureBounds, MeasuredBoxOutsideProbeDomain_IsClampedToIt)
    {
        auto result = makeClippedResult();
        result.probeDomain = {.min = {-20.0f, -20.0f, -20.0f}, .max = {20.0f, 20.0f, 20.0f}};
        result.modelBounds = RenderBounds{.min = {-100.0f, -100.0f, -100.0f},
                                          .max = {100.0f, 100.0f, 100.0f}};

        auto const bounds = resolveCaptureBounds(result, kDesignDomainCaptureBounds);

        EXPECT_EQ(bounds.min, (std::array<float, 3>{-20.0f, -20.0f, -20.0f}));
        EXPECT_EQ(bounds.max, (std::array<float, 3>{20.0f, 20.0f, 20.0f}));
    }

    TEST(ResolveCaptureBounds, NoSurfaceProbe_UsesFallbackBox)
    {
        BoundsResult result;
        result.status = BoundsResultStatus::Empty;
        result.errorCode = BoundsErrorCode::NoSurface;
        result.probeDomain = {.min = {-10.0f, -10.0f, -10.0f}, .max = {10.0f, 10.0f, 10.0f}};

        EXPECT_EQ(resolveCaptureBounds(result, kDesignDomainCaptureBounds).max,
                  kDesignDomainCaptureBounds.max);
    }

    TEST(DescribeBoundsFailure, DomainClipped_ReportsOffDomainAndFix)
    {
        auto const diagnostic = describeBoundsFailure(makeClippedResult());

        EXPECT_EQ(diagnostic.status, "failed");
        EXPECT_EQ(diagnostic.errorCode, "domain_clipped");
        EXPECT_TRUE(diagnostic.hasClippedBounds);
        EXPECT_DOUBLE_EQ(diagnostic.clippedBoundsMm[0], -400.0);
        EXPECT_DOUBLE_EQ(diagnostic.offDomainMm[0], 350.0);
        EXPECT_DOUBLE_EQ(diagnostic.offDomainMm[5], 350.0);
        EXPECT_NE(diagnostic.fix.find("evaluation domain"), std::string::npos);
        EXPECT_NE(diagnostic.toText().find("out_of_bounds:"), std::string::npos);
    }

    TEST(DescribeBoundsFailure, NoSurface_ExplainsEmptyField)
    {
        BoundsResult result;
        result.status = BoundsResultStatus::Empty;
        result.errorCode = BoundsErrorCode::NoSurface;
        result.diagnostics.message = "WebGPU bounds probe found no surface";

        auto const diagnostic = describeBoundsFailure(result);

        EXPECT_FALSE(diagnostic.hasClippedBounds);
        EXPECT_NE(diagnostic.fix.find("root output"), std::string::npos);
    }

    TEST(FormatBoundsFailureForUser, DomainClipped_NamesTheSampledRegionAndRemedy)
    {
        auto const text = formatBoundsFailureForUser(makeClippedResult());

        EXPECT_NE(text.find("-400"), std::string::npos);
        EXPECT_NE(text.find("800"), std::string::npos);
        EXPECT_NE(text.find("measured region"), std::string::npos);
        EXPECT_NE(text.find("move or scale"), std::string::npos);
        EXPECT_NE(text.find("intersect"), std::string::npos);
    }

    TEST(FormatBoundsFailureForUser, NoSurface_NamesTheSampledRegionAndRootOutput)
    {
        BoundsResult result;
        result.status = BoundsResultStatus::Empty;
        result.errorCode = BoundsErrorCode::NoSurface;
        result.probeDomain = {.min = {-10.0f, -10.0f, -10.0f}, .max = {10.0f, 10.0f, 10.0f}};

        auto const text = formatBoundsFailureForUser(result);

        EXPECT_NE(text.find("-10"), std::string::npos);
        EXPECT_NE(text.find("root shape output"), std::string::npos);
    }

    TEST(FormatBoundsFailureForUser, NoFiniteDomain_NamesTheSampledRegion)
    {
        BoundsResult result;
        result.status = BoundsResultStatus::Invalid;
        result.errorCode = BoundsErrorCode::NoFiniteDomain;
        result.probeDomain = {.min = {-5.0f, -5.0f, -5.0f}, .max = {5.0f, 5.0f, 5.0f}};

        auto const text = formatBoundsFailureForUser(result);

        EXPECT_NE(text.find("-5"), std::string::npos);
        EXPECT_NE(text.find("non-finite"), std::string::npos);
    }

    TEST(BoundsFailureDiagnostic_ToJson, DomainsAndCodesAreMachineReadable)
    {
        auto const json = describeBoundsFailure(makeClippedResult()).toJson();

        EXPECT_EQ(json.at("boundsStatus").get<std::string>(), "failed");
        EXPECT_EQ(json.at("boundsErrorCode").get<std::string>(), "domain_clipped");
        EXPECT_EQ(json.at("clippedBoundsMm").size(), 6u);
        EXPECT_EQ(json.at("probeDomainMm").size(), 6u);
        EXPECT_TRUE(json.contains("offDomainMm"));
        EXPECT_TRUE(json.contains("fix"));
    }

    TEST(IsPlaceholderBuildVolume, PlaceholderBox_IsRecognised)
    {
        EXPECT_TRUE(isPlaceholderBuildVolume(kPlaceholderBuildVolume));
        EXPECT_FALSE(isPlaceholderBuildVolume(kDesignDomainCaptureBounds));
    }

    TEST(RefinedProbeDomain, ShrinksFallbackDomainAndStopsAtTargetErrorBound)
    {
        // Arrange: a 1200 mm fallback result with an 8.12 mm error bound on a 32x64x9.6 mm brick
        RenderEvaluationDomain const defaultDomain{.min = {-400.0f, -400.0f, -400.0f},
                                                   .max = {800.0f, 800.0f, 800.0f}};
        BoundsResult fallback;
        fallback.status = BoundsResultStatus::Ready;
        fallback.errorCode = BoundsErrorCode::None;
        fallback.touchesProbeDomain = false;
        fallback.errorBound = 8.119f;
        fallback.modelBounds = RenderBounds{.min = {184.0f, 168.0f, 100.0f},
                                            .max = {216.0f, 232.0f, 109.6f}};

        // Act 1: Stage 3 tightens from 1200 mm down to ~56x88x34 mm
        auto const pass1 = refinedProbeDomain(fallback, defaultDomain);
        ASSERT_TRUE(pass1.has_value());
        EXPECT_LT(pass1->max[0] - pass1->min[0], 100.0f);

        // Act 2: once errorBound drops to <= 0.25 mm, refinement stops
        BoundsResult tight = fallback;
        tight.errorBound = 0.20f;
        EXPECT_FALSE(refinedProbeDomain(tight, *pass1).has_value());
    }
}

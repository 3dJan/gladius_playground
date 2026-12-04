/**
 * @file ViewportFramingResolve_tests.cpp
 * @brief Tests for how a capture is framed when the model has no trustworthy extent.
 */

#include "Document.h"
#include "EventLogger.h"
#include "compute/ViewportFraming.h"

#include <gtest/gtest.h>

#include <memory>

namespace gladius::compute::tests
{
    TEST(ResolveViewportBounds, UnmeasuredModel_FramesWithDesignDomain)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document document{logger};
        document.newModel();

        auto const framing = resolveViewportBounds(document);

        EXPECT_EQ(framing.bounds.min, kDesignDomainCaptureBounds.min);
        EXPECT_EQ(framing.bounds.max, kDesignDomainCaptureBounds.max);
        EXPECT_EQ(framing.source, "design_domain_fallback");
        EXPECT_FALSE(framing.authoritative);
        EXPECT_FALSE(framing.warning.empty());
        EXPECT_NE(framing.warning.find("root shape output"), std::string::npos);
    }

    TEST(ViewportBounds_ToJson, CarriesSourceAndScaleForTheModel)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document document{logger};
        document.newModel();

        auto const json = resolveViewportBounds(document).toJson();

        EXPECT_EQ(json.at("boundsSource").get<std::string>(), "design_domain_fallback");
        EXPECT_EQ(json.at("boundsMm").size(), 6u);
        EXPECT_FALSE(json.at("boundsAuthoritative").get<bool>());
        EXPECT_TRUE(json.contains("warning"));
    }

    TEST(DocumentBoundsFailure, NoBackendRuntime_ReportsNothing)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document document{logger};
        document.newModel();

        EXPECT_FALSE(document.getBoundsFailure().has_value());
        EXPECT_FALSE(document.getCaptureBoundsFailure().has_value());
    }
}

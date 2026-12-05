#include "design/DesignGraph.h"
#include "design/ManufacturingRules.h"
#include "design/ManufacturingValidator.h"
#include "design/PowderMetrics.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <vector>

namespace gladius::design::tests
{
    namespace
    {
        ManufacturingRuleSet makeCustomSet(std::string id = "test-set")
        {
            ManufacturingRuleSet set = ruleSetFromLimits(printabilityLimitsForProcess(ManufacturingProcess::FDM));
            set.id = std::move(id);
            set.displayName = "Test set";
            return set;
        }

        [[nodiscard]] slicer::SdfGrid makeRingGrid(bool coreOpen = false)
        {
            // 5x5 grid, void (+) everywhere except a material ring around the centre cell. The
            // 4-connected flood fill from the border cannot reach the centre through the ring.
            slicer::SdfGrid grid;
            grid.width = 5;
            grid.height = 5;
            grid.clippingArea = float4{0.0f, 0.0f, 4.0f, 4.0f};
            grid.values.assign(static_cast<std::size_t>(grid.width) * grid.height, 1.0f);
            for (int y = 1; y <= 3; ++y)
            {
                for (int x = 1; x <= 3; ++x)
                {
                    if (std::max(std::abs(x - 2), std::abs(y - 2)) == 1)
                    {
                        grid.values[static_cast<std::size_t>(y) * grid.width + x] = -1.0f;
                    }
                }
            }
            if (coreOpen)
            {
                grid.values[static_cast<std::size_t>(2) * grid.width + 3] = 1.0f; // punch a hole in the ring
            }
            return grid;
        }
    } // namespace

    TEST(BuildBaselineRuleCatalogue, DefaultSet_ContainsFourProcessFamilies)
    {
        // Arrange / Act
        auto const catalogue = buildBaselineRuleCatalogue();

        // Assert
        EXPECT_EQ(catalogue.ruleSets().size(), 5u);
        ASSERT_NE(catalogue.find("fdm-default"), nullptr);
        ASSERT_NE(catalogue.find("lpbf-default"), nullptr);
        ASSERT_NE(catalogue.find("sls-pa12-default"), nullptr);
        ASSERT_NE(catalogue.find("sla-default"), nullptr);
        EXPECT_TRUE(catalogue.find("lpbf-default")->isPowderBed());
        EXPECT_TRUE(catalogue.find("sls-pa12-default")->isPowderBed());
        EXPECT_FALSE(catalogue.find("fdm-default")->isPowderBed());
    }

    TEST(BuildBaselineRuleCatalogue, UnconstrainedSet_DisablesEveryRule)
    {
        // Arrange / Act
        auto const catalogue = buildBaselineRuleCatalogue();
        auto const * unconstrained = catalogue.find("unconstrained-default");

        // Assert
        ASSERT_NE(unconstrained, nullptr);
        EXPECT_TRUE(unconstrained->isUnconstrained());
        EXPECT_FALSE(unconstrained->isPowderBed());
        ASSERT_EQ(unconstrained->rules.size(), 6u);
        for (auto const & rule : unconstrained->rules)
        {
            EXPECT_FALSE(rule.enabled) << rule.id;
        }
    }

    TEST(ManufacturingRuleCatalog, LoadDefaultCatalogue_ShippedJsonIncludesUnconstrainedSet)
    {
        // Arrange: the shipped JSON is the primary source; the embedded catalogue is only a fallback
        ManufacturingRuleCatalog catalogue;

        // Act
        auto const shipped = catalogue.loadDefaultCatalogue();

        // Assert
        ASSERT_TRUE(shipped);
        auto const * unconstrained = catalogue.find("unconstrained-default");
        ASSERT_NE(unconstrained, nullptr);
        EXPECT_TRUE(unconstrained->isUnconstrained());
        EXPECT_TRUE(std::none_of(unconstrained->rules.begin(),
                                 unconstrained->rules.end(),
                                 [](RuleSpec const & r) { return r.enabled; }));
    }

    TEST(RuleSetIdForProcess, KnownProcesses_MapToDefaultRuleSets)
    {
        EXPECT_STREQ(ruleSetIdForProcess(ManufacturingProcess::FDM), "fdm-default");
        EXPECT_STREQ(ruleSetIdForProcess(ManufacturingProcess::DMLS_AlSi10Mg), "lpbf-default");
        EXPECT_STREQ(ruleSetIdForProcess(ManufacturingProcess::SLS_PA12), "sls-pa12-default");
        EXPECT_STREQ(ruleSetIdForProcess(ManufacturingProcess::SLA), "sla-default");
    }

    TEST(RuleSetIdForProcess, UnconstrainedProcess_MapsToUnconstrainedRuleSet)
    {
        EXPECT_STREQ(ruleSetIdForProcess(ManufacturingProcess::None), "unconstrained-default");
    }

    TEST(ManufacturingProcessFromString, UnconstrainedAliases_ParseToNone)
    {
        EXPECT_EQ(manufacturingProcessFromString("unconstrained"), ManufacturingProcess::None);
        EXPECT_EQ(manufacturingProcessFromString("NONE"), ManufacturingProcess::None);
        EXPECT_EQ(manufacturingProcessFromString("design_only"), ManufacturingProcess::None);
        EXPECT_EQ(manufacturingProcessFromString("free_form"), ManufacturingProcess::None);
        EXPECT_EQ(toString(ManufacturingProcess::None), std::string{"unconstrained"});
    }

    TEST(DesignGraph, SetManufacturingProcess_Unconstrained_SelectsUnconstrainedRuleSet)
    {
        // Arrange
        DesignGraph graph;
        graph.setManufacturingProcess(ManufacturingProcess::FDM);
        ASSERT_EQ(graph.ruleSetId(), "fdm-default");

        // Act
        graph.setManufacturingProcess(ManufacturingProcess::None);

        // Assert
        EXPECT_EQ(graph.ruleSetId(), "unconstrained-default");
        EXPECT_FALSE(graph.ruleSetOverride().has_value());
    }

    TEST(ManufacturingRuleSet, UnconstrainedJsonRoundTrip_KeepsDisabledRules)
    {
        // Arrange
        auto const catalogue = buildBaselineRuleCatalogue();
        auto const * shipped = catalogue.find("unconstrained-default");
        ASSERT_NE(shipped, nullptr);

        // Act
        ManufacturingRuleSet restored;
        auto const json = shipped->toJson();
        ASSERT_TRUE(restored.fromJson(json));

        // Assert
        EXPECT_TRUE(restored.isUnconstrained());
        ASSERT_EQ(restored.rules.size(), shipped->rules.size());
        for (std::size_t i = 0; i < restored.rules.size(); ++i)
        {
            EXPECT_FALSE(restored.rules[i].enabled);
        }
    }

    TEST(EvaluateRules, UnconstrainedSet_EmitsNoFindingsForAnOversizedThinModel)
    {
        // Arrange: a model that would violate every process rule set
        auto const catalogue = buildBaselineRuleCatalogue();
        auto const * unconstrained = catalogue.find("unconstrained-default");
        ASSERT_NE(unconstrained, nullptr);
        ManufacturingReport report;
        report.hasBounds = true;
        report.withinBuildVolume = false;
        report.hasSdfPlaneMetrics = true;
        report.minWallThicknessMm = 0.05;
        report.overhangRatio = 0.9;
        report.maxBridgeLengthMm = 500.0;

        // Act
        auto const findings = evaluateRules(report, *unconstrained);

        // Assert
        EXPECT_TRUE(findings.empty());
        EXPECT_FALSE(hasBlockingViolations(findings));
    }

    TEST(ManufacturingRuleCatalog, SaveUserOverrideThenLoad_RoundTripsLimitsAndSeverities)
    {
        // Arrange
        auto catalogue = buildBaselineRuleCatalogue();
        ManufacturingRuleSet edited = *catalogue.find("lpbf-default");
        edited.limits.minWallThicknessMm = 0.75;
        if (auto * rule = edited.findRule("wall-thickness"))
        {
            rule->severity = RuleSeverity::Error;
            rule->enabled = false;
        }

        std::filesystem::path const file =
          std::filesystem::temp_directory_path() / ("gladius_rules_test_" + edited.id + ".json");
        ASSERT_TRUE(catalogue.saveUserOverride(file, edited));

        // Act: fresh catalogue picks up the override
        auto reloaded = buildBaselineRuleCatalogue();
        ASSERT_TRUE(reloaded.loadUserOverrides(file));

        // Assert
        auto * found = reloaded.mutableFind("lpbf-default");
        ASSERT_NE(found, nullptr);
        EXPECT_DOUBLE_EQ(found->limits.minWallThicknessMm, 0.75);
        auto * rule = found->findRule("wall-thickness");
        ASSERT_NE(rule, nullptr);
        EXPECT_EQ(rule->severity, RuleSeverity::Error);
        EXPECT_FALSE(rule->enabled);

        std::filesystem::remove(file);
    }

    TEST(ManufacturingRuleCatalog, LoadUserOverrides_UnknownId_AppendsNewRuleSet)
    {
        // Arrange
        auto catalogue = buildBaselineRuleCatalogue();
        ManufacturingRuleSet extra = makeCustomSet("my-custom-set");
        extra.family = "powder-bed";

        std::filesystem::path const file = std::filesystem::temp_directory_path() / "gladius_rules_test_new.json";
        ASSERT_TRUE(catalogue.saveUserOverride(file, extra));

        // Act
        auto reloaded = buildBaselineRuleCatalogue();
        ASSERT_TRUE(reloaded.loadUserOverrides(file));

        // Assert
        EXPECT_EQ(reloaded.ruleSets().size(), 6u);
        ASSERT_NE(reloaded.find("my-custom-set"), nullptr);
        EXPECT_TRUE(reloaded.find("my-custom-set")->isPowderBed());

        std::filesystem::remove(file);
    }

    TEST(EvaluateRules, ThinWallBelowLimit_ViolatesWithErrorWording)
    {
        // Arrange
        ManufacturingRuleSet set = makeCustomSet();
        if (auto * rule = set.findRule("wall-thickness"))
        {
            rule->severity = RuleSeverity::Error;
        }
        ManufacturingReport report;
        report.hasSdfPlaneMetrics = true;
        report.minWallThicknessMm = set.limits.minWallThicknessMm - 0.5;

        // Act
        auto const findings = evaluateRules(report, set);

        // Assert
        auto wall = std::find_if(findings.begin(), findings.end(), [](RuleFinding const & f) {
            return f.ruleId == "wall-thickness";
        });
        ASSERT_NE(wall, findings.end());
        EXPECT_TRUE(wall->violated);
        EXPECT_TRUE(wall->measured);
        EXPECT_NE(wall->message.find("Thin wall detected"), std::string::npos);
        EXPECT_TRUE(hasBlockingViolations(findings));
    }

    TEST(EvaluateRules, MetricNotMeasured_YieldsInfoFindingAndNoBlocking)
    {
        // Arrange: powder rules active, but the report has no SDF plane metrics at all
        auto catalogue = buildBaselineRuleCatalogue();
        auto const * lpbf = catalogue.find("lpbf-default");
        ASSERT_NE(lpbf, nullptr);
        ManufacturingReport report;
        report.hasMeshMetrics = true;

        // Act
        auto const findings = evaluateRules(report, *lpbf);

        // Assert
        auto trapped = std::find_if(findings.begin(), findings.end(), [](RuleFinding const & f) {
            return f.ruleId == "trapped-powder";
        });
        ASSERT_NE(trapped, findings.end());
        EXPECT_FALSE(trapped->measured);
        EXPECT_FALSE(trapped->violated);
        EXPECT_EQ(trapped->severity, RuleSeverity::Info);
        EXPECT_FALSE(hasBlockingViolations(findings));
    }

    TEST(EvaluateRules, DisabledRule_IsSkippedEntirely)
    {
        // Arrange
        ManufacturingRuleSet set = makeCustomSet();
        if (auto * rule = set.findRule("wall-thickness"))
        {
            rule->enabled = false;
        }
        ManufacturingReport report;
        report.hasSdfPlaneMetrics = true;
        report.minWallThicknessMm = 0.1;

        // Act
        auto const findings = evaluateRules(report, set);

        // Assert
        EXPECT_EQ(std::find_if(findings.begin(), findings.end(), [](RuleFinding const & f) {
                    return f.ruleId == "wall-thickness";
                  }),
                  findings.end());
    }

    TEST(ApplyFindingsToReport, MixedFindings_SortIntoWarningsAndPassedChecks)
    {
        // Arrange
        ManufacturingRuleSet set = makeCustomSet();
        if (auto * rule = set.findRule("wall-thickness"))
        {
            rule->severity = RuleSeverity::Error;
        }
        ManufacturingReport report;
        report.hasSdfPlaneMetrics = true;
        report.hasBounds = true;
        report.withinBuildVolume = true;
        report.minWallThicknessMm = 0.1;

        // Act
        applyFindingsToReport(report, evaluateRules(report, set));

        // Assert
        EXPECT_NE(std::find_if(report.warnings.begin(), report.warnings.end(), [](std::string const & w) {
                    return w.find("[blocking] ") == 0 && w.find("Thin wall detected") != std::string::npos;
                  }),
                  report.warnings.end());
        EXPECT_NE(std::find_if(report.passedChecks.begin(), report.passedChecks.end(), [](std::string const & p) {
                    return p == "Within build volume";
                  }),
                  report.passedChecks.end());
    }

    TEST(DesignGraph, SetManufacturingProcess_SelectsRuleSetAndClearsOverride)
    {
        // Arrange
        DesignGraph graph;
        graph.setRuleSetOverride(makeCustomSet("scratch-set"));
        ASSERT_TRUE(graph.ruleSetOverride().has_value());

        // Act
        graph.setManufacturingProcess(ManufacturingProcess::SLS_PA12);

        // Assert
        EXPECT_EQ(graph.ruleSetId(), "sls-pa12-default");
        EXPECT_FALSE(graph.ruleSetOverride().has_value());
    }

    TEST(DesignGraph, RuleSetOverrideJsonRoundTrip_KeepsRulesAndLimits)
    {
        // Arrange
        DesignGraph graph;
        ManufacturingRuleSet edited = makeCustomSet("graph-edit");
        edited.limits.minWallThicknessMm = 2.5;
        if (auto * rule = edited.findRule("wall-thickness"))
        {
            rule->severity = RuleSeverity::Error;
        }
        graph.setRuleSetOverride(edited);

        // Act
        DesignGraph restored;
        ASSERT_TRUE(restored.fromJson(graph.toJson()));

        // Assert
        ASSERT_TRUE(restored.ruleSetOverride().has_value());
        EXPECT_EQ(restored.ruleSetId(), "graph-edit");
        EXPECT_DOUBLE_EQ(restored.ruleSetOverride()->limits.minWallThicknessMm, 2.5);
        auto overrideCopy = *restored.ruleSetOverride();
        auto * rule = overrideCopy.findRule("wall-thickness");
        ASSERT_NE(rule, nullptr);
        EXPECT_EQ(rule->severity, RuleSeverity::Error);
    }

    TEST(DesignGraph, LegacyLimitsJsonWithoutRules_StaysCompatible)
    {
        // Arrange: old graphs stored bare limits without rule metadata
        nlohmann::json json;
        json["manufacturingProcess"] = "fdm";
        json["printabilityLimits"] = {{"minWallThicknessMm", 3.0}, {"maxBridgeLengthMm", 9.0}};

        // Act
        DesignGraph graph;
        ASSERT_TRUE(graph.fromJson(json));

        // Assert
        EXPECT_FALSE(graph.ruleSetOverride().has_value());
        EXPECT_EQ(graph.ruleSetId(), "fdm-default");
        EXPECT_DOUBLE_EQ(graph.printabilityLimits().minWallThicknessMm, 3.0);
        EXPECT_DOUBLE_EQ(graph.printabilityLimits().maxBridgeLengthMm, 9.0);
    }

    TEST(ComputePowderBedMetrics, SealedCavity_ReportsTrappedVolumeWithoutOpening)
    {
        // Arrange: three identical slices with a material ring isolating the centre cell.
        std::vector<slicer::SdfGrid> slices(3, makeRingGrid());
        std::vector<float> const heights{0.0f, 1.0f, 2.0f};

        // Act
        auto const metrics = computePowderBedMetrics(slices, heights);

        // Assert: one trapped cell per slice at 1 mm³ each
        EXPECT_TRUE(metrics.hasClosedCavities);
        EXPECT_DOUBLE_EQ(metrics.trappedCavityVolumeMm3, 3.0);
        EXPECT_DOUBLE_EQ(metrics.minEvacuationOpeningAreaMm2, 0.0);
    }

    TEST(ComputePowderBedMetrics, RingWithHole_NoTrappedPowder)
    {
        // Arrange: same ring, but one ring cell is void, so the flood fill reaches the centre.
        auto const grid = makeRingGrid(true);
        std::vector<slicer::SdfGrid> slices(3, grid);
        std::vector<float> const heights{0.0f, 1.0f, 2.0f};

        // Act
        auto const metrics = computePowderBedMetrics(slices, heights);

        // Assert
        EXPECT_FALSE(metrics.hasClosedCavities);
        EXPECT_DOUBLE_EQ(metrics.trappedCavityVolumeMm3, 0.0);
    }

    TEST(ComputePowderBedMetrics, MismatchedSliceHeights_ReturnsZeroMetrics)
    {
        // Arrange / Act
        auto const metrics = computePowderBedMetrics({makeRingGrid()}, {});

        // Assert
        EXPECT_FALSE(metrics.hasClosedCavities);
        EXPECT_DOUBLE_EQ(metrics.trappedCavityVolumeMm3, 0.0);
    }
} // namespace gladius::design::tests

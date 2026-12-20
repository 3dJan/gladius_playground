#include "CadGates.h"

#include "../Document.h"
#include "../compute/PlaneIntersection.h"
#include "../nodes/GraphFlattener.h"
#include "DesignDomain.h"
#include "DesignGraph.h"
#include "InterfaceCompliance.h"
#include "ManufacturingValidator.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gladius::design
{
    GateResult checkDomainBounds(RenderabilityFacts const & facts,
                                 std::array<double, 3> const & domainMin,
                                 std::array<double, 3> const & domainMax)
    {
        if (!facts.boundsNumeric)
        {
            return GateResult::fail("The model bounds could not be measured, so clipping cannot be ruled out",
                                    {{"measured", false}});
        }

        nlohmann::json evidence = {
          {"min", {facts.boundsMinMax[0], facts.boundsMinMax[1], facts.boundsMinMax[2]}},
          {"max", {facts.boundsMinMax[3], facts.boundsMinMax[4], facts.boundsMinMax[5]}},
          {"domainMin", {domainMin[0], domainMin[1], domainMin[2]}},
          {"domainMax", {domainMax[0], domainMax[1], domainMax[2]}}};

        double overflow = std::numeric_limits<double>::lowest();
        double extentOverflow = std::numeric_limits<double>::lowest();
        std::size_t overflowAxis = 0;
        std::size_t extentOverflowAxis = 0;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            double const axisOverflow = std::max(domainMin[axis] - facts.boundsMinMax[axis],
                                                 facts.boundsMinMax[axis + 3] - domainMax[axis]);
            if (axisOverflow > overflow)
            {
                overflow = axisOverflow;
                overflowAxis = axis;
            }
            double const axisExtentOverflow =
              (facts.boundsMinMax[axis + 3] - facts.boundsMinMax[axis]) - (domainMax[axis] - domainMin[axis]);
            if (axisExtentOverflow > extentOverflow)
            {
                extentOverflow = axisExtentOverflow;
                extentOverflowAxis = axis;
            }
        }
        constexpr char const * kAxisNames[3] = {"x", "y", "z"};

        // A part larger than the domain is a different problem from a part that is merely placed
        // off-centre, and only the first one cannot be fixed by moving the domain.
        if (extentOverflow > 0.0)
        {
            evidence["extentOverflowMm"] = extentOverflow;
            return GateResult::fail("The model extent exceeds the evaluation domain: the measured box ["
                                      + std::to_string(facts.boundsMinMax[0]) + ", "
                                      + std::to_string(facts.boundsMinMax[1]) + ", "
                                      + std::to_string(facts.boundsMinMax[2]) + "]..["
                                      + std::to_string(facts.boundsMinMax[3]) + ", "
                                      + std::to_string(facts.boundsMinMax[4]) + ", "
                                      + std::to_string(facts.boundsMinMax[5])
                                      + "] is larger than the domain on the "
                                      + kAxisNames[extentOverflowAxis] + " axis by "
                                      + std::to_string(extentOverflow)
                                      + " mm, so it is clipped to flat faces. Bounds are world coordinates "
                                      "measured against the origin, not against the box's own center.",
                                    std::move(evidence));
        }
        if (overflow >= 0.0)
        {
            evidence["overflowMm"] = overflow;
            // Name the measured box and the overflowing axis in the message: a bare "reaches the
            // domain" verdict next to an offset bounding box reads as a contradiction, and the
            // agent loops re-deriving the same wrong hypothesis instead of acting on it.
            // The overflowing axis is the one whose farthest coordinate exceeds the domain most.
            return GateResult::fail("Geometry crosses the evaluation-domain boundary: the measured box ["
                                      + std::to_string(facts.boundsMinMax[0]) + ", "
                                      + std::to_string(facts.boundsMinMax[1]) + ", "
                                      + std::to_string(facts.boundsMinMax[2]) + "]..["
                                      + std::to_string(facts.boundsMinMax[3]) + ", "
                                      + std::to_string(facts.boundsMinMax[4]) + ", "
                                      + std::to_string(facts.boundsMinMax[5])
                                      + "] exceeds the domain on the " + kAxisNames[overflowAxis]
                                      + " axis by " + std::to_string(overflow)
                                      + " mm, so it is clipped to flat faces there. Bounds are world "
                                      "coordinates measured against the origin, not against the box's "
                                      "own center.",
                                    std::move(evidence));
        }
        evidence["headroomMm"] = -std::max(overflow, extentOverflow);
        return GateResult::pass(std::move(evidence));
    }

    GateResult checkDimensions(RenderabilityFacts const & facts, ChecklistEntry const & entry)
    {
        if (!facts.boundsNumeric)
        {
            return GateResult::fail("The model bounds could not be measured, so dimensions cannot be proved",
                                    {{"measured", false}});
        }

        nlohmann::json const & spec = entry.specification;
        if (!spec.is_object() || !spec.contains("dimensionsMm") || !spec["dimensionsMm"].is_array())
        {
            return GateResult::fail("A dimensions checklist entry requires a dimensionsMm [x, y, z] specification");
        }

        double nominal[3]{};
        double toleranceMm = kDefaultDimensionsToleranceMm;
        try
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                if (!spec["dimensionsMm"][axis].is_number())
                {
                    return GateResult::fail("dimensionsMm must contain three numbers", {{"measured", false}});
                }
                nominal[axis] = spec["dimensionsMm"][axis].get<double>();
            }
            if (spec.contains("toleranceMm"))
            {
                if (!spec["toleranceMm"].is_number())
                {
                    return GateResult::fail("toleranceMm must be a number", {{"measured", false}});
                }
                toleranceMm = spec["toleranceMm"].get<double>();
            }
        }
        catch (nlohmann::json::exception const &)
        {
            return GateResult::fail("The dimensions specification could not be read", {{"measured", false}});
        }

        bool hasCenter = false;
        double expectedCenter[3]{};
        double centerToleranceMm = toleranceMm;
        if (spec.contains("centerOffsetMm"))
        {
            if (!spec["centerOffsetMm"].is_array() || spec["centerOffsetMm"].size() != 3)
            {
                return GateResult::fail("centerOffsetMm must be an [x, y, z] array");
            }
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                expectedCenter[axis] = spec["centerOffsetMm"][axis].get<double>();
            }
            hasCenter = true;
            if (spec.contains("centerToleranceMm"))
            {
                centerToleranceMm = spec["centerToleranceMm"].get<double>();
            }
        }

        nlohmann::json evidence = {
          {"measured", true},
          {"measuredDimensionsMm",
           {facts.boundsMinMax[3] - facts.boundsMinMax[0],
            facts.boundsMinMax[4] - facts.boundsMinMax[1],
            facts.boundsMinMax[5] - facts.boundsMinMax[2]}},
          {"requiredDimensionsMm", {nominal[0], nominal[1], nominal[2]}},
          {"toleranceMm", toleranceMm}};
        if (std::isfinite(facts.boundsErrorBound))
        {
            evidence["errorBoundMm"] = facts.boundsErrorBound;
        }
        if (hasCenter)
        {
            evidence["measuredCenterMm"] = {(facts.boundsMinMax[0] + facts.boundsMinMax[3]) * 0.5,
                                            (facts.boundsMinMax[1] + facts.boundsMinMax[4]) * 0.5,
                                            (facts.boundsMinMax[2] + facts.boundsMinMax[5]) * 0.5};
            evidence["expectedCenterMm"] = {expectedCenter[0], expectedCenter[1], expectedCenter[2]};
            evidence["centerToleranceMm"] = centerToleranceMm;
        }

        double worstOvershoot = 0.0;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            double const measured = facts.boundsMinMax[axis + 3] - facts.boundsMinMax[axis];
            worstOvershoot = std::max(worstOvershoot, std::abs(measured - nominal[axis]) - toleranceMm);
        }

        // A box that touches the domain edge may be clipped there, so its extent is a lower
        // bound only. But bounds are world coordinates: a model placed on the build plate can
        // cross the origin-centred domain without being clipped at all. Only the span mismatch
        // proves a clip, so the touch is used to explain a failure, never to cause one.
        bool const touchesDomain = std::abs(facts.boundsMinMax[0]) >= kDomainHalfExtentMm
                                   || std::abs(facts.boundsMinMax[1]) >= kDomainHalfExtentMm
                                   || std::abs(facts.boundsMinMax[2]) >= kDomainHalfExtentMm
                                   || std::abs(facts.boundsMinMax[3]) >= kDomainHalfExtentMm
                                   || std::abs(facts.boundsMinMax[4]) >= kDomainHalfExtentMm
                                   || std::abs(facts.boundsMinMax[5]) >= kDomainHalfExtentMm;

        if (worstOvershoot > 0.0)
        {
            std::string message =
              "Measured dimensions deviate from the requirement by more than "
              + std::to_string(toleranceMm) + "mm (probe error margin "
              + (std::isfinite(facts.boundsErrorBound) ? std::to_string(facts.boundsErrorBound)
                                                      : std::string("unknown"))
              + "mm); widen the tolerance to cover the probe error if the design is correct";
            if (touchesDomain)
            {
                // Repeat the measured box in the message: the verdict contradicts an offset
                // get_bounding_box result unless both readings are stated together.
                message +=
                  ". The measured box [" + std::to_string(facts.boundsMinMax[0]) + ", "
                  + std::to_string(facts.boundsMinMax[1]) + ", "
                  + std::to_string(facts.boundsMinMax[2]) + "]..["
                  + std::to_string(facts.boundsMinMax[3]) + ", "
                  + std::to_string(facts.boundsMinMax[4]) + ", "
                  + std::to_string(facts.boundsMinMax[5])
                  + "] touches the evaluation domain of +/-" + std::to_string(kDomainHalfExtentMm)
                  + " mm, so it may be clipped; bounds are world coordinates measured against "
                    "the origin, not against the box's own center";
            }
            return GateResult::fail(std::move(message), std::move(evidence));
        }

        if (hasCenter)
        {
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                double const measuredCenter = (facts.boundsMinMax[axis] + facts.boundsMinMax[axis + 3]) * 0.5;
                double const deviation = std::abs(measuredCenter - expectedCenter[axis]);
                if (deviation > centerToleranceMm)
                {
                    return GateResult::fail(
                      "The model center deviates from centerOffsetMm by " + std::to_string(deviation) +
                      "mm on axis " + std::to_string(axis) + "; bounds probes measure world coordinates, so "
                      "the model must actually be placed there",
                      std::move(evidence));
                }
            }
        }
        return GateResult::pass(std::move(evidence));
    }

    GateResult checkFlatNodeBudget(Document const & document, std::size_t maxNodes)
    {
        auto const assembly = document.getAssembly();
        if (!assembly)
        {
            return GateResult::fail("No active assembly to flatten", {{"measured", false}});
        }

        try
        {
            nodes::GraphFlattener flattener(*assembly);
            std::size_t const expected = flattener.calculateExpectedNodeCount();
            nlohmann::json evidence = {{"expectedNodeCount", expected}, {"maxNodes", maxNodes}};
            if (expected > maxNodes)
            {
                return GateResult::fail("The flattened program needs " + std::to_string(expected) +
                                          " nodes, above the budget of " + std::to_string(maxNodes),
                                        std::move(evidence));
            }
            return GateResult::pass(std::move(evidence));
        }
        catch (std::exception const & ex)
        {
            return GateResult::fail(std::string("The flattened node count could not be measured: ") + ex.what(),
                                    {{"measured", false}});
        }
    }

    GateResult checkGeometryPresence(RenderabilityFacts const & facts)
    {
        if (!facts.boundsNumeric)
        {
            return GateResult::fail("The model bounds could not be measured, so no geometry is proven to exist",
                                    {{"measured", false}});
        }

        nlohmann::json evidence = {
          {"min", {facts.boundsMinMax[0], facts.boundsMinMax[1], facts.boundsMinMax[2]}},
          {"max", {facts.boundsMinMax[3], facts.boundsMinMax[4], facts.boundsMinMax[5]}}};

        double smallestSpan = std::numeric_limits<double>::max();
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            smallestSpan = std::min(smallestSpan, facts.boundsMinMax[axis + 3] - facts.boundsMinMax[axis]);
        }
        evidence["smallestSpanMm"] = smallestSpan;

        if (smallestSpan <= 0.0)
        {
            return GateResult::fail("The model has no measurable interior volume along any axis", std::move(evidence));
        }
        return GateResult::pass(std::move(evidence));
    }

    GateResult checkScopedInterfaces(DesignGraph const & graph,
                                    Configuration const & configuration,
                                    std::string const & scopeNodeId)
    {
        if (scopeNodeId.empty())
        {
            return GateResult::fail("An interface requirement must name the component whose contract it proves");
        }
        auto const * node = graph.findNode(scopeNodeId);
        if (!node)
        {
            return GateResult::fail("Unknown design node '" + scopeNodeId + "' for an interface requirement");
        }
        auto const selected = configuration.selectedVariants.find(scopeNodeId);
        if (selected == configuration.selectedVariants.end())
        {
            return GateResult::fail("Node '" + scopeNodeId + "' has no variant selected in the active configuration",
                                    {{"measured", false}});
        }
        auto const * candidate = graph.findVariant(selected->second);
        if (!candidate)
        {
            return GateResult::fail("Selected variant '" + selected->second + "' does not exist");
        }
        if (candidate->interfaces.empty())
        {
            return GateResult::fail("Variant '" + candidate->id + "' declares no interfaces, so nothing is compatible",
                                    {{"variantId", candidate->id}});
        }

        std::vector<Interface> reference;
        for (auto const & [nodeId, variantId] : configuration.selectedVariants)
        {
            if (nodeId == scopeNodeId)
            {
                continue;
            }
            if (auto const * other = graph.findVariant(variantId))
            {
                reference.insert(reference.end(), other->interfaces.begin(), other->interfaces.end());
            }
        }

        nlohmann::json evidence = {{"variantId", candidate->id}, {"checkedAgainst", reference.size()}};
        auto problems = checkInterfacesAgainstConfiguration(candidate->interfaces, reference);
        for (auto const & problem : problems)
        {
            if (!evidence.contains("mismatches"))
            {
                evidence["mismatches"] = nlohmann::json::array();
            }
            evidence["mismatches"].push_back(problem.describe());
        }

        // The parent's reserved envelope is the containment half of the contract: a child may not
        // stick out of the space its parent allocated for it.
        if (auto const * parent = graph.findParentNode(scopeNodeId))
        {
            auto const parentSelection = configuration.selectedVariants.find(parent->id);
            if (parentSelection != configuration.selectedVariants.end())
            {
                if (auto const * parentVariant = graph.findVariant(parentSelection->second))
                {
                    auto containment = checkEnvelopeContainmentBetween(parentVariant->interfaces, candidate->interfaces);
                    if (!containment.compatible)
                    {
                        evidence["containment"] = containment.describe();
                    }
                }
            }
        }

        if (!problems.empty() || evidence.contains("containment"))
        {
            return GateResult::fail("Interfaces of '" + candidate->id + "' do not satisfy the active configuration",
                                    std::move(evidence));
        }
        return GateResult::pass(std::move(evidence));
    }

    namespace
    {
        std::string joinWarnings(std::vector<std::string> const & warnings)
        {
            std::string text;
            for (auto const & warning : warnings)
            {
                if (!text.empty())
                {
                    text += "; ";
                }
                text += warning;
            }
            return text;
        }

        /// @brief Runs the manufacturing analysis of a live document as a gate
        GateResult checkManufacturing(Document & document,
                                      DesignGraph const & graph,
                                      design::ManufacturingRuleCatalog const * ruleCatalogue)
        {
            // The gate has to judge against the same rule set the graph selected, otherwise a
            // design with no constraints would still be blocked by the legacy default limits.
            auto const ruleSet = design::ManufacturingValidator::resolveRuleSet(graph, ruleCatalogue);
            auto const report =
              design::ManufacturingValidator::analyzeDocument(document, graph, ruleSet.limits, &ruleSet);
            nlohmann::json evidence = report.toJson();
            if (!report.warnings.empty())
            {
                return GateResult::fail("Manufacturing analysis reported: " + joinWarnings(report.warnings),
                                        std::move(evidence));
            }
            return GateResult::pass(std::move(evidence));
        }

        [[nodiscard]] bool tryParsePlaneIntersectionSpec(ChecklistEntry const & entry,
                                                         compute::PlaneIntersectionSpec & outSpec,
                                                         GateResult & outError)
        {
            auto const & specification = entry.specification;
            if (!specification.is_object())
            {
                outError = GateResult::fail("Plane-intersection checklist entry has no valid plane specification",
                                            {{"measured", false}});
                return false;
            }
            auto const planeIt = specification.find("plane");
            if (planeIt == specification.end() || !planeIt->is_object())
            {
                outError = GateResult::fail("Plane-intersection checklist entry has no valid plane specification",
                                            {{"measured", false}});
                return false;
            }

            try
            {
                auto const & plane = *planeIt;
                outSpec.preset = plane.value("preset", std::string{});
                if (plane.contains("offsetMm"))
                {
                    outSpec.offsetMm = plane.at("offsetMm").get<float>();
                }
                if (plane.contains("originMm"))
                {
                    outSpec.originMm = plane.at("originMm").get<std::array<float, 3>>();
                }
                if (plane.contains("normal"))
                {
                    outSpec.normal = plane.at("normal").get<std::array<float, 3>>();
                }
                outSpec.width = static_cast<std::uint32_t>(plane.value("width", 256));
                outSpec.height = static_cast<std::uint32_t>(plane.value("height", 256));
                outSpec.spanMm = plane.value("spanMm", 0.0f);
                return true;
            }
            catch (std::exception const & ex)
            {
                outError = GateResult::fail(
                  std::string("Invalid plane-intersection specification: ") + ex.what(),
                  {{"measured", false}});
                return false;
            }
        }

        [[nodiscard]] bool tryBoundsFromFacts(RenderabilityFacts const & facts,
                                              compute::RenderBounds & outBounds)
        {
            if (!facts.boundsNumeric)
            {
                return false;
            }
            outBounds = compute::RenderBounds{
              .min = {static_cast<float>(facts.boundsMinMax[0]),
                      static_cast<float>(facts.boundsMinMax[1]),
                      static_cast<float>(facts.boundsMinMax[2])},
              .max = {static_cast<float>(facts.boundsMinMax[3]),
                      static_cast<float>(facts.boundsMinMax[4]),
                      static_cast<float>(facts.boundsMinMax[5])}};
            return outBounds.isValid();
        }

        [[nodiscard]] GateResult evaluatePlaneIntersectionSamples(
          ChecklistEntry const & entry,
          compute::ResolvedPlaneIntersection const & resolved,
          std::vector<float> const & samples,
          std::uint32_t sampleWidth,
          std::uint32_t sampleHeight)
        {
            if (samples.size() != static_cast<std::size_t>(sampleWidth) * sampleHeight
                || !std::all_of(samples.begin(), samples.end(),
                                [](float value) { return std::isfinite(value); }))
            {
                return GateResult::fail("Plane-intersection SDF samples were incomplete or non-finite",
                                        {{"measured", false}});
            }

            auto const metrics = compute::computePlaneIntersectionMetrics(
              samples, sampleWidth, sampleHeight, resolved.widthMm, resolved.heightMm);
            if (!metrics.available)
            {
                return GateResult::fail("Plane-intersection metrics could not be calculated",
                                        {{"measured", false}});
            }

            auto const & specification = entry.specification;
            nlohmann::json criteria = nlohmann::json::object();
            std::vector<std::string> failedCriteria;
            bool hasCriteria = false;
            auto checkThreshold = [&](char const * thresholdName, double measured, bool minimum)
            {
                auto const threshold = specification.find(thresholdName);
                if (threshold == specification.end())
                {
                    return;
                }
                if (!threshold->is_number() || !std::isfinite(threshold->get<double>())
                    || threshold->get<double>() < 0.0)
                {
                    throw std::invalid_argument(std::string(thresholdName)
                                                + " must be a non-negative finite number");
                }
                hasCriteria = true;
                double const expected = threshold->get<double>();
                bool const passed = minimum ? measured >= expected : measured <= expected;
                criteria[thresholdName] = {{"expected", expected},
                                           {"measured", measured},
                                           {"passed", passed}};
                if (!passed)
                {
                    failedCriteria.emplace_back(thresholdName);
                }
            };
            checkThreshold("minFilledAreaMm2", metrics.filledAreaMm2, true);
            checkThreshold("maxFilledAreaMm2", metrics.filledAreaMm2, false);
            checkThreshold("minContourLengthMm", metrics.contourLengthMm, true);
            checkThreshold("maxContourLengthMm", metrics.contourLengthMm, false);
            checkThreshold("minPerimeterToAreaRatio", metrics.perimeterToAreaRatio, true);
            checkThreshold("maxPerimeterToAreaRatio", metrics.perimeterToAreaRatio, false);
            if (!hasCriteria)
            {
                return GateResult::fail("Plane-intersection checklist entry has no measurable thresholds",
                                        {{"measured", false}});
            }

            nlohmann::json evidence = {{"measured", true},
                                       {"plane", resolved.toMetadataJson()},
                                       {"metrics", metrics.toJson()},
                                       {"criteria", std::move(criteria)}};
            if (!failedCriteria.empty())
            {
                return GateResult::fail(
                  "Plane-intersection measurements did not satisfy: " + joinWarnings(failedCriteria),
                  std::move(evidence));
            }
            return GateResult::pass(std::move(evidence));
        }

        GateResult checkPlaneIntersection(Document & document,
                                          ChecklistEntry const & entry,
                                          RenderabilityFacts const & facts)
        {
            compute::PlaneIntersectionSpec planeSpec;
            GateResult specError;
            if (!tryParsePlaneIntersectionSpec(entry, planeSpec, specError))
            {
                return specError;
            }

            compute::RenderBounds renderBounds{};
            bool haveBounds = tryBoundsFromFacts(facts, renderBounds);
            if (!haveBounds)
            {
                try
                {
                    auto const probed = document.computeModelBoundsBlocking();
                    auto const bbox = document.computeBoundingBox();
                    renderBounds = compute::resolveCaptureBounds(
                      probed.value_or(compute::BoundsResult{}),
                      compute::RenderBounds{.min = {bbox.min.x, bbox.min.y, bbox.min.z},
                                            .max = {bbox.max.x, bbox.max.y, bbox.max.z}});
                    haveBounds = renderBounds.isValid();
                }
                catch (std::exception const & ex)
                {
                    return GateResult::fail(
                      std::string("Plane-intersection model bounds could not be measured: ") + ex.what(),
                      {{"measured", false}});
                }
            }
            if (!haveBounds)
            {
                return GateResult::fail("Plane-intersection measurement requires measurable model bounds",
                                        {{"measured", false}});
            }

            try
            {
                auto const resolved = compute::resolvePlaneIntersection(planeSpec, renderBounds);
                std::uint32_t const sampleWidth = std::min(resolved.width, 256u);
                std::uint32_t const sampleHeight = std::min(resolved.height, 256u);
                auto const samples = document.sampleSdfPlane(resolved, sampleWidth, sampleHeight);
                return evaluatePlaneIntersectionSamples(
                  entry, resolved, samples, sampleWidth, sampleHeight);
            }
            catch (std::exception const & ex)
            {
                return GateResult::fail(std::string("Plane-intersection analysis failed: ") + ex.what(),
                                        {{"measured", false}});
            }
        }
    } // namespace

    GateResult evaluateGate(ChecklistKind kind, GateContext const & context)
    {
        switch (kind)
        {
          case ChecklistKind::Renderability:
              if (context.facts.isRenderable())
              {
                  return GateResult::pass({{"buildItemCount", context.facts.buildItemCount},
                                           {"levelSetCount", context.facts.levelSetCount},
                                           {"rootFunctionId", context.facts.rootFunctionId}});
              }
              return GateResult::fail(context.facts.blockersAsText(), {{"blockers", context.facts.blockersAsText()}});

          case ChecklistKind::DomainBounds:
          {
              double const halfExtent = context.domainHalfExtentMm > 0.0
                                          ? context.domainHalfExtentMm
                                          : kDomainHalfExtentMm;
              return checkDomainBounds(context.facts,
                                       {-halfExtent, -halfExtent, -halfExtent},
                                       {halfExtent, halfExtent, halfExtent});
          }

          case ChecklistKind::Dimensions:
              // evaluateGate has no checklist entry to read a specification from; the
              // entry-aware path in buildChecklistGateEvaluator handles dimensions entries.
              return GateResult::fail(
                "Dimensions checklist entries require their dimensionsMm specification",
                {{"measured", false}});

          case ChecklistKind::Geometry:
          {
              auto res = checkGeometryPresence(context.facts);
              if (!res.passed)
              {
                  return res;
              }
              if (context.document == nullptr || context.graph == nullptr)
              {
                  return GateResult::fail("Geometry metrics require a document and design graph",
                                          {{"measured", false}});
              }
              // This gate proves that solid volume exists, so it must measure it even for a rule
              // set that skips the printability analysis entirely.
              auto const measuringRuleSet = ruleSetFromLimits(PrintabilityLimits{});
              auto const report =
                ManufacturingValidator::analyzeDocument(*context.document, *context.graph, {}, &measuringRuleSet);
              if (!report.hasMeshMetrics && !report.hasSdfPlaneMetrics)
              {
                  return GateResult::fail(
                    "Geometry has neither mesh metrics nor valid SDF plane metrics",
                    {{"measured", false},
                     {"hasMeshMetrics", false},
                     {"hasSdfPlaneMetrics", false},
                     {"warnings", report.warnings}});
              }
              if (report.hasMeshMetrics)
              {
                  res.evidence["metricSource"] = "mesh";
                  res.evidence["triangleCount"] = report.triangleCount;
              }
              else
              {
                  if (report.volumeMm3 <= 0.0)
                  {
                      return GateResult::fail(
                        "SDF plane metrics did not prove positive solid volume",
                        {{"measured", true},
                         {"metricSource", "sdf_planes"},
                         {"volumeMm3", report.volumeMm3},
                         {"sliceCount", report.sliceCount}});
                  }
                  res.evidence["metricSource"] = "sdf_planes";
                  res.evidence["sliceCount"] = report.sliceCount;
              }
              res.evidence["volumeMm3"] = report.volumeMm3;
              return res;
          }

          case ChecklistKind::PlaneIntersection:
              return GateResult::fail(
                "Plane-intersection checklist entries require their sampling specification",
                {{"measured", false}});

          case ChecklistKind::FlatNodeBudget:
              return context.document != nullptr ? checkFlatNodeBudget(*context.document, context.maxFlatNodes)
                                                 : GateResult::fail("No document to flatten", {{"measured", false}});

          case ChecklistKind::Manufacturing:
              return context.document != nullptr && context.graph != nullptr
                       ? checkManufacturing(*context.document, *context.graph, context.ruleCatalogue)
                       : GateResult::fail("No document to analyse for manufacturability", {{"measured", false}});

          case ChecklistKind::Interface:
              return context.graph != nullptr && context.configuration != nullptr
                       ? checkScopedInterfaces(*context.graph, *context.configuration, "")
                       : GateResult::fail("No active configuration to check interfaces against", {{"measured", false}});

          case ChecklistKind::Visual:
              return GateResult::fail("Visual checklist entries require an active vision judge",
                                      {{"measured", false}});

          case ChecklistKind::Manual:
          case ChecklistKind::User:
              break;
        }
        return GateResult::fail(std::string("Checklist kind ") + toString(kind) + " is not gate checked");
    }

    TodoStore::GateEvaluator buildChecklistGateEvaluator(
      DesignGraph const & graph,
      Configuration const & configuration,
      Document * document,
      RenderabilityFacts const & facts,
      std::size_t maxFlatNodes,
      std::function<GateResult(ChecklistEntry const &)> visualEvaluator,
      std::function<GateResult(ChecklistEntry const &)> planeIntersectionEvaluator,
      design::ManufacturingRuleCatalog const * ruleCatalogue,
      double domainHalfExtentMm)
    {
        // The caller measured the facts once; every entry reuses them instead of probing the scene again.
        return [&graph,
                &configuration,
                document,
                maxFlatNodes,
                facts,
                visualEvaluator,
                planeIntersectionEvaluator,
                ruleCatalogue,
                domainHalfExtentMm](ChecklistEntry const & entry) {
            if (entry.kind == ChecklistKind::Visual && visualEvaluator)
            {
                GateResult const result = visualEvaluator(entry);
                return TodoStore::GateVerdict{
                  result.passed, result.message, std::move(result.evidence)};
            }
            GateContext context{facts,
                                document,
                                &graph,
                                &configuration,
                                maxFlatNodes,
                                ruleCatalogue,
                                domainHalfExtentMm};
            GateResult result = GateResult::fail("Checklist entry was not evaluated");
            if (entry.kind == ChecklistKind::Interface)
            {
                result = checkScopedInterfaces(graph, configuration, entry.scopeNodeId);
            }
            else if (entry.kind == ChecklistKind::DomainBounds)
            {
                // Measure against the domain the design's interfaces actually declare (or the one
                // the caller previewed over), so the verdict cannot contradict the model's own
                // bounding box and trap the agent in an observation loop.
                double const halfExtent = domainHalfExtentMm > 0.0
                                            ? domainHalfExtentMm
                                            : designDomainHalfExtent(graph);
                result = checkDomainBounds(facts,
                                           {-halfExtent, -halfExtent, -halfExtent},
                                           {halfExtent, halfExtent, halfExtent});
            }
            else if (entry.kind == ChecklistKind::Dimensions)
            {
                result = checkDimensions(facts, entry);
            }
            else if (entry.kind == ChecklistKind::PlaneIntersection)
            {
                if (planeIntersectionEvaluator)
                {
                    result = planeIntersectionEvaluator(entry);
                }
                else
                {
                    result = document != nullptr
                               ? checkPlaneIntersection(*document, entry, facts)
                               : GateResult::fail("No document to sample for plane-intersection validation",
                                                  {{"measured", false}});
                }
            }
            else
            {
                result = evaluateGate(entry.kind, context);
            }
            return TodoStore::GateVerdict{result.passed, result.message, std::move(result.evidence)};
        };
    }

#if defined(GLADIUS_ENABLE_WEBGPU)
    compute::AsyncTask<GateResult> checkPlaneIntersectionAsync(
      Document & document,
      ChecklistEntry const & entry,
      RenderabilityFacts const & facts)
    {
        compute::PlaneIntersectionSpec planeSpec;
        GateResult specError;
        if (!tryParsePlaneIntersectionSpec(entry, planeSpec, specError))
        {
            co_return specError;
        }

        compute::RenderBounds renderBounds{};
        bool haveBounds = tryBoundsFromFacts(facts, renderBounds);
        if (!haveBounds)
        {
            try
            {
                auto const probed = co_await document.computeModelBoundsAsync();
                auto const bbox = document.computeBoundingBox();
                renderBounds = compute::resolveCaptureBounds(
                  probed.value_or(compute::BoundsResult{}),
                  compute::RenderBounds{.min = {bbox.min.x, bbox.min.y, bbox.min.z},
                                        .max = {bbox.max.x, bbox.max.y, bbox.max.z}});
                haveBounds = renderBounds.isValid();
            }
            catch (std::exception const & ex)
            {
                co_return GateResult::fail(
                  std::string("Plane-intersection model bounds could not be measured: ") + ex.what(),
                  {{"measured", false}});
            }
        }
        if (!haveBounds)
        {
            co_return GateResult::fail("Plane-intersection measurement requires measurable model bounds",
                                       {{"measured", false}});
        }

        try
        {
            auto const resolved = compute::resolvePlaneIntersection(planeSpec, renderBounds);
            std::uint32_t const sampleWidth = std::min(resolved.width, 256u);
            std::uint32_t const sampleHeight = std::min(resolved.height, 256u);
            auto const samples = co_await document.sampleSdfPlaneAsync(
              resolved, sampleWidth, sampleHeight);
            co_return evaluatePlaneIntersectionSamples(
              entry, resolved, samples, sampleWidth, sampleHeight);
        }
        catch (std::exception const & ex)
        {
            co_return GateResult::fail(std::string("Plane-intersection analysis failed: ") + ex.what(),
                                       {{"measured", false}});
        }
    }
#endif
} // namespace gladius::design

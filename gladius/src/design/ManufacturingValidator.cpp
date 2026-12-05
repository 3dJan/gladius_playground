#include "ManufacturingValidator.h"

#include "../Document.h"
#include "../nodes/Validator.h"
#include "DesignCatalogue.h"
#include "PowderMetrics.h"
#include "Renderability.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace gladius::design
{
    namespace
    {
        constexpr double kPi = 3.14159265358979323846;

        [[nodiscard]] std::array<double, 3> sub(std::array<double, 3> const & a,
                                                std::array<double, 3> const & b) noexcept
        {
            return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
        }

        [[nodiscard]] std::array<double, 3> cross(std::array<double, 3> const & a,
                                                  std::array<double, 3> const & b) noexcept
        {
            return {a[1] * b[2] - a[2] * b[1],
                    a[2] * b[0] - a[0] * b[2],
                    a[0] * b[1] - a[1] * b[0]};
        }

        [[nodiscard]] double dot(std::array<double, 3> const & a,
                                 std::array<double, 3> const & b) noexcept
        {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        [[nodiscard]] double length(std::array<double, 3> const & v) noexcept
        {
            return std::sqrt(dot(v, v));
        }

        [[nodiscard]] std::array<double, 3> normalize(std::array<double, 3> const & v) noexcept
        {
            double const len = length(v);
            if (len <= 1e-12)
            {
                return {0.0, 0.0, 0.0};
            }
            return {v[0] / len, v[1] / len, v[2] / len};
        }

        /// @brief Möller–Trumbore ray-triangle intersection returning positive hit distance if hit
        [[nodiscard]] bool intersectRayTriangle(std::array<double, 3> const & origin,
                                                std::array<double, 3> const & dir,
                                                MeshTriangle const & tri,
                                                double & tOut) noexcept
        {
            constexpr double kEps = 1e-7;
            auto const edge1 = sub(tri.vertices[1], tri.vertices[0]);
            auto const edge2 = sub(tri.vertices[2], tri.vertices[0]);
            auto const h = cross(dir, edge2);
            double const a = dot(edge1, h);
            if (a > -kEps && a < kEps)
            {
                return false;
            }
            double const f = 1.0 / a;
            auto const s = sub(origin, tri.vertices[0]);
            double const u = f * dot(s, h);
            if (u < 0.0 || u > 1.0)
            {
                return false;
            }
            auto const q = cross(s, edge1);
            double const v = f * dot(dir, q);
            if (v < 0.0 || u + v > 1.0)
            {
                return false;
            }
            double const t = f * dot(edge2, q);
            if (t > 1e-4)
            {
                tOut = t;
                return true;
            }
            return false;
        }

        void evaluateMeshMetrics(std::vector<MeshTriangle> const & triangles,
                                 ManufacturingRuleSet const & ruleSet,
                                 ManufacturingReport & report)
        {
            report.triangleCount = triangles.size();
            if (triangles.empty())
            {
                return;
            }

            report.hasMeshMetrics = true;
            std::array<double, 3> bMin{
              std::numeric_limits<double>::max(),
              std::numeric_limits<double>::max(),
              std::numeric_limits<double>::max()};
            std::array<double, 3> bMax{
              std::numeric_limits<double>::lowest(),
              std::numeric_limits<double>::lowest(),
              std::numeric_limits<double>::lowest()};

            double signedVolume6 = 0.0;
            double totalArea = 0.0;

            for (auto const & tri : triangles)
            {
                for (auto const & v : tri.vertices)
                {
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        bMin[axis] = std::min(bMin[axis], v[axis]);
                        bMax[axis] = std::max(bMax[axis], v[axis]);
                    }
                }
                auto const e1 = sub(tri.vertices[1], tri.vertices[0]);
                auto const e2 = sub(tri.vertices[2], tri.vertices[0]);
                totalArea += 0.5 * length(cross(e1, e2));
                signedVolume6 += dot(tri.vertices[0], cross(tri.vertices[1], tri.vertices[2]));
            }

            if (!report.hasBounds)
            {
                report.hasBounds = true;
                report.boundingBoxMin = bMin;
                report.boundingBoxMax = bMax;
                report.dimensionsMm = {bMax[0] - bMin[0], bMax[1] - bMin[1], bMax[2] - bMin[2]};
                report.withinBuildVolume = report.dimensionsMm[0] <= ruleSet.limits.maxBuildVolumeMm[0]
                                           && report.dimensionsMm[1] <= ruleSet.limits.maxBuildVolumeMm[1]
                                           && report.dimensionsMm[2] <= ruleSet.limits.maxBuildVolumeMm[2];
            }

            report.surfaceAreaMm2 = totalArea;
            report.volumeMm3 = std::abs(signedVolume6) / 6.0;

            double const overhangCosThreshold =
              -std::cos((90.0 - ruleSet.limits.maxOverhangAngleDeg) * kPi / 180.0);
            double const bedZ = report.boundingBoxMin[2] + ruleSet.limits.bedZ_ToleranceMm;

            double overhangArea = 0.0;
            std::array<double, 3> bridgeMin{
              std::numeric_limits<double>::max(),
              std::numeric_limits<double>::max(),
              0.0};
            std::array<double, 3> bridgeMax{
              std::numeric_limits<double>::lowest(),
              std::numeric_limits<double>::lowest(),
              0.0};
            bool hasBridgeFaces = false;

            for (auto const & tri : triangles)
            {
                auto const e1 = sub(tri.vertices[1], tri.vertices[0]);
                auto const e2 = sub(tri.vertices[2], tri.vertices[0]);
                auto const rawNormal = cross(e1, e2);
                double const area = 0.5 * length(rawNormal);
                if (area <= 1e-12)
                {
                    continue;
                }
                auto const n = normalize(length(tri.normal) > 1e-9 ? tri.normal : rawNormal);
                double const centroidZ =
                  (tri.vertices[0][2] + tri.vertices[1][2] + tri.vertices[2][2]) / 3.0;

                if (centroidZ > bedZ && n[2] < overhangCosThreshold)
                {
                    overhangArea += area;
                }
                if (centroidZ > bedZ && n[2] < -0.85)
                {
                    hasBridgeFaces = true;
                    for (auto const & v : tri.vertices)
                    {
                        bridgeMin[0] = std::min(bridgeMin[0], v[0]);
                        bridgeMin[1] = std::min(bridgeMin[1], v[1]);
                        bridgeMax[0] = std::max(bridgeMax[0], v[0]);
                        bridgeMax[1] = std::max(bridgeMax[1], v[1]);
                    }
                }
            }

            report.unsupportedOverhangAreaMm2 = overhangArea;
            report.overhangRatio = totalArea > 1e-9 ? (overhangArea / totalArea) : 0.0;
            if (hasBridgeFaces)
            {
                double const dx = bridgeMax[0] - bridgeMin[0];
                double const dy = bridgeMax[1] - bridgeMin[1];
                report.maxBridgeLengthMm = std::min(dx, dy);
            }

            // Sample up to 512 evenly-spaced triangles to compute deterministic minimum wall thickness.
            std::size_t const step = std::max<std::size_t>(1, triangles.size() / 512);
            double minThickness = std::numeric_limits<double>::max();
            for (std::size_t i = 0; i < triangles.size(); i += step)
            {
                auto const & src = triangles[i];
                auto const e1 = sub(src.vertices[1], src.vertices[0]);
                auto const e2 = sub(src.vertices[2], src.vertices[0]);
                auto const rawNormal = cross(e1, e2);
                auto const n = normalize(length(src.normal) > 1e-9 ? src.normal : rawNormal);
                if (length(n) <= 1e-9)
                {
                    continue;
                }
                std::array<double, 3> const centroid{
                  (src.vertices[0][0] + src.vertices[1][0] + src.vertices[2][0]) / 3.0,
                  (src.vertices[0][1] + src.vertices[1][1] + src.vertices[2][1]) / 3.0,
                  (src.vertices[0][2] + src.vertices[1][2] + src.vertices[2][2]) / 3.0};
                std::array<double, 3> const inwardDir{-n[0], -n[1], -n[2]};

                double closestHit = std::numeric_limits<double>::max();
                for (std::size_t j = 0; j < triangles.size(); ++j)
                {
                    if (i == j)
                    {
                        continue;
                    }
                    double t = 0.0;
                    if (intersectRayTriangle(centroid, inwardDir, triangles[j], t))
                    {
                        closestHit = std::min(closestHit, t);
                    }
                }
                if (closestHit < std::numeric_limits<double>::max())
                {
                    minThickness = std::min(minThickness, closestHit);
                }
            }
            if (minThickness < std::numeric_limits<double>::max())
            {
                report.minWallThicknessMm = minThickness;
            }

            applyFindingsToReport(report, evaluateRules(report, ruleSet));
        }

        void evaluateSdfSlices(std::vector<slicer::SdfGrid> const & slices,
                               std::vector<float> const & sliceHeightsMm,
                               std::array<double, 3> const & boundsMin,
                               std::array<double, 3> const & boundsMax,
                               ManufacturingRuleSet const & ruleSet,
                               ManufacturingReport & report)
        {
            if (slices.empty() || slices.size() != sliceHeightsMm.size())
            {
                report.warnings.push_back("SDF plane-intersection metrics unavailable: no complete slice stack");
                return;
            }

            for (std::size_t axis = 0; axis < 3u; ++axis)
            {
                if (!std::isfinite(boundsMin[axis]) || !std::isfinite(boundsMax[axis])
                    || boundsMin[axis] >= boundsMax[axis])
                {
                    report.warnings.push_back("SDF plane-intersection metrics unavailable: invalid model bounds");
                    return;
                }
            }
            for (std::size_t i = 0; i < slices.size(); ++i)
            {
                auto const & grid = slices[i];
                if (grid.width < 3u || grid.height < 3u
                    || grid.values.size() != static_cast<std::size_t>(grid.width) * grid.height
                    || !std::isfinite(grid.cellSizeX()) || !std::isfinite(grid.cellSizeY())
                    || grid.cellSizeX() <= 0.0f || grid.cellSizeY() <= 0.0f
                    || !std::all_of(grid.values.begin(), grid.values.end(),
                                    [](float value) { return std::isfinite(value); }))
                {
                    report.warnings.push_back("SDF plane-intersection metrics unavailable: invalid or non-finite slice");
                    return;
                }
                if (!std::isfinite(sliceHeightsMm[i])
                    || (i > 0u && sliceHeightsMm[i] <= sliceHeightsMm[i - 1u]))
                {
                    report.warnings.push_back(
                      "SDF plane-intersection metrics unavailable: slice heights must be finite and increasing");
                    return;
                }
            }

            if (!report.hasBounds)
            {
                report.hasBounds = true;
                report.boundingBoxMin = boundsMin;
                report.boundingBoxMax = boundsMax;
                report.dimensionsMm = {
                  boundsMax[0] - boundsMin[0], boundsMax[1] - boundsMin[1], boundsMax[2] - boundsMin[2]};
                report.withinBuildVolume = report.dimensionsMm[0] <= ruleSet.limits.maxBuildVolumeMm[0]
                                           && report.dimensionsMm[1] <= ruleSet.limits.maxBuildVolumeMm[1]
                                           && report.dimensionsMm[2] <= ruleSet.limits.maxBuildVolumeMm[2];
            }

            report.hasSdfPlaneMetrics = true;
            report.sliceCount = slices.size();

            double totalVolume = 0.0;
            double totalSurfaceArea = 0.0;
            double minWallThickness = std::numeric_limits<double>::max();
            double minClearance = std::numeric_limits<double>::max();
            double totalUnsupportedArea = 0.0;
            double totalBottomFacingArea = 0.0;
            double maxBridgeSpan = 0.0;

            double const bedZ = boundsMin[2] + ruleSet.limits.bedZ_ToleranceMm;
            double const tanOverhang = std::tan(ruleSet.limits.maxOverhangAngleDeg * kPi / 180.0);

            for (std::size_t si = 0; si < slices.size(); ++si)
            {
                auto const & grid = slices[si];
                if (grid.width < 3 || grid.height < 3 ||
                    grid.values.size() != static_cast<std::size_t>(grid.width) * grid.height)
                {
                    continue;
                }

                double const dx = std::abs(static_cast<double>(grid.cellSizeX()));
                double const dy = std::abs(static_cast<double>(grid.cellSizeY()));
                double const cellArea = dx * dy;
                double const dz = (si + 1 < sliceHeightsMm.size())
                                    ? std::abs(static_cast<double>(sliceHeightsMm[si + 1] - sliceHeightsMm[si]))
                                    : (si > 0 ? std::abs(static_cast<double>(sliceHeightsMm[si] - sliceHeightsMm[si - 1]))
                                              : 1.0);

                auto at = [&](int x, int y) -> float {
                    return grid.values[static_cast<std::size_t>(y) * grid.width + static_cast<std::size_t>(x)];
                };

                std::size_t insideCount = 0u;
                std::size_t boundaryEdges = 0u;

                for (int y = 1; y + 1 < grid.height; ++y)
                {
                    for (int x = 1; x + 1 < grid.width; ++x)
                    {
                        float const d = at(x, y);
                        bool const inside = d < 0.0f;
                        if (inside)
                        {
                            ++insideCount;
                            float const absD = -d;
                            bool const isLocalMax2D =
                              absD >= -at(x - 1, y) && absD >= -at(x + 1, y) &&
                              absD >= -at(x, y - 1) && absD >= -at(x, y + 1);
                            bool const strictPeakX =
                              (-at(x - 1, y) < absD && -at(x + 1, y) < absD) ||
                              (x >= 2 && -at(x - 1, y) == absD && -at(x - 2, y) < absD &&
                               -at(x + 1, y) < absD);
                            bool const strictPeakY =
                              (-at(x, y - 1) < absD && -at(x, y + 1) < absD) ||
                              (y >= 2 && -at(x, y - 1) == absD && -at(x, y - 2) < absD &&
                               -at(x, y + 1) < absD);
                            if (isLocalMax2D && (strictPeakX || strictPeakY) &&
                                static_cast<double>(absD) >= 0.45 * std::min(dx, dy))
                            {
                                double const slopeX =
                                  std::max(std::abs(static_cast<double>(at(x + 1, y) - d)),
                                           std::abs(static_cast<double>(at(x - 1, y) - d))) /
                                  std::max(dx, 1e-6);
                                double const slopeY =
                                  std::max(std::abs(static_cast<double>(at(x, y + 1) - d)),
                                           std::abs(static_cast<double>(at(x, y - 1) - d))) /
                                  std::max(dy, 1e-6);
                                double const maxSlope = std::max(slopeX, slopeY);
                                if (maxSlope >= 0.25)
                                {
                                    double const normSlope = std::clamp(maxSlope, 0.5, 2.0);
                                    minWallThickness =
                                      std::min(minWallThickness, (2.0 * static_cast<double>(absD)) / normSlope);
                                }
                            }
                        }
                        else if (d > 0.0f)
                        {
                            bool const valleyX =
                              d <= at(x - 1, y) && d <= at(x + 1, y) &&
                              (at(x - 1, y) > d || at(x + 1, y) > d);
                            bool const valleyY =
                              d <= at(x, y - 1) && d <= at(x, y + 1) &&
                              (at(x, y - 1) > d || at(x, y + 1) > d);
                            if ((valleyX || valleyY) && static_cast<double>(d) > 0.25 * std::min(dx, dy))
                            {
                                minClearance = std::min(minClearance, 2.0 * static_cast<double>(d));
                            }
                        }

                        if ((at(x + 1, y) < 0.0f) != inside)
                        {
                            ++boundaryEdges;
                        }
                        if ((at(x, y + 1) < 0.0f) != inside)
                        {
                            ++boundaryEdges;
                        }
                    }
                }

                totalVolume += static_cast<double>(insideCount) * cellArea * dz;
                totalSurfaceArea += static_cast<double>(boundaryEdges) * 0.5 * (dx + dy) * dz;

                if (si > 0 && static_cast<double>(sliceHeightsMm[si]) > bedZ)
                {
                    auto const & below = slices[si - 1];
                    if (below.width == grid.width && below.height == grid.height &&
                        below.values.size() == grid.values.size())
                    {
                        double const prevDz =
                          std::abs(static_cast<double>(sliceHeightsMm[si] - sliceHeightsMm[si - 1]));
                        double const supportRadius = prevDz * tanOverhang;
                        int const radX = std::max(0, static_cast<int>(std::ceil(supportRadius / std::max(dx, 1e-6))));
                        int const radY = std::max(0, static_cast<int>(std::ceil(supportRadius / std::max(dy, 1e-6))));

                        double minUnsupX = std::numeric_limits<double>::max();
                        double maxUnsupX = std::numeric_limits<double>::lowest();
                        double minUnsupY = std::numeric_limits<double>::max();
                        double maxUnsupY = std::numeric_limits<double>::lowest();
                        bool anyUnsupported = false;

                        for (int y = 0; y < grid.height; ++y)
                        {
                            for (int x = 0; x < grid.width; ++x)
                            {
                                if (at(x, y) >= 0.0f)
                                {
                                    continue;
                                }
                                auto const idx = static_cast<std::size_t>(y) * grid.width + static_cast<std::size_t>(x);
                                if (below.values[idx] < 0.0f)
                                {
                                    continue;
                                }
                                totalBottomFacingArea += cellArea;
                                bool supported = false;
                                for (int oy = -radY; oy <= radY && !supported; ++oy)
                                {
                                    int const ny = y + oy;
                                    if (ny < 0 || ny >= below.height)
                                    {
                                        continue;
                                    }
                                    for (int ox = -radX; ox <= radX; ++ox)
                                    {
                                        int const nx = x + ox;
                                        if (nx < 0 || nx >= below.width)
                                        {
                                            continue;
                                        }
                                        double const dist = std::hypot(ox * dx, oy * dy);
                                        if (dist <= supportRadius + 0.5 * std::max(dx, dy) &&
                                            below.values[static_cast<std::size_t>(ny) * below.width +
                                                         static_cast<std::size_t>(nx)] < 0.0f)
                                        {
                                            supported = true;
                                            break;
                                        }
                                    }
                                }
                                if (!supported)
                                {
                                    totalUnsupportedArea += cellArea;
                                    anyUnsupported = true;
                                    double const wx = static_cast<double>(grid.clippingArea.x) + x * dx;
                                    double const wy = static_cast<double>(grid.clippingArea.y) + y * dy;
                                    minUnsupX = std::min(minUnsupX, wx);
                                    maxUnsupX = std::max(maxUnsupX, wx);
                                    minUnsupY = std::min(minUnsupY, wy);
                                    maxUnsupY = std::max(maxUnsupY, wy);
                                }
                            }
                        }
                        if (anyUnsupported)
                        {
                            double const span = std::hypot(maxUnsupX - minUnsupX, maxUnsupY - minUnsupY);
                            maxBridgeSpan = std::max(maxBridgeSpan, span);
                        }
                    }
                }
            }

            report.volumeMm3 = totalVolume;
            report.surfaceAreaMm2 = totalSurfaceArea;
            if (minWallThickness < std::numeric_limits<double>::max())
            {
                report.minWallThicknessMm = minWallThickness;
            }
            if (minClearance < std::numeric_limits<double>::max())
            {
                report.minClearanceMm = minClearance;
            }
            report.unsupportedOverhangAreaMm2 = totalUnsupportedArea;
            report.overhangRatio =
              (totalBottomFacingArea > 1e-9) ? (totalUnsupportedArea / totalBottomFacingArea) : 0.0;
            report.maxBridgeLengthMm = maxBridgeSpan;

            if (ruleSet.isPowderBed())
            {
                auto const powder = computePowderBedMetrics(slices, sliceHeightsMm);
                report.trappedCavityVolumeMm3 = powder.trappedCavityVolumeMm3;
                report.hasClosedCavities = powder.hasClosedCavities;
                report.minEvacuationOpeningAreaMm2 = powder.minEvacuationOpeningAreaMm2;
            }

            applyFindingsToReport(report, evaluateRules(report, ruleSet));
        }

        /**
         * @brief Samples the validation slice stack and folds it into the report
         * @details The 24-plane pass dominates the cost of a document analysis, so it is only run for
         *          rule sets that actually compare against the metrics it produces.
         */
        void sampleValidationSlices(Document & document,
                                    ManufacturingReport & report,
                                    ManufacturingRuleSet const & ruleSet)
        {
            constexpr std::size_t kValidationSliceCount = 24u;
            constexpr int kValidationGridResolution = 192;
            float const margin = 1.0f;
            float4 const clippingArea{
              static_cast<float>(report.boundingBoxMin[0]) - margin,
              static_cast<float>(report.boundingBoxMin[1]) - margin,
              static_cast<float>(report.boundingBoxMax[0]) + margin,
              static_cast<float>(report.boundingBoxMax[1]) + margin};

            std::vector<slicer::SdfGrid> slices;
            std::vector<float> sliceHeights;
            slices.reserve(kValidationSliceCount);
            sliceHeights.reserve(kValidationSliceCount);

            for (std::size_t i = 0; i < kValidationSliceCount; ++i)
            {
                float const t = (static_cast<float>(i) + 0.5f) /
                                static_cast<float>(kValidationSliceCount);
                float const z =
                  static_cast<float>(report.boundingBoxMin[2]) + t * static_cast<float>(report.dimensionsMm[2]);
                auto grid = document.sampleSdfSlice(
                  z, clippingArea, kValidationGridResolution, kValidationGridResolution);
                if (!grid.has_value())
                {
                    slices.clear();
                    break;
                }
                slices.push_back(std::move(*grid));
                sliceHeights.push_back(z);
            }

            if (!slices.empty())
            {
                evaluateSdfSlices(slices,
                                  sliceHeights,
                                  report.boundingBoxMin,
                                  report.boundingBoxMax,
                                  ruleSet,
                                  report);
            }
        }
    } // namespace

    nlohmann::json ManufacturingReport::toJson() const
    {
        return {{"valid3mf", valid3mf},
                {"renderable", renderable},
                {"hasBounds", hasBounds},
                {"withinBuildVolume", withinBuildVolume},
                {"hasMeshMetrics", hasMeshMetrics},
                {"hasSdfPlaneMetrics", hasSdfPlaneMetrics},
                {"sliceCount", sliceCount},
                {"boundingBoxMin", boundingBoxMin},
                {"boundingBoxMax", boundingBoxMax},
                {"dimensionsMm", dimensionsMm},
                {"triangleCount", triangleCount},
                {"volumeMm3", volumeMm3},
                {"surfaceAreaMm2", surfaceAreaMm2},
                {"minWallThicknessMm", minWallThicknessMm},
                {"unsupportedOverhangAreaMm2", unsupportedOverhangAreaMm2},
                {"overhangRatio", overhangRatio},
                {"maxBridgeLengthMm", maxBridgeLengthMm},
                {"minClearanceMm", minClearanceMm},
                {"trappedCavityVolumeMm3", trappedCavityVolumeMm3},
                {"hasClosedCavities", hasClosedCavities},
                {"minEvacuationOpeningAreaMm2", minEvacuationOpeningAreaMm2},
                {"materialCount", materialCount},
                {"passedChecks", passedChecks},
                {"warnings", warnings}};
    }

    Evaluation ManufacturingReport::toEvaluation(DesignGraph const & graph,
                                                 Configuration const & cfg,
                                                 DesignCatalogue const * catalogue) const
    {
        Evaluation eval;
        eval.deterministicPassed = passedChecks;
        eval.deterministicWarnings = warnings;

        if (catalogue != nullptr)
        {
            std::vector<std::string> violations;
            if (catalogue->checkCompatibility(cfg.selectedVariants, violations))
            {
                eval.deterministicPassed.push_back("All selected variants satisfy compatibility rules");
            }
            else
            {
                eval.deterministicWarnings.insert(
                  eval.deterministicWarnings.end(), violations.begin(), violations.end());
            }
        }

        std::size_t coveredNodes = 0;
        for (auto const & [nodeId, _node] : graph.nodes())
        {
            if (cfg.selectedVariants.contains(nodeId))
            {
                ++coveredNodes;
            }
        }
        if (coveredNodes == graph.nodes().size() && !graph.nodes().empty())
        {
            eval.deterministicPassed.push_back("All design nodes covered by configuration");
        }
        else if (!graph.nodes().empty())
        {
            eval.deterministicWarnings.push_back("Some design nodes lack an assigned variant");
        }

        eval.pruningScore = static_cast<double>(eval.deterministicPassed.size()) * 10.0
                            - static_cast<double>(eval.deterministicWarnings.size()) * 15.0;
        return eval;
    }

    ManufacturingReport ManufacturingValidator::analyzeTriangles(std::vector<MeshTriangle> const & triangles,
                                                                 PrintabilityLimits const & limits)
    {
        ManufacturingReport report;
        report.valid3mf = !triangles.empty();
        report.renderable = !triangles.empty();
        evaluateMeshMetrics(triangles, ruleSetFromLimits(limits), report);
        return report;
    }

    ManufacturingReport ManufacturingValidator::analyzeSdfSlices(
      std::vector<slicer::SdfGrid> const & slices,
      std::vector<float> const & sliceHeightsMm,
      std::array<double, 3> const & boundsMin,
      std::array<double, 3> const & boundsMax,
      PrintabilityLimits const & limits)
    {
        ManufacturingReport report;
        report.valid3mf = !slices.empty();
        report.renderable = !slices.empty();
        auto const ruleSet = ruleSetFromLimits(limits);
        evaluateSdfSlices(slices, sliceHeightsMm, boundsMin, boundsMax, ruleSet, report);
        return report;
    }

    ManufacturingReport ManufacturingValidator::analyzeDocument(Document & document,
                                                                DesignGraph const &,
                                                                PrintabilityLimits const & limits,
                                                                ManufacturingRuleSet const * ruleSet)
    {
        auto const effectiveRuleSet =
          ruleSet != nullptr ? *ruleSet : ruleSetFromLimits(limits);
        ManufacturingReport report;

        auto const renderFacts = collectRenderabilityFacts(&document);
        report.renderable = renderFacts.isRenderable();
        if (report.renderable)
        {
            report.passedChecks.push_back("Model has renderable root output chain");
        }
        else
        {
            report.warnings.push_back("Model is not renderable: " + renderFacts.blockersAsText());
        }

        if (auto assembly = document.getAssembly())
        {
            nodes::Validator validator;
            nodes::IssueList issues;
            report.valid3mf = validator.validate(*assembly, issues);
            if (report.valid3mf)
            {
                report.passedChecks.push_back("3MF node graph is valid");
            }
            else
            {
                report.warnings.push_back("3MF node graph has validation issues");
            }

            std::set<uint32_t> uniqueMaterials;
            for (auto const & [resId, model] : assembly->getFunctions())
            {
                if (!model)
                {
                    continue;
                }
                if (auto const displayName = model->getDisplayName())
                {
                    if (displayName->find("color") != std::string::npos
                        || displayName->find("material") != std::string::npos)
                    {
                        uniqueMaterials.insert(resId);
                    }
                }
            }
            report.materialCount = std::max<std::size_t>(1, uniqueMaterials.size());
        }

        auto const bbox = document.computeBoundingBox();
        if (bbox.min.x < bbox.max.x && bbox.min.y < bbox.max.y && bbox.min.z < bbox.max.z)
        {
            report.hasBounds = true;
            report.boundingBoxMin = {bbox.min.x, bbox.min.y, bbox.min.z};
            report.boundingBoxMax = {bbox.max.x, bbox.max.y, bbox.max.z};
        }
        else if (auto const probed = document.computeModelBoundsBlocking();
                 probed && probed->isUsable() && probed->modelBounds.has_value())
        {
            auto const & b = *probed->modelBounds;
            if (b.min[0] < b.max[0] && b.min[1] < b.max[1] && b.min[2] < b.max[2])
            {
                report.hasBounds = true;
                report.boundingBoxMin = {b.min[0], b.min[1], b.min[2]};
                report.boundingBoxMax = {b.max[0], b.max[1], b.max[2]};
            }
        }

        if (report.hasBounds)
        {
            report.dimensionsMm = {report.boundingBoxMax[0] - report.boundingBoxMin[0],
                                   report.boundingBoxMax[1] - report.boundingBoxMin[1],
                                   report.boundingBoxMax[2] - report.boundingBoxMin[2]};
            report.withinBuildVolume = report.dimensionsMm[0] <= effectiveRuleSet.limits.maxBuildVolumeMm[0]
                                       && report.dimensionsMm[1] <= effectiveRuleSet.limits.maxBuildVolumeMm[1]
                                       && report.dimensionsMm[2] <= effectiveRuleSet.limits.maxBuildVolumeMm[2];
            // The sampling pass is wrapped so a compute-backend failure can never escape as an
            // exception, whichever rule set is active.
            try
            {
                if (effectiveRuleSet.isUnconstrained())
                {
                    // Concept design carries no DfAM limits, so the slice stack and mesh metric
                    // passes that exist only to measure them are skipped entirely.
                    report.passedChecks.push_back(
                      "Unconstrained rule set: printability metrics were not measured");
                }
                else
                {
                    sampleValidationSlices(document, report, effectiveRuleSet);
                }
            }
            catch (std::exception const & ex)
            {
                report.warnings.push_back(std::string("SDF plane-intersection sampling failed: ") + ex.what());
            }
        }

        if (!report.hasSdfPlaneMetrics && report.hasBounds)
        {
            applyFindingsToReport(report, evaluateRules(report, effectiveRuleSet));
        }

        if (!report.hasSdfPlaneMetrics && !effectiveRuleSet.isUnconstrained())
        {
            bool const hasUnavailableWarning =
              std::any_of(report.warnings.begin(), report.warnings.end(), [](std::string const & warning)
            {
                return warning.find("SDF plane-intersection") != std::string::npos;
            });
            if (!hasUnavailableWarning)
            {
                report.warnings.push_back(
                  "SDF plane-intersection metrics unavailable; wall thickness, overhang, and bridge checks were not measured");
            }
        }

        return report;
    }

    ManufacturingRuleSet
    ManufacturingValidator::resolveRuleSet(DesignGraph const & graph,
                                           ManufacturingRuleCatalog const * ruleCatalogue)
    {
        if (graph.ruleSetOverride().has_value())
        {
            return *graph.ruleSetOverride();
        }
        if (ruleCatalogue != nullptr)
        {
            if (auto const * found = ruleCatalogue->find(graph.ruleSetId()))
            {
                return *found;
            }
        }
        // Without a catalogue a preset can only be honoured by its id, so a concept-design id has to
        // degrade to "no rules" rather than silently picking up the legacy default limits.
        if (std::string_view{graph.ruleSetId()} == kUnconstrainedRuleSetId)
        {
            return buildUnconstrainedRuleSet();
        }
        return ruleSetFromLimits(graph.printabilityLimits());
    }

    std::function<Evaluation(DesignGraph const &, Configuration const &)>
    ManufacturingValidator::makeValidationCallback(Document * & documentRef,
                                                   DesignCatalogue const & catalogue,
                                                   std::optional<PrintabilityLimits> limitsOverride,
                                                   ManufacturingRuleCatalog const * ruleCatalogue)
    {
        return [&documentRef, &catalogue, limitsOverride, ruleCatalogue](DesignGraph const & graph,
                                                                         Configuration const & cfg) -> Evaluation {
            if (documentRef == nullptr)
            {
                ManufacturingReport fallback;
                return fallback.toEvaluation(graph, cfg, &catalogue);
            }
            if (limitsOverride.has_value())
            {
                auto const overrideRuleSet = ruleSetFromLimits(*limitsOverride);
                auto const report = analyzeDocument(*documentRef, graph, *limitsOverride, &overrideRuleSet);
                return report.toEvaluation(graph, cfg, &catalogue);
            }
            auto const ruleSet = resolveRuleSet(graph, ruleCatalogue);
            auto const report = analyzeDocument(*documentRef, graph, ruleSet.limits, &ruleSet);
            return report.toEvaluation(graph, cfg, &catalogue);
        };
    }
} // namespace gladius::design

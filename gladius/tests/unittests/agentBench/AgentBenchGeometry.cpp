#include "AgentBenchGeometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace gladius::agent::bench
{
    namespace
    {
        using Vec3 = std::array<double, 3>;

        constexpr std::size_t kStlHeaderBytes = 80u;
        constexpr std::size_t kStlCountBytes = 4u;
        constexpr std::size_t kStlTriangleBytes = 50u;

        [[nodiscard]] Vec3 readVec3(std::vector<char> const & buf, std::size_t offset)
        {
            Vec3 out{};
            for (std::size_t i = 0; i < 3u; ++i)
            {
                float value = 0.0f;
                std::memcpy(&value, buf.data() + static_cast<std::ptrdiff_t>(offset + i * 4u), 4u);
                out[i] = static_cast<double>(value);
            }
            return out;
        }

        [[nodiscard]] std::uint32_t readUInt32(std::vector<char> const & buf, std::size_t offset)
        {
            std::uint32_t value = 0u;
            std::memcpy(&value, buf.data() + static_cast<std::ptrdiff_t>(offset), 4u);
            return value;
        }

        [[nodiscard]] Vec3 crossProduct(Vec3 const & a, Vec3 const & b)
        {
            return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        }

        [[nodiscard]] double dotProduct(Vec3 const & a, Vec3 const & b)
        {
            return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
        }

        void expandBox(std::array<double, 3> & lo, std::array<double, 3> & hi, Vec3 const & v)
        {
            for (std::size_t axis = 0; axis < 3u; ++axis)
            {
                lo[axis] = std::min(lo[axis], v[axis]);
                hi[axis] = std::max(hi[axis], v[axis]);
            }
        }

        [[nodiscard]] std::string rangeText(double value, Range const & range)
        {
            return std::to_string(value) + " not in [" + std::to_string(range.min) + ", "
                   + std::to_string(range.max) + "]";
        }

        using Vec2 = std::array<double, 2>;

        /// @brief Endpoint key of a section segment, quantized so shared vertices match exactly
        [[nodiscard]] std::pair<long long, long long> sectionPointKey(Vec2 const & point)
        {
            constexpr double QUANTUM_MM = 1.0e-3;
            return {std::llround(point[0] / QUANTUM_MM), std::llround(point[1] / QUANTUM_MM)};
        }

        /**
         * @brief Accumulates one plane cut of a mesh into a SectionMeasurement
         * @details Each triangle crossing the plane contributes one oriented segment; the
         *          shoelace sum of those segments is the enclosed material area (outer contours
         *          minus holes) for a consistently wound mesh. Chaining the segments by shared,
         *          quantized endpoints counts the closed contours, which is what distinguishes
         *          twelve separate studs from one flat face.
         */
        class PlaneSection
        {
          public:
            void addTriangle(Vec3 const & v0,
                             Vec3 const & v1,
                             Vec3 const & v2,
                             std::size_t axis,
                             double offset)
            {
                Vec3 const vertices[3] = {v0, v1, v2};
                double const distance[3] = {vertices[0][axis] - offset,
                                            vertices[1][axis] - offset,
                                            vertices[2][axis] - offset};
                std::array<Vec3, 4> points{};
                std::size_t count = 0;
                for (std::size_t edge = 0; edge < 3; ++edge)
                {
                    std::size_t const next = (edge + 1) % 3;
                    if (distance[edge] == 0.0)
                    {
                        points[count++] = vertices[edge];
                    }
                    else if (distance[edge] * distance[next] < 0.0)
                    {
                        double const t = distance[edge] / (distance[edge] - distance[next]);
                        Vec3 point{};
                        for (std::size_t k = 0; k < 3; ++k)
                        {
                            point[k] = vertices[edge][k]
                                       + t * (vertices[next][k] - vertices[edge][k]);
                        }
                        points[count++] = point;
                    }
                }
                // An on-plane vertex is found by both adjacent edges: keep unique points only.
                std::array<Vec3, 4> unique{};
                std::size_t uniqueCount = 0;
                for (std::size_t i = 0; i < count; ++i)
                {
                    bool duplicate = false;
                    for (std::size_t j = 0; j < uniqueCount; ++j)
                    {
                        duplicate = duplicate
                                    || (points[i][0] == unique[j][0]
                                        && points[i][1] == unique[j][1]
                                        && points[i][2] == unique[j][2]);
                    }
                    if (!duplicate)
                    {
                        unique[uniqueCount++] = points[i];
                    }
                }
                // Three points mean the triangle lies in the plane; whether to count it depends
                // on which side of a face the plane hits, so it is skipped.
                if (uniqueCount != 2)
                {
                    return;
                }
                // The walk order around the triangle is not consistently oriented relative to
                // the section polygon, so the segment is oriented by the triangle normal: the
                // in-plane reference is normal x planeNormal.
                Vec3 const normal = crossProduct(
                  {vertices[1][0] - vertices[0][0],
                   vertices[1][1] - vertices[0][1],
                   vertices[1][2] - vertices[0][2]},
                  {vertices[2][0] - vertices[0][0],
                   vertices[2][1] - vertices[0][1],
                   vertices[2][2] - vertices[0][2]});
                Vec3 planeNormal{};
                planeNormal[axis] = 1.0;
                Vec3 const reference = crossProduct(normal, planeNormal);
                Vec3 const direction = {unique[1][0] - unique[0][0],
                                        unique[1][1] - unique[0][1],
                                        unique[1][2] - unique[0][2]};
                Vec3 const & first = dotProduct(direction, reference) < 0.0 ? unique[1] : unique[0];
                Vec3 const & second = dotProduct(direction, reference) < 0.0 ? unique[0] : unique[1];
                Vec2 const a = project(first, axis);
                Vec2 const b = project(second, axis);
                m_doubleArea += a[0] * b[1] - a[1] * b[0];
                m_segments.emplace_back(a, b);
            }

            [[nodiscard]] SectionMeasurement finish() const
            {
                SectionMeasurement measurement;
                measurement.netAreaMm2 = std::abs(m_doubleArea) * 0.5;

                using Key = std::pair<long long, long long>;
                std::map<Key, std::size_t> keyIndex;
                std::vector<std::size_t> parent;
                std::vector<std::size_t> degree;
                auto indexOf = [&](Key const & key) -> std::size_t
                {
                    auto const it = keyIndex.find(key);
                    if (it != keyIndex.end())
                    {
                        return it->second;
                    }
                    std::size_t const index = parent.size();
                    keyIndex.emplace(key, index);
                    parent.push_back(index);
                    degree.push_back(0);
                    return index;
                };
                auto findRoot = [&parent](std::size_t node) -> std::size_t
                {
                    while (parent[node] != node)
                    {
                        parent[node] = parent[parent[node]];
                        node = parent[node];
                    }
                    return node;
                };
                auto unite = [&](std::size_t a, std::size_t b)
                {
                    a = findRoot(a);
                    b = findRoot(b);
                    if (a != b)
                    {
                        parent[b] = a;
                    }
                };

                // Every contour is a connected component of the segment graph. The per-component
                // shoelace sum is its enclosed area, so slivers and duplicate coincident
                // segments do not inflate the island count.
                struct SectionSegment
                {
                    std::size_t a;
                    std::size_t b;
                    double term;
                };
                std::vector<SectionSegment> segments;
                for (auto const & [a2, b2] : m_segments)
                {
                    std::size_t const a = indexOf(sectionPointKey(a2));
                    std::size_t const b = indexOf(sectionPointKey(b2));
                    if (a == b)
                    {
                        continue;
                    }
                    unite(a, b);
                    ++degree[a];
                    ++degree[b];
                    segments.push_back({a, b, a2[0] * b2[1] - a2[1] * b2[0]});
                }

                std::map<std::size_t, double> areaByRoot;
                for (auto const & segment : segments)
                {
                    areaByRoot[findRoot(segment.a)] += segment.term;
                }

                std::map<std::size_t, bool> openByRoot;
                for (std::size_t i = 0; i < parent.size(); ++i)
                {
                    std::size_t const root = findRoot(i);
                    if (!openByRoot.contains(root))
                    {
                        openByRoot[root] = false;
                    }
                    if (degree[i] % 2 != 0)
                    {
                        openByRoot[root] = true;
                    }
                }

                constexpr double MIN_ISLAND_AREA_MM2 = 2.0;
                for (auto const & [root, area2] : areaByRoot)
                {
                    if (openByRoot[root])
                    {
                        ++measurement.openChainCount;
                    }
                    else if (std::abs(area2) * 0.5 >= MIN_ISLAND_AREA_MM2)
                    {
                        ++measurement.islandCount;
                    }
                }
                return measurement;
            }

          private:
            [[nodiscard]] static Vec2 project(Vec3 const & point, std::size_t axis)
            {
                Vec2 out{};
                std::size_t slot = 0;
                for (std::size_t k = 0; k < 3; ++k)
                {
                    if (k != axis)
                    {
                        out[slot++] = point[k];
                    }
                }
                return out;
            }

            double m_doubleArea = 0.0;
            std::vector<std::pair<Vec2, Vec2>> m_segments;
        };
    } // namespace

    std::array<double, 3> GeometryFacts::axisSpans() const
    {
        // The mesh is the authority when available; bounds only fill in for a failed export.
        auto const & lo = meshValid ? meshMin : boundsMin;
        auto const & hi = meshValid ? meshMax : boundsMax;
        return {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
    }

    std::size_t GeometryFacts::thinnestAxis() const
    {
        auto const spans = axisSpans();
        return static_cast<std::size_t>(
          std::min_element(spans.begin(), spans.end()) - spans.begin());
    }

    void GeometryFacts::updateDerivedFacts()
    {
        boundingBoxVolumeMm3 = (meshMax[0] - meshMin[0]) * (meshMax[1] - meshMin[1])
                               * (meshMax[2] - meshMin[2]);
        fillFraction = boundingBoxVolumeMm3 > 0.0 ? volumeMm3 / boundingBoxVolumeMm3 : 0.0;
    }

    nlohmann::json GeometryFacts::toJson() const
    {
        nlohmann::json sectionJson = nlohmann::json::array();
        for (auto const & axisSections : sections)
        {
            nlohmann::json axisJson = nlohmann::json::array();
            for (auto const & section : axisSections)
            {
                axisJson.push_back({{"netAreaMm2", section.netAreaMm2},
                                    {"islandCount", section.islandCount},
                                    {"openChainCount", section.openChainCount}});
            }
            sectionJson.push_back(std::move(axisJson));
        }
        return {{"boundsUsable", boundsUsable},
                {"boundsMin", boundsMin},
                {"boundsMax", boundsMax},
                {"meshValid", meshValid},
                {"triangleCount", triangleCount},
                {"volumeMm3", volumeMm3},
                {"meshMin", meshMin},
                {"meshMax", meshMax},
                {"boundingBoxVolumeMm3", boundingBoxVolumeMm3},
                {"fillFraction", fillFraction},
                {"axisSpans", axisSpans()},
                {"sections", std::move(sectionJson)},
                {"error", error}};
    }

    GeometryFacts measureStl(std::string const & filePath, bool measureSections)
    {
        GeometryFacts facts;
        std::ifstream file(filePath, std::ios::binary);
        if (!file)
        {
            facts.error = "STL not readable: " + filePath;
            return facts;
        }
        std::vector<char> buf((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
        if (buf.size() < kStlHeaderBytes + kStlCountBytes)
        {
            facts.error = "STL too small";
            return facts;
        }

        std::size_t const triangleCount = (buf.size() - kStlHeaderBytes - kStlCountBytes)
                                          / kStlTriangleBytes;
        if (readUInt32(buf, kStlHeaderBytes) != triangleCount || triangleCount == 0u)
        {
            facts.error = "STL triangle count mismatch or empty mesh";
            return facts;
        }

        facts.meshValid = true;
        facts.triangleCount = triangleCount;
        facts.meshMin = {std::numeric_limits<double>::max(),
                         std::numeric_limits<double>::max(),
                         std::numeric_limits<double>::max()};
        facts.meshMax = {std::numeric_limits<double>::lowest(),
                         std::numeric_limits<double>::lowest(),
                         std::numeric_limits<double>::lowest()};

        double signedVolume = 0.0;
        for (std::size_t i = 0; i < triangleCount; ++i)
        {
            std::size_t const base = kStlHeaderBytes + kStlCountBytes + i * kStlTriangleBytes + 12u;
            auto const v0 = readVec3(buf, base);
            auto const v1 = readVec3(buf, base + 12u);
            auto const v2 = readVec3(buf, base + 24u);
            signedVolume += dotProduct(v0, crossProduct(v1, v2)) / 6.0;
            expandBox(facts.meshMin, facts.meshMax, v0);
            expandBox(facts.meshMin, facts.meshMax, v1);
            expandBox(facts.meshMin, facts.meshMax, v2);
        }
        facts.volumeMm3 = std::abs(signedVolume);
        facts.updateDerivedFacts();

        // Sections are only measured when a gate reads them: they cost one extra pass over the
        // mesh and the other tasks never look at them.
        if (measureSections)
        {
            std::array<std::array<double, 3>, 3> offsets{};
            for (std::size_t axis = 0; axis < 3u; ++axis)
            {
                double const span = facts.meshMax[axis] - facts.meshMin[axis];
                double const inset = std::min(1.0, std::max(0.0, span * 0.25));
                offsets[axis] = {facts.meshMin[axis] + inset,
                                 0.5 * (facts.meshMin[axis] + facts.meshMax[axis]),
                                 facts.meshMax[axis] - inset};
            }
            std::array<PlaneSection, 9> planes{};
            for (std::size_t i = 0; i < triangleCount; ++i)
            {
                std::size_t const base =
                  kStlHeaderBytes + kStlCountBytes + i * kStlTriangleBytes + 12u;
                auto const v0 = readVec3(buf, base);
                auto const v1 = readVec3(buf, base + 12u);
                auto const v2 = readVec3(buf, base + 24u);
                for (std::size_t axis = 0; axis < 3u; ++axis)
                {
                    for (std::size_t slot = 0; slot < 3u; ++slot)
                    {
                        planes[axis * 3u + slot].addTriangle(
                          v0, v1, v2, axis, offsets[axis][slot]);
                    }
                }
            }
            for (std::size_t axis = 0; axis < 3u; ++axis)
            {
                for (std::size_t slot = 0; slot < 3u; ++slot)
                {
                    facts.sections[axis][slot] = planes[axis * 3u + slot].finish();
                }
            }
        }
        return facts;
    }

    std::vector<GeometryCheck> evaluateGeometry(AgentBenchTask const & task,
                                                GeometryFacts const & facts)
    {
        std::vector<GeometryCheck> checks;
        if (!facts.error.empty() || !facts.meshValid)
        {
            checks.push_back({"mesh_export",
                              false,
                              facts.error.empty() ? "No mesh exported" : facts.error});
            return checks;
        }

        char const * const spanNames[] = {"min", "mid", "max"};
        // The agent may orient the part any way it likes, so both the measured spans and the
        // accepted ranges are compared in ascending order.
        auto spans = facts.axisSpans();
        std::sort(spans.begin(), spans.end());
        auto expected = task.geometry.axisSpanMm;
        std::sort(expected.begin(), expected.end(), [](Range const & a, Range const & b)
        {
            return a.min < b.min;
        });
        for (std::size_t i = 0; i < spans.size(); ++i)
        {
            auto const & range = expected[i];
            if (range.isDisabled())
            {
                continue;
            }
            bool const ok = range.contains(spans[i]);
            checks.push_back({std::string{spanNames[i]} + "_span_mm",
                              ok,
                              ok ? std::to_string(spans[i]) : rangeText(spans[i], range)});
        }

        if (!task.geometry.volumeMm3.isDisabled())
        {
            auto const & range = task.geometry.volumeMm3;
            bool const ok = range.contains(facts.volumeMm3);
            checks.push_back({"volume_mm3",
                              ok,
                              ok ? std::to_string(facts.volumeMm3)
                                 : rangeText(facts.volumeMm3, range)});
        }

        if (!task.geometry.fillFraction.isDisabled())
        {
            auto const & range = task.geometry.fillFraction;
            bool const ok = range.contains(facts.fillFraction);
            checks.push_back({"fill_fraction",
                              ok,
                              ok ? std::to_string(facts.fillFraction)
                                 : rangeText(facts.fillFraction, range)});
        }

        if (!task.geometry.studSectionIslands.isDisabled())
        {
            // The studs sit at one end of the brick's height, which is its thinnest axis. Other
            // axes can carry many contours (internal tubes, hollow studs) and must not count.
            std::size_t const thinAxis = facts.thinnestAxis();
            std::size_t const islands = std::max(facts.sections[thinAxis][0].islandCount,
                                                facts.sections[thinAxis][2].islandCount);
            auto const & range = task.geometry.studSectionIslands;
            bool const ok = range.contains(static_cast<double>(islands));
            checks.push_back({"stud_section_islands",
                              ok,
                              ok ? std::to_string(islands)
                                 : rangeText(static_cast<double>(islands), range)});
        }

        if (!task.geometry.midSectionFill.isDisabled())
        {
            // A solid block fills its whole footprint at mid-height; a brick is a wall ring plus
            // internal tubes, so its section area is a small fraction of the footprint.
            auto const spans = facts.axisSpans();
            std::size_t const thinAxis = facts.thinnestAxis();
            double footprint = 1.0;
            for (std::size_t axis = 0; axis < 3u; ++axis)
            {
                if (axis != thinAxis)
                {
                    footprint *= spans[axis];
                }
            }
            double const ratio =
              footprint > 0.0 ? facts.sections[thinAxis][1].netAreaMm2 / footprint : 0.0;
            auto const & range = task.geometry.midSectionFill;
            bool const ok = range.contains(ratio);
            checks.push_back({"mid_section_fill",
                              ok,
                              ok ? std::to_string(ratio) : rangeText(ratio, range)});
        }
        return checks;
    }

    bool geometryPassed(std::vector<GeometryCheck> const & checks)
    {
        return !checks.empty()
               && std::all_of(checks.begin(), checks.end(), [](GeometryCheck const & c) {
                      return c.passed;
                  });
    }

    nlohmann::json checksToJson(std::vector<GeometryCheck> const & checks)
    {
        nlohmann::json out = nlohmann::json::array();
        for (auto const & c : checks)
        {
            out.push_back({{"name", c.name}, {"passed", c.passed}, {"detail", c.detail}});
        }
        return out;
    }
} // namespace gladius::agent::bench

#pragma once

#include "AgentBenchTask.h"

#include <array>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace gladius::agent::bench
{
    /// @brief One cross-section of the mesh at a plane perpendicular to an axis
    struct SectionMeasurement
    {
        /// @brief Enclosed material area of the section in mm^2 (outer contours minus holes)
        double netAreaMm2 = 0.0;
        /// @brief Closed contours enclosing at least 2 mm^2; 12 separate studs give 12
        std::size_t islandCount = 0;
        /// @brief Contours that did not close, evidence of a non-watertight mesh
        std::size_t openChainCount = 0;
    };

    /// @brief Measurements taken from the produced model, independent of the vision judge
    struct GeometryFacts
    {
        bool boundsUsable = false;
        std::array<double, 3> boundsMin{};
        std::array<double, 3> boundsMax{};
        bool meshValid = false;
        std::size_t triangleCount = 0;
        double volumeMm3 = 0.0;
        std::array<double, 3> meshMin{};
        std::array<double, 3> meshMax{};
        /// @brief Mesh volume divided by the mesh bounding box volume; below 1 for a hollow part
        double fillFraction = 0.0;
        /// @brief Bounding box volume of the mesh in mm^3
        double boundingBoxVolumeMm3 = 0.0;
        /**
         * @brief Cross-sections of the mesh, indexed [axis][0 = 1 mm inside min, 1 = middle, 2 = 1 mm inside max]
         * @details The section is what a plane cut through the mesh encloses: a solid block has one
         *          filled contour at every plane, a hollow brick has a thin wall ring plus its
         *          internal tubes, and a studded top shows one small contour per stud.
         */
        std::array<std::array<SectionMeasurement, 3>, 3> sections{};
        /// @brief Empty when the mesh was measured successfully
        std::string error;

        [[nodiscard]] std::array<double, 3> axisSpans() const;
        /// @brief Axis with the smallest bounding-box span, i.e. the brick's height when it lies flat
        [[nodiscard]] std::size_t thinnestAxis() const;
        /// @brief Recomputes fillFraction and boundingBoxVolumeMm3 from volumeMm3 and the mesh bbox
        void updateDerivedFacts();
        [[nodiscard]] nlohmann::json toJson() const;
    };


    /// @brief One violated or satisfied deterministic expectation
    struct GeometryCheck
    {
        std::string name;
        bool passed = false;
        std::string detail;
    };

    /// @brief Reads a binary STL file and computes signed volume, bbox and triangle count
    /// @param measureSections Also cut the mesh at both ends and the middle of every axis; only
    ///                       tasks whose gates read a section need to pay for the extra pass
    [[nodiscard]] GeometryFacts measureStl(std::string const & filePath,
                                           bool measureSections = false);

    /// @brief Runs the deterministic gates of a task against measured facts
    [[nodiscard]] std::vector<GeometryCheck> evaluateGeometry(AgentBenchTask const & task,
                                                              GeometryFacts const & facts);

    /// @brief True only when every gate passed
    [[nodiscard]] bool geometryPassed(std::vector<GeometryCheck> const & checks);

    [[nodiscard]] nlohmann::json checksToJson(std::vector<GeometryCheck> const & checks);
} // namespace gladius::agent::bench

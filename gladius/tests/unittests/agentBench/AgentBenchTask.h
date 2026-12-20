#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace gladius::agent::bench
{
    /// @brief Inclusive numeric range used by the deterministic expectations
    struct Range
    {
        double min = 0.0;
        double max = 0.0;

        [[nodiscard]] bool isDisabled() const noexcept
        {
            return max <= 0.0;
        }

        [[nodiscard]] bool contains(double value) const noexcept
        {
            return value >= min && value <= max;
        }
    };

    /// @brief Deterministic geometry expectation for one benchmark task (all values in mm)
    struct GeometryExpectation
    {
        /// @brief Accepted model spans, paired with the measured spans in ascending order so the
        ///        verdict does not depend on how the agent oriented the part. A disabled range
        ///        skips that span.
        std::array<Range, 3> axisSpanMm{};
        Range volumeMm3{};
        /// @brief Accepted mesh volume divided by bounding box volume. A solid block fills about
        ///        1.0, a solid sphere about 0.52, a hollow shell or open lattice clearly less.
        ///        A range with max 0 disables the check.
        Range fillFraction{};
        /// @brief Maximum allowed flattened graph node count (0 disables the check)
        std::size_t maxFlatNodes = 0;
        /// @brief Accepted number of closed section contours at the ends of an axis (0 disables)
        /// @details A studded face cuts into one small contour per stud, so twelve studs give
        ///          twelve islands while a flat face gives one.
        Range studSectionIslands{};
        /// @brief Accepted section area divided by the footprint at mid-height (0 disables)
        /// @details Proves a real cavity: a solid block is near 1.0, a brick wall plus tubes is
        ///          a small fraction.
        Range midSectionFill{};
    };

    /// @brief Declarative definition of one design-agent benchmark task
    struct AgentBenchTask
    {
        std::string id;
        std::string title;
        /// @brief Prompt handed to the design agent verbatim
        std::string prompt;
        /// @brief Rubric handed to the independent vision judge
        std::string judgeRubric;
        /// @brief Camera presets rendered for the judge after the run
        std::vector<std::string> judgeViews{"isometric", "front", "top"};
        GeometryExpectation geometry;
    };

    /// @brief The three complexity levels: primitive, boolean+lattice, dimensional parametric part
    [[nodiscard]] inline std::vector<AgentBenchTask> defaultBenchTasks()
    {
        return std::vector<AgentBenchTask>{
          AgentBenchTask{
            "sphere_r5",
            "Sphere with 5 mm radius",
            "Create a sphere with a radius of 5 mm.",
            "The model must be a single solid sphere with a radius of 5 mm (diameter 10 mm). "
            "It must not be a cube, not a lattice of cells, and not multiple separate objects.",
            {"isometric", "front", "top"},
            GeometryExpectation{{Range{8.0, 12.0}, Range{8.0, 12.0}, Range{8.0, 12.0}},
                                Range{300.0, 780.0},
                                // A sphere of the measured spans fills 0.52 of its box; a cube 1.0.
                                Range{0.45, 0.60}}},
          AgentBenchTask{
            "sphere_gyroid",
            "Sphere intersected with a gyroid",
            "Create a sphere with a 5 mm radius intersected with a gyroid triply periodic minimal "
            "surface structure, so the result is a spherical volume filled with an open gyroid "
            "lattice that stays inside the sphere.",
            "The model must show a round overall silhouette (about 10 mm across) whose interior is "
            "an open, bicontinuous gyroid-like lattice. A plain solid sphere, a solid cube, or a "
            "grid of straight rods does not satisfy the task.",
            {"isometric", "front", "top"},
            GeometryExpectation{{Range{8.0, 12.0}, Range{8.0, 12.0}, Range{8.0, 12.0}},
                                Range{10.0, 523.0},
                                // An open lattice fills far less of its box than the solid sphere
                                // it is cut from (0.52), so this separates lattice from solid. The
                                // lower bound only excludes a degenerate model, which the volume
                                // floor already does: how much material a gyroid wall carries is a
                                // free choice of wall thickness, and a thin one is still a lattice.
                                Range{0.01, 0.46}}},
          AgentBenchTask{
            "lego_brick_3x4",
            "3x4 LEGO compatible brick",
            "Create a 3x4 LEGO compatible brick: a rectangular brick whose footprint matches the "
            "LEGO grid for 3 studs by 4 studs, with the standard stud layout on top and the "
            "tubular underside.",
            "The model must be a rectangular building brick sized for a 3x4 stud grid, with 12 "
            "round studs in three rows of four on the top face. The 3x4 grid means the standard "
            "8 mm LEGO pitch: the body is about 24 x 32 mm and about 9.6 mm tall, each stud is "
            "about 4.8 mm across and 1.7 mm tall, and the studs sit on the top face only. A plain "
            "solid box without studs, a brick with a wrong stud count, or studs that are not on "
            "the 8 mm grid does not satisfy the task. The underside cannot be judged from these "
            "views.",
            // The hollow underside cannot be lit by the renderer (downward facing faces shade to
            // black), so it is verified by the deterministic fill-fraction gate instead.
            {"isometric", "front", "top"},
            GeometryExpectation{{Range{22.0, 26.0}, Range{30.0, 34.0}, Range{8.0, 14.0}},
                                Range{1000.0, 9000.0},
                                // A brick is a shell around a cavity, so it fills well under three
                                // quarters of its box. A solid block (no hollow underside) does not.
                                Range{0.20, 0.75},
                                0,
                                // Twelve studs cut as twelve separate contours at the studded end.
                                Range{10.0, 14.0},
                                // Mid-height section over the footprint: a solid block is ~1.0.
                                Range{0.02, 0.70}}},
        };
    }

    /// @brief Multi-component implicit-CAD benchmark tasks for comparing single vs hierarchical runs
    [[nodiscard]] inline std::vector<AgentBenchTask> multiComponentBenchTasks()
    {
        return std::vector<AgentBenchTask>{
          AgentBenchTask{
            "wheel_assembly",
            "Wheel assembly (tyre + rim)",
            "Design a two-part wheel assembly (~40 mm outer diameter, ~14 mm width): an outer tyre "
            "with periodic radial tread grooves around its circumference and an inner rim with a "
            "central axle bore (6 mm diameter) that mates cleanly to the tyre inner bore.",
            "The model must look like a wheel with a distinct outer tyre (showing periodic tread "
            "pattern around the circumference) and an inner rim/hub with a central axle hole. "
            "A plain solid cylinder or a featureless torus without tread and hub bore does not "
            "satisfy the task.",
            {"isometric", "front", "top"},
            GeometryExpectation{{Range{34.0, 46.0}, Range{34.0, 46.0}, Range{10.0, 18.0}},
                                Range{3000.0, 18000.0},
                                Range{0.25, 0.75},
                                600u}},
        };
    }

    /**
     * @brief Long-running capability tasks, opt-in through the task filter.
     *
     * These prompts are sized so that a local model cannot finish inside the wall cap. The point of
     * the run is not the pass verdict but the profile: where the budget went (turns, prefill versus
     * generation, tool failures) and which harness or error-message weaknesses the agent ran into
     * while trying. A task failure therefore stays a recorded outcome, never a harness failure.
     */
    [[nodiscard]] inline std::vector<AgentBenchTask> longRunBenchTasks()
    {
        return std::vector<AgentBenchTask>{
          AgentBenchTask{
            "cpu_cooler",
            "Air-cooled CPU heatsink (L-PBF, graded TPMS core)",
            "Design an air-cooled CPU heatsink for dual 120 mm fans compatible with the AMD AM4 "
            "socket. Optimize the geometry specifically for Laser Powder Bed Fusion (L-PBF), "
            "ensuring self-supporting structures and open channels for powder removal. Use a graded "
            "TPMS core that adapts its cell size and wall thickness across the thermal gradient from "
            "the CPU coldplate to the outer airflow exit to maximize heat transfer while managing "
            "pressure drop. Use distinct colors to separate functional components (baseplate, "
            "mounting brackets, fan shroud, TPMS core) and a thermal color gradient from hot to cold "
            "across the heat exchanger.",
            "The model must read as an air-cooled CPU heatsink: a flat baseplate/coldplate intended "
            "for an AM4 footprint, a fin or lattice heat-exchanger core above it, a fan shroud sized "
            "for two 120 mm fans, and mounting brackets at the base. The core must show a graded "
            "structure whose cells are visibly finer/denser near the coldplate and coarser toward the "
            "airflow exit, with open through-channels for airflow and powder removal. Functional "
            "components must be distinguishable by colour, and the heat exchanger must carry a colour "
            "gradient from hot (coldplate side) to cold (exit side). A plain block of fins, a uniform "
            "lattice with no grading, or a single-colour model does not satisfy the task.",
            // The shroud opening and the powder channels are only judged from the side, so the
            // standard three views are not enough here.
            {"isometric", "front", "side", "top"},
            // Generous ranges: this measures whether a long run produced a heatsink-shaped model at
            // all, not dimensional certification. An AM4 cooler is roughly 120 mm across (the fan
            // shroud sets the span), and an open graded lattice fills little of its bounding box.
            GeometryExpectation{{Range{70.0, 160.0}, Range{70.0, 160.0}, Range{40.0, 180.0}},
                                Range{20000.0, 500000.0},
                                Range{0.02, 0.70},
                                5000u}},
        };
    }

    /// @brief Every task the harness knows about, quick tasks first then the long-running ones
    [[nodiscard]] inline std::vector<AgentBenchTask> allBenchTasks()
    {
        auto tasks = defaultBenchTasks();
        for (auto const & task : multiComponentBenchTasks())
        {
            tasks.push_back(task);
        }
        for (auto const & task : longRunBenchTasks())
        {
            tasks.push_back(task);
        }
        return tasks;
    }
} // namespace gladius::agent::bench

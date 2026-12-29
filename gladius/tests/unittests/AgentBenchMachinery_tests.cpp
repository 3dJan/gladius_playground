#include "agentBench/AgentBenchGeometry.h"
#include "agentBench/AgentBenchJudge.h"
#include "agentBench/AgentBenchMetrics.h"
#include "agentBench/AgentBenchReport.h"
#include "agentBench/AgentBenchTask.h"
#include "agentBench/HeadlessAgentHost.h"
#include "EnvironmentVariableOverrides.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <iostream>
#include <filesystem>
#include <queue>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent::bench::tests
{
    namespace
    {
        /// @brief Replays a fixed transcript so the harness can be validated without an LLM
        class ScriptedProvider final : public IAiProvider
        {
          public:
            std::queue<CompletionResponse> turns;
            TokenUsage scriptedUsage;
            std::size_t calls = 0;

            explicit ScriptedProvider(std::string label = "scripted")
                : m_label(std::move(label))
            {
            }

            [[nodiscard]] std::string name() const override
            {
                return m_label;
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback /*onDelta*/,
                                                    io::CancellationToken const &) override
            {
                ++calls;
                m_lastToolCount = request.tools.size();
                m_lastRequestText = request.systemPrompt;
                for (auto const & msg : request.messages)
                {
                    for (auto const & part : msg.parts)
                    {
                        if (auto const * text = std::get_if<TextContent>(&part))
                        {
                            m_lastRequestText += "\n" + text->text;
                        }
                    }
                }
                if (m_requestLog != nullptr)
                {
                    m_requestLog->push_back(m_lastRequestText);
                }
                if (turns.empty())
                {
                    co_return CompletionResponse{"Done", {}, "stop", true, "", {}, scriptedUsage, m_label};
                }
                auto resp = std::move(turns.front());
                turns.pop();
                resp.usage = scriptedUsage;
                resp.providerName = m_label;
                co_return resp;
            }

            [[nodiscard]] std::size_t lastToolCount() const noexcept
            {
                return m_lastToolCount;
            }

            [[nodiscard]] std::string const & lastRequestText() const noexcept
            {
                return m_lastRequestText;
            }

            /// @brief Keeps every request text in an external log that outlives the provider
            void setRequestLog(std::vector<std::string> * log) noexcept
            {
                m_requestLog = log;
            }

          private:
            std::string m_label;
            std::size_t m_lastToolCount = 0;
            std::string m_lastRequestText;
            std::vector<std::string> * m_requestLog = nullptr;
        };

        /// @brief Returns a fixed judge answer
        class ScriptedJudge final : public IAiProvider
        {
          public:
            ScriptedJudge(std::string answer, bool success = true)
                : m_answer(std::move(answer))
                , m_success(success)
            {
            }

            [[nodiscard]] std::string name() const override
            {
                return "scripted_judge";
            }

            coro::task<CompletionResponse> complete(CompletionRequest const & request,
                                                    TextDeltaCallback,
                                                    io::CancellationToken const &) override
            {
                seenTools = request.tools.size();
                for (auto const & msg : request.messages)
                {
                    for (auto const & part : msg.parts)
                    {
                        if (std::holds_alternative<ImageContent>(part))
                        {
                            ++seenImages;
                        }
                        else if (auto const * text = std::get_if<TextContent>(&part))
                        {
                            seenText += text->text;
                        }
                    }
                }
                co_return CompletionResponse{
                    m_answer, {}, "stop", m_success, "", {}, TokenUsage{11, 7, 0, 0}, "scripted_judge"};
            }

            std::size_t seenTools = 0;
            std::size_t seenImages = 0;
            std::string seenText;

          private:
            std::string m_answer;
            bool m_success;
        };

        std::vector<std::byte> const kFakePng{std::byte{0x89}, std::byte{0x50}, std::byte{0x4e}, std::byte{0x47}};

        /// @brief Sphere of radius 5 mm as a design-agent program snippet.
        /// The template document drives the model through its root function (ID: 3), which exposes
        /// the named outputs "color" and "shape", so a snippet has to keep that signature.
        constexpr char const * const kSphereSnippet =
          "// Function: main (ID: 3) [root]\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.1, 0.2, 1.0);\n"
          "  shape = length(pos) - 5.0;\n"
          "}\n";

        /// @brief Root program of a 1 mm sphere, used to verify the geometry gates reject wrong sizes
        constexpr char const * const kTinySphereSnippet =
          "// Function: main (ID: 3) [root]\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.1, 0.2, 1.0);\n"
          "  shape = length(pos) - 3.0;\n"
          "}\n";

        /// @brief Scripts the design-graph ceremony the finish_design gate requires
        void pushSphereCeremony(ScriptedProvider & provider)
        {
            provider.turns.push(CompletionResponse{
              "Modelling the sphere.",
              {ToolCall{"t1", "set_program_snippet", {{"snippet", kSphereSnippet}}},
               ToolCall{"t2", "add_function", {{"name", "Body"}, {"type", "component"}}},
               ToolCall{"t3", "create_variant", {{"nodeId", "body"}, {"name", "Sphere"}}},
               ToolCall{"t4", "search_library_items", {{"query", "sphere"}}},
               ToolCall{"t5", "import_library_item", {{"category", "primitives"}, {"name", "sphere"}}},
               ToolCall{"t6", "capture_viewport", {{"width", 128}, {"height", 128}}},
               ToolCall{"t7", "totally_missing_tool", nlohmann::json::object()},
               ToolCall{"t8",
                        "create_configuration",
                        {{"name", "Concept A"}, {"selectedVariants", {{"body", "var_1"}}}}},
               ToolCall{"t9", "activate_configuration", {{"configurationId", "cfg_1"}}},
               ToolCall{"t10", "finish_design", nlohmann::json::object()}},
              "tool_calls",
              true,
              ""});
        }

        /// @brief Writes a binary STL of the given triangle soup; empty path on failure
        std::string writeBinaryStl(std::string const & name,
                                   std::vector<std::array<float, 3>> const & tris)
        {
            std::filesystem::path const path =
              std::filesystem::temp_directory_path()
              / (name + "_"
                 + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + ".stl");
            std::FILE * out = std::fopen(path.string().c_str(), "wb");
            if (out == nullptr)
            {
                return {};
            }
            char header[80] = {};
            std::fwrite(header, 1, 80, out);
            auto const count = static_cast<std::uint32_t>(tris.size() / 3u);
            std::fwrite(&count, 4, 1, out);
            for (std::size_t i = 0; i + 2 < tris.size(); i += 3)
            {
                float normal[3] = {0.0f, 0.0f, 0.0f};
                std::fwrite(normal, 4, 3, out);
                for (std::size_t v = 0; v < 3u; ++v)
                {
                    std::fwrite(tris[i + v].data(), 4, 3, out);
                }
                std::uint16_t attribute = 0;
                std::fwrite(&attribute, 2, 1, out);
            }
            std::fclose(out);
            return path.string();
        }

        /// @brief Closed box triangle soup; `inward` flips the winding, which turns it into a cavity
        std::vector<std::array<float, 3>>
        boxTriangles(std::array<float, 3> const & lo,
                     std::array<float, 3> const & hi,
                     bool inward = false)
        {
            std::array<std::array<float, 3>, 8> const v = {{
              {lo[0], lo[1], lo[2]}, {hi[0], lo[1], lo[2]}, {hi[0], hi[1], lo[2]},
              {lo[0], hi[1], lo[2]}, {lo[0], lo[1], hi[2]}, {hi[0], lo[1], hi[2]},
              {hi[0], hi[1], hi[2]}, {lo[0], hi[1], hi[2]}}};
            std::array<std::array<int, 3>, 12> const faces = {{
              {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7}, {0, 1, 5}, {0, 5, 4},
              {1, 2, 6}, {1, 6, 5}, {2, 3, 7}, {2, 7, 6}, {3, 0, 4}, {3, 4, 7}}};
            std::vector<std::array<float, 3>> tris;
            tris.reserve(faces.size() * 3u);
            for (auto const & face : faces)
            {
                std::array<std::array<float, 3>, 3> const tri
                  = {v[static_cast<std::size_t>(face[0])],
                     v[static_cast<std::size_t>(face[1])],
                     v[static_cast<std::size_t>(face[2])]};
                for (std::size_t k = 0; k < 3u; ++k)
                {
                    tris.push_back(tri[inward ? 2u - k : k]);
                }
            }
            return tris;
        }

        /// @brief One benchmark task by id; empty when unknown
        agent::bench::AgentBenchTask findBenchTask(std::string const & id)
        {
            for (auto const & task : agent::bench::allBenchTasks())
            {
                if (task.id == id)
                {
                    return task;
                }
            }
            return {};
        }

        /// @brief Facts of a plausible 3x4 brick with overridable section measurements
        agent::bench::GeometryFacts brickFacts()
        {
            agent::bench::GeometryFacts facts;
            facts.meshValid = true;
            facts.triangleCount = 50000u;
            facts.meshMin = {0.0, 0.0, 0.0};
            // 11.4 high (axis 0), 24 x 32 footprint
            facts.meshMax = {11.4, 24.0, 32.0};
            facts.volumeMm3 = 4000.0;
            facts.updateDerivedFacts();
            facts.sections[0][0].islandCount = 12;   // studded end
            facts.sections[0][2].islandCount = 5;    // underside wall plus tubes
            facts.sections[0][1].netAreaMm2 = 150.0; // wall ring plus tubes at mid-height
            return facts;
        }
    } // namespace

    TEST(AgentBenchGeometry, SignedVolumeOfBoxMesh_ReportsBoxVolumeAndBBox)
    {
        // Arrange: cube from 0..10 mm written as binary STL (12 triangles, closed and consistently wound)
        std::string const path
          = writeBinaryStl("agent_bench_box", boxTriangles({0, 0, 0}, {10, 10, 10}));
        ASSERT_FALSE(path.empty());

        // Act
        auto const facts = agent::bench::measureStl(path);
        std::remove(path.c_str());

        // Assert
        EXPECT_TRUE(facts.meshValid) << facts.error;
        EXPECT_EQ(facts.triangleCount, 12u);
        EXPECT_NEAR(facts.volumeMm3, 1000.0, 1.0e-6);
        EXPECT_NEAR(facts.axisSpans()[0], 10.0, 1.0e-6);
    }

    TEST(AgentBenchGeometry, SectionOfBox_ReportsFullAreaAndOneIsland)
    {
        // Arrange
        std::string const path
          = writeBinaryStl("agent_bench_section_box", boxTriangles({0, 0, 0}, {10, 10, 10}));
        ASSERT_FALSE(path.empty());

        // Act
        auto const facts = agent::bench::measureStl(path, /*measureSections=*/true);
        std::remove(path.c_str());

        // Assert: the middle of every axis cuts the full 10x10 face
        ASSERT_TRUE(facts.meshValid) << facts.error;
        for (auto const & axisSections : facts.sections)
        {
            EXPECT_NEAR(axisSections[1].netAreaMm2, 100.0, 1.0e-6);
            EXPECT_EQ(axisSections[1].islandCount, 1u);
            EXPECT_EQ(axisSections[1].openChainCount, 0u);
        }
    }

    TEST(AgentBenchGeometry, SectionOfHollowBox_ReportsWallAreaAndTwoIslands)
    {
        // Arrange: 10 mm cube with a 6 mm cavity, wound inward so it is a hole in the material
        auto tris = boxTriangles({0, 0, 0}, {10, 10, 10});
        auto const cavity = boxTriangles({2, 2, 2}, {8, 8, 8}, /*inward=*/true);
        tris.insert(tris.end(), cavity.begin(), cavity.end());
        std::string const path = writeBinaryStl("agent_bench_section_hollow", tris);
        ASSERT_FALSE(path.empty());

        // Act
        auto const facts = agent::bench::measureStl(path, /*measureSections=*/true);
        std::remove(path.c_str());

        // Assert: mid-height is the outer square minus the cavity, two contours; 1 mm inside
        // the end the cavity has not started yet, so it is one solid face.
        ASSERT_TRUE(facts.meshValid) << facts.error;
        EXPECT_NEAR(facts.sections[2][1].netAreaMm2, 100.0 - 36.0, 1.0e-6);
        EXPECT_EQ(facts.sections[2][1].islandCount, 2u);
        EXPECT_NEAR(facts.sections[2][0].netAreaMm2, 100.0, 1.0e-6);
        EXPECT_EQ(facts.sections[2][0].islandCount, 1u);
    }

    TEST(AgentBenchGeometry, WrongSizeModel_FailsSpanGate)
    {
        agent::bench::GeometryFacts facts;
        facts.meshValid = true;
        facts.triangleCount = 5000u;
        facts.volumeMm3 = 523.6;
        facts.meshMin = {-5.0, -5.0, -5.0};
        facts.meshMax = {5.0, 5.0, 9.0};

        auto const task = [&] {
            for (auto const & t : agent::bench::defaultBenchTasks())
            {
                if (t.id == "sphere_r5")
                {
                    return t;
                }
            }
            return agent::bench::AgentBenchTask{};
        }();

        auto const checks = agent::bench::evaluateGeometry(task, facts);
        EXPECT_FALSE(agent::bench::geometryPassed(checks));
        auto const failed = std::any_of(checks.begin(), checks.end(), [](auto const & c) {
            return !c.passed && c.name == "max_span_mm";
        });
        EXPECT_TRUE(failed);
    }

    TEST(AgentBenchGeometry, ReorientedBrick_SpanGatesMatchRegardlessOfAxis)
    {
        // Arrange: a correct 3x4 brick (24 x 32 x 11.4 mm) that the agent stood up on its side
        auto const facts = brickFacts();
        auto const task = findBenchTask("lego_brick_3x4");

        // Act
        auto const checks = agent::bench::evaluateGeometry(task, facts);

        // Assert
        EXPECT_TRUE(agent::bench::geometryPassed(checks))
          << agent::bench::checksToJson(checks).dump();
    }

    TEST(AgentBenchGeometry, StudlessBrick_FailsStudSectionGate)
    {
        // Arrange: hollow brick, but with a flat top
        auto facts = brickFacts();
        facts.sections[0][0].islandCount = 1;
        auto const task = findBenchTask("lego_brick_3x4");

        // Act
        auto const checks = agent::bench::evaluateGeometry(task, facts);

        // Assert
        EXPECT_FALSE(agent::bench::geometryPassed(checks));
        auto const failed = std::any_of(checks.begin(), checks.end(), [](auto const & c) {
            return !c.passed && c.name == "stud_section_islands";
        });
        EXPECT_TRUE(failed) << agent::bench::checksToJson(checks).dump();
    }

    TEST(AgentBenchGeometry, BrickWithFullMidSection_FailsCavityGate)
    {
        // Arrange: studded, but the body is solid at mid-height
        auto facts = brickFacts();
        facts.sections[0][1].netAreaMm2 = 24.0 * 32.0;
        auto const task = findBenchTask("lego_brick_3x4");

        // Act
        auto const checks = agent::bench::evaluateGeometry(task, facts);

        // Assert
        EXPECT_FALSE(agent::bench::geometryPassed(checks));
        auto const failed = std::any_of(checks.begin(), checks.end(), [](auto const & c) {
            return !c.passed && c.name == "mid_section_fill";
        });
        EXPECT_TRUE(failed) << agent::bench::checksToJson(checks).dump();
    }

    TEST(AgentBenchGeometry, NoTaskGatesOnTriangleCount)
    {
        // Arrange: any measurable facts; only the emitted check names matter
        agent::bench::GeometryFacts facts;
        facts.meshValid = true;
        facts.meshMin = {0.0, 0.0, 0.0};
        facts.meshMax = {10.0, 10.0, 10.0};
        facts.volumeMm3 = 500.0;
        facts.updateDerivedFacts();

        // Act / Assert
        for (auto const & task : agent::bench::allBenchTasks())
        {
            for (auto const & check : agent::bench::evaluateGeometry(task, facts))
            {
                EXPECT_NE(check.name, "triangle_count") << task.id;
            }
        }
    }

    TEST(AgentBenchGeometry, SolidBrickWithoutCavity_FailsFillGate)
    {
        // Arrange: correct brick outer size, but built as one solid block
        agent::bench::GeometryFacts facts;
        facts.meshValid = true;
        facts.triangleCount = 50000u;
        facts.volumeMm3 = 11.4 * 24.0 * 32.0;
        facts.meshMin = {0.0, 0.0, 0.0};
        facts.meshMax = {11.4, 24.0, 32.0};
        facts.updateDerivedFacts();

        auto const task = [&] {
            for (auto const & t : agent::bench::defaultBenchTasks())
            {
                if (t.id == "lego_brick_3x4")
                {
                    return t;
                }
            }
            return agent::bench::AgentBenchTask{};
        }();

        // Act
        auto const checks = agent::bench::evaluateGeometry(task, facts);

        // Assert
        EXPECT_FALSE(agent::bench::geometryPassed(checks));
        auto const failed = std::any_of(checks.begin(), checks.end(), [](auto const & c) {
            return !c.passed && c.name == "fill_fraction";
        });
        EXPECT_TRUE(failed) << agent::bench::checksToJson(checks).dump();
    }

    TEST(AgentBenchJudge, ValidVerdictJson_ParsesPassesAndIssues)
    {
        auto const parsed = agent::bench::AgentBenchJudge::extractJson(
          R"(Here you go: {"passes": false, "confidence": 0.7, "observed": "a cube", "issues": ["not round"]} thanks)");
        ASSERT_TRUE(parsed.is_object());
        EXPECT_EQ(parsed["passes"], false);
        EXPECT_NEAR(parsed["confidence"].get<double>(), 0.7, 1.0e-9);
        EXPECT_EQ(parsed["issues"].size(), 1u);
    }

    TEST(AgentBenchJudge, GarbageAnswer_LeavesVerdictUnavailable)
    {
        AgentBenchJudge judge{std::make_unique<ScriptedJudge>("I think it looks fine."), 64u};
        auto const verdict = judge.judge(agent::bench::defaultBenchTasks()[0], {kFakePng});
        EXPECT_FALSE(verdict.available);
        EXPECT_FALSE(verdict.passes);
        EXPECT_FALSE(verdict.error.empty());
    }

    TEST(AgentBenchJudge, JudgeCallIsToolless_AndReceivesEveryView)
    {
        auto scripted = std::make_unique<ScriptedJudge>(
          R"({"passes": true, "confidence": 0.9, "observed": "sphere", "issues": []})");
        auto * raw = scripted.get();
        AgentBenchJudge judge{std::move(scripted), 64u};
        auto const verdict = judge.judge(agent::bench::defaultBenchTasks()[0], {kFakePng, kFakePng});

        EXPECT_TRUE(verdict.available);
        EXPECT_TRUE(verdict.passes);
        EXPECT_EQ(raw->seenTools, 0u);
        EXPECT_EQ(raw->seenImages, 2u);
        EXPECT_EQ(judge.totalUsage().outputTokens, 7);
    }

    TEST(AgentBenchJudge, JudgeCall_IncludesOrthographicScaleMetadata)
    {
        auto scripted = std::make_unique<ScriptedJudge>(
          R"({"passes": true, "confidence": 0.9, "observed": "sphere", "issues": []})");
        auto * raw = scripted.get();
        AgentBenchJudge judge{std::move(scripted), 64u};
        std::vector<std::pair<std::string, nlohmann::json>> const framing{
          {"front", {{"projection", "orthographic"}, {"mmPerPixel", 0.125}}}};

        auto const verdict = judge.judge(agent::bench::defaultBenchTasks()[0], {kFakePng}, framing);

        EXPECT_TRUE(verdict.available);
        EXPECT_NE(raw->seenText.find("mmPerPixel"), std::string::npos);
        EXPECT_NE(raw->seenText.find("front"), std::string::npos);
    }

    TEST(AgentBenchMetrics, CollectFrom_FoldsToolFailuresAndLibraryUsage)
    {
        // Arrange: a host-less event stream is enough for the collector itself
        agent::bench::AgentBenchMetricsCollector collector{"unit"};
        collector.record(ToolCallStartedEvent{"c1", "import_library_item", {{"category", "primitives"}, {"name", "sphere"}}});
        collector.record(ToolCallCompletedEvent{"c1", "import_library_item", nlohmann::json{{"success", true}}, true});
        collector.record(ToolCallStartedEvent{"c2", "import_library_item", {{"category", "primitives"}, {"name", "sphere"}}});
        collector.record(ToolCallCompletedEvent{"c2", "import_library_item", nlohmann::json{{"success", true}}, true});
        collector.record(ToolCallStartedEvent{"c3", "set_program_snippet", nlohmann::json::object()});
        collector.record(ToolCallCompletedEvent{"c3",
                                               "set_program_snippet",
                                               {{"success", false}, {"error", "bad snippet"}},
                                               false});
        collector.record(ToolCallStartedEvent{"c4", "no_such_tool", nlohmann::json::object()});
        collector.record(ToolCallCompletedEvent{"c4",
                                               "no_such_tool",
                                               {{"success", false}, {"error", "Unknown tool: no_such_tool"}},
                                               false});

        auto const & metrics = collector.metrics();
        EXPECT_EQ(metrics.toolCalls, 4u);
        EXPECT_EQ(metrics.toolFailures, 2u);
        EXPECT_EQ(metrics.unknownToolCalls, 1u);
        EXPECT_EQ(metrics.libraryImports, 1u) << "Repeated imports of one entry count once";
        EXPECT_EQ(metrics.perTool.at("set_program_snippet").failures, 1u);
        EXPECT_EQ(metrics.toJson()["taskId"], "unit");
    }

    /**
     * @brief Drives the whole harness with a scripted provider: real design tools, real geometry
     * measurement, real report writing - but no LLM.
     */
    TEST(AgentBenchHarness, ScriptedSphereCeremony_CompletesAndIsMeasured)
    {
        // Arrange
        BenchRunConfig config;
        config.renderWidth = 96;
        UserLibrarySandbox sandbox{std::filesystem::temp_directory_path()
                                   / "gladius_agent_bench_selftest_library"};
        HeadlessAgentHost host{config};
        auto const availability = host.initialize();
        if (!availability.available)
        {
            GTEST_SKIP() << availability.reason;
        }
        ASSERT_GT(host.toolCount(), 20u);

        ScriptedProvider provider;
        provider.scriptedUsage = TokenUsage{500, 40, 0, 0};
        pushSphereCeremony(provider);

        auto const outputDir = std::filesystem::temp_directory_path() / "gladius_agent_bench_selftest";
        AgentBenchReport report{config, outputDir};
        auto const task = [&] {
            for (auto const & t : defaultBenchTasks())
            {
                if (t.id == "sphere_r5")
                {
                    return t;
                }
            }
            return AgentBenchTask{};
        }();

        auto judge = std::make_unique<ScriptedJudge>(
          R"({"passes": true, "confidence": 0.8, "observed": "a round solid sphere", "issues": []})");

        // Act
        auto const record = report.runTask(host, task, std::make_unique<ScriptedProvider>(std::move(provider)),
                                           std::move(judge));

        // Assert: agent reached finish_design through the design-graph ceremony
        EXPECT_TRUE(record.metrics.agentCompleted) << record.metrics.agentError;
        EXPECT_EQ(record.metrics.modelTurns, 1u);
        EXPECT_EQ(record.metrics.toolCalls, 10u);
        EXPECT_EQ(record.metrics.toolFailures, 1u) << "Only the intentionally missing tool fails: "
                                       << record.metrics.toJson().dump();
        EXPECT_EQ(record.metrics.unknownToolCalls, 1u);
        EXPECT_EQ(record.metrics.viewportCaptures, 1u);
        EXPECT_EQ(record.metrics.librarySearches, 1u);
        EXPECT_EQ(record.metrics.libraryImports, 1u);
        EXPECT_EQ(record.metrics.designGraphMutations, 5u);
        EXPECT_EQ(record.metrics.usage.inputTokens, 500);
        EXPECT_EQ(record.metrics.usage.outputTokens, 40);
        EXPECT_EQ(record.metrics.providerName, "scripted");

        // Assert: geometry gates measured the scripted 5 mm sphere
        EXPECT_TRUE(record.geometry.meshValid) << record.geometry.error;
        EXPECT_NEAR(record.geometry.volumeMm3, 523.6, 60.0);
        EXPECT_TRUE(record.geometryPassed()) << record.geometry.toJson().dump();

        // Assert: verdict requires both judge and geometry
        EXPECT_TRUE(record.judge.available);
        EXPECT_TRUE(record.judge.passes);
        EXPECT_TRUE(record.taskPassed());
        EXPECT_EQ(record.judge.usage.outputTokens, 7);

        auto const resultsPath = report.write();
        std::ifstream in{resultsPath};
        ASSERT_TRUE(in.is_open());
        auto const doc = nlohmann::json::parse(in);
        EXPECT_EQ(doc["summary"]["passed"], 1);
        EXPECT_EQ(doc["runs"][0]["taskId"], "sphere_r5");

        // Assert: the same run is traceable, and the aggregate agrees with the counters
        ASSERT_TRUE(record.profile.has_value());
        EXPECT_EQ(record.profile->turns, record.metrics.modelTurns);
        EXPECT_EQ(record.profile->toolCalls, record.metrics.toolCalls);
        EXPECT_EQ(record.profile->failedToolCalls, record.metrics.toolFailures);
        EXPECT_GT(record.profile->harnessMs, 0) << "export, render and judge must be spans";
        EXPECT_GT(record.profile->totalPromptTokens, 0);
        auto const & traceJson = doc["runs"][0]["trace"];
        EXPECT_EQ(traceJson["path"], record.tracePath);
        EXPECT_GT(traceJson["profile"]["timeSplit"]["harnessMs"].get<std::int64_t>(), 0);
        EXPECT_TRUE(traceJson["profile"].contains("context"));

        std::error_code ec;
        EXPECT_TRUE(std::filesystem::exists(record.tracePath, ec)) << record.tracePath;
        auto const timeline = outputDir / "sphere_r5" / "timeline.json";
        EXPECT_TRUE(std::filesystem::exists(timeline, ec)) << timeline;

        std::ifstream traceIn{record.tracePath};
        std::vector<std::string> types;
        std::vector<std::string> phaseNames;
        std::string line;
        while (std::getline(traceIn, line))
        {
            if (line.empty())
            {
                continue;
            }
            auto const parsed = nlohmann::json::parse(line);
            types.push_back(parsed["type"].get<std::string>());
            if (parsed["type"] == "phase")
            {
                phaseNames.push_back(parsed["name"].get<std::string>());
            }
        }
        auto const hasType = [&](std::string const & type)
        { return std::find(types.begin(), types.end(), type) != types.end(); };
        auto const hasPhase = [&](std::string const & name)
        { return std::find(phaseNames.begin(), phaseNames.end(), name) != phaseNames.end(); };
        EXPECT_TRUE(hasType("run_meta"));
        EXPECT_TRUE(hasType("turn"));
        EXPECT_TRUE(hasType("tool_call"));
        for (auto const & phase : {"seed_document", "export_stl", "measure_mesh", "save_document",
                                   "render:isometric", "judge"})
        {
            EXPECT_TRUE(hasPhase(phase)) << phase << " missing from "
                                         << nlohmann::json(phaseNames).dump();
        }
        std::filesystem::remove_all(outputDir, ec);
    }

    TEST(AgentBenchHarness, HierarchicalTopology_DispatchesComponentAgentsAndReportsEffectiveMode)
    {
        BenchRunConfig config;
        config.topology = "hierarchical";
        UserLibrarySandbox sandbox{std::filesystem::temp_directory_path()
                                   / "gladius_agent_bench_hierarchical_library"};
        HeadlessAgentHost host{config};
        auto const availability = host.initialize();
        if (!availability.available)
        {
            GTEST_SKIP() << availability.reason;
        }

        // The session shares one role provider between requirements and decomposition.
        auto decompositionProvider = std::make_unique<ScriptedProvider>("decomposition");
        decompositionProvider->turns.push(CompletionResponse{
          "Record the requirement and its acceptance check.",
          {ToolCall{"r1",
                    "add_requirement",
                    {{"category", "geometry"}, {"description", "sphere R=5 mm"}, {"mandatory", true}}},
           ToolCall{"r2",
                    "create_todo_list",
                    {{"items", {{{"title", "Acceptance"}, {"checklist", {"renders"}}}}}}},
           ToolCall{"r3", "report_subtask", {{"summary", "requirements done"}}}},
          "tool_calls",
          true,
          ""});
        decompositionProvider->turns.push(CompletionResponse{
          "Create a component for the design.",
          {ToolCall{"d1",
                      "add_function",
                      {{"name", "Body"},
                       {"type", "component"},
                       {"addressedRequirements", {"req_1"}}}}},
          "tool_calls",
          true,
          ""});
        decompositionProvider->turns.push(CompletionResponse{
          "Give it a variant and a scoped check.",
          {ToolCall{"d2", "create_variant", {{"nodeId", "body"}, {"name", "Sphere"}}},
           ToolCall{"d3",
                    "add_todo_item",
                    {{"title", "Leaf acceptance"},
                     {"checklist",
                      {{{"label", "renders"},
                        {"kind", "renderability"},
                        {"scopeNodeId", "body"}}}}}},
           ToolCall{"d4", "report_subtask", {{"summary", "decomposition done"}}}},
          "tool_calls",
          true,
          ""});
        std::size_t componentProviderCalls = 0;
        auto const componentProviderFactory = [&componentProviderCalls]()
        {
            ++componentProviderCalls;
            return std::make_unique<ScriptedProvider>("component");
        };

        auto const result = host.runTask(defaultBenchTasks().front(),
                                         std::move(decompositionProvider),
                                         componentProviderFactory);

        EXPECT_EQ(result.effectiveTopology, "hierarchical");
        EXPECT_GT(componentProviderCalls, 0u);
        EXPECT_GT(result.subAgentRuns, 0u);
        EXPECT_FALSE(result.completed) << "The scripted component deliberately omits report_component";
        EXPECT_NE(result.error.find("body failed review"), std::string::npos) << result.error;
        EXPECT_TRUE(result.perRoleTurns.contains("requirements"));
        EXPECT_TRUE(result.perRoleTurns.contains("decomposition"));
        EXPECT_TRUE(result.perRoleTurns.contains("component"));

        AgentBenchMetricsCollector collector{"hierarchical_dispatch"};
        collector.collectFrom(host, result, 0u);
        EXPECT_EQ(collector.metrics().effectiveTopology, "hierarchical");
        EXPECT_EQ(collector.metrics().subAgentRuns, result.subAgentRuns);
    }

    TEST(AgentBenchHarness, HierarchicalTopology_TrivialPrimitive_AssignsOnlyTheActiveVariant)
    {
        // Arrange: one leaf offering two principles, with the detailed one selected
        BenchRunConfig config;
        config.topology = "hierarchical";
        UserLibrarySandbox sandbox{std::filesystem::temp_directory_path()
                                   / "gladius_agent_bench_active_variant_library"};
        HeadlessAgentHost host{config};
        auto const availability = host.initialize();
        if (!availability.available)
        {
            GTEST_SKIP() << availability.reason;
        }

        // The session shares one role provider between the requirements and decomposition phases.
        std::vector<std::string> roleRequests;
        auto roleProvider = std::make_unique<ScriptedProvider>("role");
        roleProvider->setRequestLog(&roleRequests);
        roleProvider->turns.push(CompletionResponse{
          "Record the requirement and its acceptance check.",
          {ToolCall{"r1",
                    "add_requirement",
                    {{"category", "geometry"},
                     {"description", "sphere R=12.34 mm"},
                     {"mandatory", true}}},
           ToolCall{"r2",
                    "create_todo_list",
                    {{"items", {{{"title", "Acceptance"}, {"checklist", {"renders"}}}}}}},
           ToolCall{"r3", "report_subtask", {{"summary", "requirements done"}}}},
          "tool_calls",
          true,
          ""});
        roleProvider->turns.push(CompletionResponse{
          "Create the leaf.",
          {ToolCall{"d1",
                      "add_function",
                      {{"name", "Body"},
                       {"type", "component"},
                       {"addressedRequirements", {"req_1"}}}}},
          "tool_calls",
          true,
          ""});
        roleProvider->turns.push(CompletionResponse{
          "Offer two principles, pick the detailed one and scope a check to the leaf.",
          {ToolCall{"d2",
                    "create_variant",
                    {{"nodeId", "body"}, {"name", "Analytic"}, {"fidelity", "detailed"}}},
           ToolCall{"d3",
                    "create_variant",
                    {{"nodeId", "body"}, {"name", "Envelope"}, {"fidelity", "envelope"}}},
           ToolCall{"d4",
                    "create_configuration",
                    {{"name", "Chosen"}, {"selectedVariants", {{"body", "var_1"}}}}},
           ToolCall{"d5",
                    "add_todo_item",
                    {{"title", "Leaf acceptance"},
                     {"checklist",
                      {{{"label", "renders"},
                        {"kind", "renderability"},
                        {"scopeNodeId", "body"}}}}}}},
          "tool_calls",
          true,
          ""});
        roleProvider->turns.push(CompletionResponse{
          "Activate and report.",
          {ToolCall{"d6", "activate_configuration", {{"configurationId", "cfg_1"}}},
           ToolCall{"d7", "report_subtask", {{"summary", "one leaf, one selected variant"}}}},
          "tool_calls",
          true,
          ""});

        std::vector<std::string> componentRequests;
        auto const componentProviderFactory = [&componentRequests]()
        {
            auto provider = std::make_unique<ScriptedProvider>("component");
            provider->setRequestLog(&componentRequests);
            return provider;
        };

        // Act
        auto const result = host.runTask(
          defaultBenchTasks().front(), std::move(roleProvider), componentProviderFactory);

        // Assert: every component agent is told to model the selected variant only
        EXPECT_EQ(result.effectiveTopology, "hierarchical");
        ASSERT_FALSE(componentRequests.empty())
          << result.error << "\n--- last role request ---\n"
          << (roleRequests.empty() ? std::string{"none"} : roleRequests.back().substr(0, 6000));
        std::size_t componentRequestCount = 0;
        for (auto const & text : componentRequests)
        {
            if (text.find("ROLE - COMPONENT DESIGNER:") == std::string::npos)
            {
                continue;
            }
            ++componentRequestCount;
            EXPECT_NE(text.find("Assigned variant: var_1 (Analytic)"), std::string::npos);
            EXPECT_NE(text.find("Implement only this variant"), std::string::npos);
            EXPECT_EQ(text.find("Assigned variant: var_2"), std::string::npos);
        }
        EXPECT_GT(componentRequestCount, 0u);
    }

    TEST(AgentBenchHarness, ScriptedWrongGeometry_FailsGeometryGates)
    {
        // Arrange: same ceremony, but a 1 mm sphere instead of the requested 5 mm
        BenchRunConfig config;
        config.renderWidth = 96;
        UserLibrarySandbox sandbox{std::filesystem::temp_directory_path()
                                   / "gladius_agent_bench_selftest_library2"};
        HeadlessAgentHost host{config};
        auto const availability = host.initialize();
        if (!availability.available)
        {
            GTEST_SKIP() << availability.reason;
        }

        ScriptedProvider provider;
        provider.turns.push(CompletionResponse{
          "Modelling a too-small sphere.",
          {ToolCall{"t1", "set_program_snippet", {{"snippet", kTinySphereSnippet}}},
           ToolCall{"t2", "add_function", {{"name", "Body"}, {"type", "component"}}},
           ToolCall{"t3", "create_variant", {{"nodeId", "body"}, {"name", "Sphere"}}},
           ToolCall{"t4", "create_configuration",
                    {{"name", "A"}, {"selectedVariants", {{"body", "var_1"}}}}},
           ToolCall{"t5", "activate_configuration", {{"configurationId", "cfg_1"}}},
           ToolCall{"t6", "finish_design", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        AgentBenchReport report{config, std::filesystem::temp_directory_path()
                                          / "gladius_agent_bench_selftest2"};
        auto const task = [&] {
            for (auto const & t : defaultBenchTasks())
            {
                if (t.id == "sphere_r5")
                {
                    return t;
                }
            }
            return AgentBenchTask{};
        }();

        // Act
        auto const record = report.runTask(host,
                                           task,
                                           std::make_unique<ScriptedProvider>(std::move(provider)),
                                           std::make_unique<ScriptedJudge>(
                                             R"({"passes": true, "confidence": 0.9, "observed": "sphere", "issues": []})"));

        // Assert: the visual judge is happy, the deterministic gates are not
        EXPECT_TRUE(record.metrics.agentCompleted) << record.metrics.agentError;
        EXPECT_TRUE(record.judge.passes);
        EXPECT_FALSE(record.geometryPassed());
        EXPECT_FALSE(record.taskPassed());
        auto const failed = std::count_if(record.geometryChecks.begin(),
                                          record.geometryChecks.end(),
                                          [](GeometryCheck const & check) { return !check.passed; });
        EXPECT_EQ(failed, 4);
        auto const spans = record.geometry.axisSpans();
        EXPECT_NEAR(spans[0], 6.0, 0.05);
        EXPECT_NEAR(spans[1], 6.0, 0.05);
        EXPECT_NEAR(spans[2], 6.0, 0.05);

        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path{"gladius_agent_bench_selftest2"}, ec);
        std::filesystem::remove_all(std::filesystem::temp_directory_path()
                                      / "gladius_agent_bench_selftest2",
                                    ec);
    }

    TEST(AgentBenchTaskTable, DefaultTasks_AreCompleteAndDistinct)
    {
        auto const tasks = agent::bench::defaultBenchTasks();
        ASSERT_EQ(tasks.size(), 3u);
        for (auto const & task : tasks)
        {
            EXPECT_FALSE(task.id.empty());
            EXPECT_FALSE(task.prompt.empty());
            EXPECT_FALSE(task.judgeRubric.empty());
            EXPECT_FALSE(task.judgeViews.empty());
        }
        EXPECT_EQ(tasks[0].id, "sphere_r5");
        EXPECT_EQ(tasks[1].id, "sphere_gyroid");
        EXPECT_EQ(tasks[2].id, "lego_brick_3x4");
    }

    TEST(AgentBenchTaskTable, LongRunTasks_AreCompleteWithEnabledGates)
    {
        auto const tasks = agent::bench::longRunBenchTasks();
        ASSERT_EQ(tasks.size(), 1u);
        auto const & task = tasks[0];
        EXPECT_EQ(task.id, "cpu_cooler");
        EXPECT_FALSE(task.prompt.empty());
        EXPECT_FALSE(task.judgeRubric.empty());
        EXPECT_GE(task.judgeViews.size(), 3u);
        for (auto const & span : task.geometry.axisSpanMm)
        {
            EXPECT_FALSE(span.isDisabled());
        }
        EXPECT_FALSE(task.geometry.volumeMm3.isDisabled());
        EXPECT_FALSE(task.geometry.fillFraction.isDisabled());
    }

    TEST(AgentBenchTaskFilter, EmptyFilter_SelectsEveryTask)
    {
        agent::bench::BenchRunConfig config;
        EXPECT_TRUE(config.selectsTask("sphere_r5"));
        EXPECT_TRUE(config.selectsTask("cpu_cooler"));
    }

    TEST(AgentBenchTaskFilter, SemicolonAndCommaLists_ParseIds)
    {
        gladius::tests::setEnvironmentVariable("GLADIUS_AGENT_BENCH_TASKS", "sphere_r5; cpu_cooler,wheel_assembly ");
        auto const config = agent::bench::BenchRunConfig::fromEnvironment();
        ASSERT_EQ(config.taskFilter.size(), 3u);
        EXPECT_EQ(config.taskFilter[0], "sphere_r5");
        EXPECT_EQ(config.taskFilter[1], "cpu_cooler");
        EXPECT_EQ(config.taskFilter[2], "wheel_assembly");
        EXPECT_TRUE(config.selectsTask("cpu_cooler"));
        EXPECT_FALSE(config.selectsTask("lego_brick_3x4"));
        gladius::tests::unsetEnvironmentVariable("GLADIUS_AGENT_BENCH_TASKS");
    }

    TEST(AgentBenchHarness, AutoTopology_RoutesSimpleToSingleAndCompoundToHierarchical)
    {
        // Arrange: trivial prompt should take the single-leaf fast path; compound should stay hierarchical
        BenchRunConfig config;
        config.topology = "auto";
        config.renderWidth = 96;
        UserLibrarySandbox sandbox{std::filesystem::temp_directory_path()
                                   / "gladius_agent_bench_autotopo_library"};
        HeadlessAgentHost simpleHost{config};
        auto const availability = simpleHost.initialize();
        if (!availability.available)
        {
            GTEST_SKIP() << availability.reason;
        }

        auto simpleProvider = std::make_unique<ScriptedProvider>();
        simpleProvider->turns.push(CompletionResponse{
          "Done",
          {ToolCall{"t1", "set_program_snippet", {{"snippet", kTinySphereSnippet}}},
           ToolCall{"t2", "finish_design", nlohmann::json::object()}},
          "tool_calls",
          true,
          ""});

        AgentBenchTask simpleTask = defaultBenchTasks().front();
        simpleTask.prompt = "Create a sphere with radius 5 mm.";
        auto const simpleResult = simpleHost.runTask(simpleTask, std::move(simpleProvider));

        EXPECT_EQ(simpleResult.effectiveTopology, "single");
        EXPECT_EQ(simpleResult.subAgentRuns, 0u);

        HeadlessAgentHost compoundHost{config};
        ASSERT_TRUE(compoundHost.initialize().available);
        auto compoundRoleProvider = std::make_unique<ScriptedProvider>("role");
        compoundRoleProvider->turns.push(CompletionResponse{
          "Requirements done.",
          {ToolCall{"r1",
                    "add_requirement",
                    {{"category", "geometry"}, {"description", "Hub and rim"}, {"mandatory", true}}},
           ToolCall{"r2",
                    "create_todo_list",
                    {{"items", {{{"title", "Acceptance"}, {"checklist", {"renders"}}}}}}},
           ToolCall{"r3", "report_subtask", {{"summary", "Requirements ready"}}}},
          "tool_calls",
          true,
          ""});
        compoundRoleProvider->turns.push(CompletionResponse{
          "Add component.",
          {ToolCall{"d1", "add_function", {{"name", "Hub"}, {"type", "component"}}}},
          "tool_calls",
          true,
          ""});
        compoundRoleProvider->turns.push(CompletionResponse{
          "Decomposed.",
          {ToolCall{"d2", "create_variant", {{"nodeId", "hub"}, {"name", "Analytic"}}},
           ToolCall{"d3",
                    "add_todo_item",
                    {{"title", "Leaf acceptance"},
                     {"checklist",
                      {{{"label", "renders"},
                        {"kind", "renderability"},
                        {"scopeNodeId", "hub"}}}}}},
           ToolCall{"d4", "report_subtask", {{"summary", "Decomposed"}}}},
          "tool_calls",
          true,
          ""});
        auto componentProviderFactory = []() -> std::unique_ptr<IAiProvider> {
            return std::make_unique<ScriptedProvider>("component");
        };
        AgentBenchTask compoundTask = defaultBenchTasks().front();
        compoundTask.prompt = "Design a wheel assembly with hub, spokes, and rim.";
        auto const compoundResult = compoundHost.runTask(
          compoundTask, std::move(compoundRoleProvider), componentProviderFactory);

        EXPECT_EQ(compoundResult.effectiveTopology, "hierarchical");
        EXPECT_GT(compoundResult.subAgentRuns, 0u);
    }
} // namespace gladius::agent::bench::tests

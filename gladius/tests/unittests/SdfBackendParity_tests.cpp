#if defined(GLADIUS_ENABLE_OPENCL) && defined(GLADIUS_ENABLE_WEBGPU)

#include "BBox.h"
#include "ComputeContext.h"
#include "Document.h"
#include "EventLogger.h"
#include "ExpressionParser.h"
#include "ImageStackResource.h"
#include "ProgramSnippetApplier.h"
#include "ResourceManager.h"
#include "SpatialMeshResource.h"
#include "compute/AnalyticRenderSceneSnapshotFactory.h"
#include "compute/ComputeCore.h"
#include "compute/ManifoldDualContouringProgram.h"
#include "design/SurfaceInspection.h"
#include "design/TemplateSeed.h"
#include "webgpu/WebGPUSdfEvaluator.h"
#include "webgpu/WebGPUSdfShaderComposer.h"
#include "nodes/Assembly.h"

#if defined(GLADIUS_ENABLE_OPENVDB)
#include <openvdb/openvdb.h>
#endif

#include <gtest/gtest.h>

#include <Eigen/Core>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace gladius::tests
{
    namespace
    {
        struct GyroidFixture
        {
            const char * name;
            const char * path;
        };

                constexpr GyroidFixture GYROID_FIXTURES[] = {
                    {"SimpleGyroid", "testdata/SimpleGyroid.3mf"}};

        [[nodiscard]] bool gpuTestsEnabled()
        {
            return std::getenv("GLADIUS_SKIP_GPU_TESTS") == nullptr &&
                   std::getenv("GLADIUS_RUN_GPU_TESTS") != nullptr &&
                   std::getenv("GLADIUS_RUN_WEBGPU_TESTS") != nullptr;
        }

        [[nodiscard]] std::vector<Eigen::Vector3f> createTestPoints(BoundingBox const & bbox)
        {
            Eigen::Vector3f const minimum{bbox.min.x, bbox.min.y, bbox.min.z};
            Eigen::Vector3f const maximum{bbox.max.x, bbox.max.y, bbox.max.z};
            auto const center = (minimum + maximum) * 0.5f;
            auto const extent = maximum - minimum;
            std::vector<Eigen::Vector3f> points;
            points.reserve(40u);
            points.push_back(minimum);
            points.push_back(maximum);
            points.push_back(center);
            points.push_back(minimum + extent * 0.1f);
            points.push_back(minimum + extent * 0.25f);
            points.push_back(minimum + extent * 0.75f);
            points.push_back(minimum + extent * 0.9f);

            for (int z = 0; z < 3; ++z)
            {
                for (int y = 0; y < 3; ++y)
                {
                    for (int x = 0; x < 3; ++x)
                    {
                        Eigen::Vector3f const fraction{0.125f + 0.375f * static_cast<float>(x),
                                                       0.125f + 0.375f * static_cast<float>(y),
                                                       0.125f + 0.375f * static_cast<float>(z)};
                        points.push_back(minimum + extent.cwiseProduct(fraction));
                    }
                }
            }

            points.push_back(center + Eigen::Vector3f{extent.x() * 0.03125f, 0.0f, 0.0f});
            points.push_back(center - Eigen::Vector3f{0.0f, extent.y() * 0.03125f, 0.0f});
            points.push_back(center + Eigen::Vector3f{0.0f, 0.0f, extent.z() * 0.03125f});
            return points;
        }

        [[nodiscard]] std::vector<std::array<float, 3>> toWebGpuPoints(
          std::vector<Eigen::Vector3f> const & points)
        {
            std::vector<std::array<float, 3>> result;
            result.reserve(points.size());
            for (auto const & point : points)
            {
                result.push_back({point.x(), point.y(), point.z()});
            }
            return result;
        }

        void assertSdfValuesMatch(std::string const & fixture,
                                  std::vector<Eigen::Vector3f> const & points,
                                  std::vector<float> const & openClValues,
                                  std::vector<float> const & webGpuValues)
        {
            ASSERT_EQ(openClValues.size(), points.size());
            ASSERT_EQ(webGpuValues.size(), points.size());

            constexpr float absoluteTolerance = 2.0e-4f;
            constexpr float relativeTolerance = 1.0e-5f;
            for (std::size_t index = 0u; index < points.size(); ++index)
            {
                ASSERT_TRUE(std::isfinite(openClValues[index])) << fixture << " OpenCL value at " << index;
                ASSERT_TRUE(std::isfinite(webGpuValues[index])) << fixture << " WebGPU value at " << index;

                auto const error = std::abs(openClValues[index] - webGpuValues[index]);
                auto const tolerance = absoluteTolerance + relativeTolerance * std::abs(openClValues[index]);
                EXPECT_LE(error, tolerance)
                  << fixture << " point " << index << " (" << points[index].x() << ", "
                  << points[index].y() << ", " << points[index].z() << "): OpenCL="
                  << openClValues[index] << ", WebGPU=" << webGpuValues[index]
                  << ", error=" << error << ", tolerance=" << tolerance;
            }
        }
    }

    class SdfBackendTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            if (!gpuTestsEnabled())
            {
                GTEST_SKIP() << "GPU tests disabled; set GLADIUS_RUN_GPU_TESTS=1 and "
                                "GLADIUS_RUN_WEBGPU_TESTS=1 to enable";
            }

            m_context = std::make_shared<ComputeContext>(EnableGLOutput::disabled);
            if (!m_context->isValid())
            {
                GTEST_SKIP() << "OpenCL context unavailable";
            }
            m_logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        }

        std::shared_ptr<ComputeContext> m_context;
        std::shared_ptr<events::Logger> m_logger;

        void assertImageSamplerParity(bool useVdb);
    };

    class SdfBackendParityTest : public SdfBackendTest,
                                 public ::testing::WithParamInterface<GyroidFixture>
    {
    };

    TEST_F(SdfBackendTest, SurfaceInspector_MatrixArithmetic_MatchesEachBackend)
    {
        Document document(
          std::make_shared<ComputeCore>(m_context, RequiredCapabilities::ComputeOnly, m_logger));
        ASSERT_TRUE(design::seedVolumetricTemplate(&document).success);
        auto const assembly = document.getAssembly();
        auto const model = assembly->findModel(3);
        ASSERT_NE(model, nullptr);
        using nodes::FieldNames;
        auto * product = model->create<nodes::Multiplication>();
        nodes::Matrix4x4 const a{{{{2.f, 0.f, 0.f, 0.f}}, {{1.f, 3.f, 0.f, 0.f}},
                                 {{0.f, 0.f, 1.f, 0.f}}, {{4.f, 0.f, 0.f, 1.f}}}};
        nodes::Matrix4x4 const b{{{{3.f, 1.f, 0.f, 0.f}}, {{0.f, 2.f, 0.f, 0.f}},
                                 {{0.f, 0.f, 1.f, 0.f}}, {{0.f, 3.f, 0.f, 1.f}}}};
        auto const makeMatrix = [&](nodes::Matrix4x4 const & values)
        {
            auto * matrix = model->create<nodes::ConstantMatrix>();
            for (std::size_t column = 0; column < 4; ++column)
            {
                for (std::size_t row = 0; row < 4; ++row)
                {
                    matrix->parameter().at(fmt::format("m{}{}", column, row)).setValue(values[column][row]);
                }
            }
            return matrix;
        };
        auto * left = makeMatrix(a);
        auto * right = makeMatrix(b);
        auto const makeFilledMatrix = [&](float const entry)
        {
            nodes::Matrix4x4 values{};
            for (auto & column : values)
            {
                column.fill(entry);
            }
            return makeMatrix(values);
        };
        auto * hundreds = makeFilledMatrix(100.f);
        auto * negativeThree = makeFilledMatrix(-3.f);
        auto * moduloDivisor = makeFilledMatrix(2.5f);
        auto * minLimit = makeFilledMatrix(3.f);
        auto * maxLimit = makeFilledMatrix(2.f);
        auto * clampLimit = makeFilledMatrix(2.75f);
        // Make the minimum visible on the translation, independently of the clamp.
        minLimit->parameter().at("m30").setValue(2.5f);
        auto * logarithm = model->create<nodes::Log10>();
        auto * ones = makeFilledMatrix(1.f);
        auto * sum = model->create<nodes::Addition>();
        auto * difference = model->create<nodes::Subtraction>();
        auto * quotient = model->create<nodes::Division>();
        auto * minimum = model->create<nodes::Min>();
        auto * maximum = model->create<nodes::Max>();
        auto * clamp = model->create<nodes::Clamp>();
        auto * remainder = model->create<nodes::Fmod>();
        auto * modulo = model->create<nodes::Mod>();
        auto * selected = model->create<nodes::Select>();
        auto * transform = model->create<nodes::MatrixVectorMultiplication>();
        auto * coordinates = model->create<nodes::DecomposeVector>();
        auto const link = [&](nodes::NodeBase & source, auto const & output, nodes::NodeBase & target, auto const & input)
        {
            return model->addLink(source.outputs().at(output).getId(), target.parameter().at(input).getId());
        };
        ASSERT_TRUE(link(*left, FieldNames::Matrix, *product, FieldNames::A));
        ASSERT_TRUE(link(*right, FieldNames::Matrix, *product, FieldNames::B));
        ASSERT_TRUE(link(*hundreds, FieldNames::Matrix, *logarithm, FieldNames::A));
        ASSERT_TRUE(link(*product, FieldNames::Result, *sum, FieldNames::A));
        ASSERT_TRUE(link(*logarithm, FieldNames::Result, *sum, FieldNames::B));
        ASSERT_TRUE(link(*sum, FieldNames::Result, *difference, FieldNames::A));
        ASSERT_TRUE(link(*ones, FieldNames::Matrix, *difference, FieldNames::B));
        ASSERT_TRUE(link(*difference, FieldNames::Result, *quotient, FieldNames::A));
        ASSERT_TRUE(link(*logarithm, FieldNames::Result, *quotient, FieldNames::B));
        ASSERT_TRUE(link(*quotient, FieldNames::Result, *minimum, FieldNames::A));
        ASSERT_TRUE(link(*minLimit, FieldNames::Matrix, *minimum, FieldNames::B));
        ASSERT_TRUE(link(*minimum, FieldNames::Result, *maximum, FieldNames::A));
        ASSERT_TRUE(link(*maxLimit, FieldNames::Matrix, *maximum, FieldNames::B));
        ASSERT_TRUE(link(*maximum, FieldNames::Result, *clamp, FieldNames::A));
        ASSERT_TRUE(link(*ones, FieldNames::Matrix, *clamp, FieldNames::Min));
        ASSERT_TRUE(link(*clampLimit, FieldNames::Matrix, *clamp, FieldNames::Max));
        ASSERT_TRUE(link(*negativeThree, FieldNames::Matrix, *remainder, FieldNames::A));
        ASSERT_TRUE(link(*logarithm, FieldNames::Result, *remainder, FieldNames::B));
        ASSERT_TRUE(link(*remainder, FieldNames::Result, *modulo, FieldNames::A));
        ASSERT_TRUE(link(*moduloDivisor, FieldNames::Matrix, *modulo, FieldNames::B));
        ASSERT_TRUE(link(*quotient, FieldNames::Result, *selected, FieldNames::A));
        ASSERT_TRUE(link(*ones, FieldNames::Matrix, *selected, FieldNames::B));
        ASSERT_TRUE(link(*modulo, FieldNames::Result, *selected, FieldNames::C));
        ASSERT_TRUE(link(*clamp, FieldNames::Result, *selected, FieldNames::D));
        ASSERT_TRUE(link(*selected, FieldNames::Result, *transform, FieldNames::A));
        ASSERT_TRUE(link(*model->getBeginNode(), FieldNames::Pos, *transform, FieldNames::B));
        ASSERT_TRUE(link(*transform, FieldNames::Result, *coordinates, FieldNames::A));
        ASSERT_TRUE(link(*coordinates, FieldNames::X, *model->getEndNode(), FieldNames::Shape));
        ASSERT_NO_THROW(document.refreshModelBlocking());
        ASSERT_FALSE(document.getIssueList().hasErrors());

        auto const core = document.getCore();
        ASSERT_TRUE(core->updateParameterBlocking(*assembly));
        auto const program = core->getProgramManager().getManifoldDualContouringProgram();
        auto const primitives = core->getPrimitives();
        ASSERT_NE(program, nullptr);
        ASSERT_NE(primitives, nullptr);
        auto const flatAssembly = document.getFlatAssembly();
        ASSERT_NE(flatAssembly, nullptr);
        auto const wgsl = compute::AnalyticRenderSceneSnapshotFactory::create(*flatAssembly, 1u);
        ASSERT_TRUE(wgsl.isValid());
        webgpu::WebGPUSdfEvaluator webGpuEvaluator;
        if (!webGpuEvaluator.isAvailable())
        {
            GTEST_SKIP() << "WebGPU device unavailable: " << webGpuEvaluator.getErrorMessage();
        }

        std::vector<Eigen::Vector3f> const samples{{2.f, 1.f, 0.f}, {-1.f, 2.f, 0.f}};
        auto const openCl = program->evaluateSdfBatch(samples, *primitives, 0.f);
        auto const webGpu = webGpuEvaluator.evaluate(
          {.positions = toWebGpuPoints(samples),
           .isoValue = 0.f,
           .shaderSource = webgpu::WebGPUSdfShaderComposer::compose(wgsl.analyticEvaluatorWgsl),
           .parameterValues = wgsl.parameterValues}).values;
        ASSERT_EQ(openCl.size(), samples.size());
        ASSERT_EQ(webGpu.size(), samples.size());
        EXPECT_NEAR(openCl[0], 8.5f, 1.e-5f);
        EXPECT_NEAR(webGpu[0], 10.f, 1.e-5f);

        auto preview = document.getPreviewAssembly();
        ASSERT_NE(preview, nullptr);
        for (auto const backend : {compute::ComputeBackendKind::OpenCL, compute::ComputeBackendKind::WebGPU})
        {
            nodes::InstrumentedCpuVisitor const evaluator{*preview, preview->getAssemblyModelId(), nullptr, backend};
            auto workspace = evaluator.createWorkspace();
            auto const & gpu = backend == compute::ComputeBackendKind::OpenCL ? openCl : webGpu;
            for (std::size_t i = 0; i < samples.size(); ++i)
            {
                auto const & p = samples[i];
                EXPECT_LT(std::abs(evaluator.evaluate({p.x(), p.y(), p.z()}, workspace).distance - gpu[i]), 1.e-5f);
            }
            auto const gradient = evaluator.evaluateGradient({2.f, 1.f, 0.f}, workspace);
            ASSERT_TRUE(gradient);
            EXPECT_FLOAT_EQ(gradient->x, 2.75f);
            EXPECT_FLOAT_EQ(gradient->y, backend == compute::ComputeBackendKind::OpenCL ? 1.5f : 2.f);
            EXPECT_FLOAT_EQ(gradient->z, 1.5f);
        }

        core->setCodeGenerator(CodeGenerator::CommandStream);
        core->refreshProgram(flatAssembly);
        ASSERT_NO_THROW(core->recompileBlockingNoLock());
        ASSERT_TRUE(core->updateParameterBlocking(*assembly));
        auto const streamed = program->evaluateSdfBatch(samples, *primitives, 0.f);
        ASSERT_EQ(streamed.size(), openCl.size());
        for (std::size_t sample = 0; sample < streamed.size(); ++sample)
        {
            EXPECT_LT(std::abs(streamed[sample] - openCl[sample]), 1.e-5f) << sample;
        }
    }

    TEST_F(SdfBackendTest, SurfaceInspector_InverseTransform_MatchesOpenCl)
    {
        Document document(
          std::make_shared<ComputeCore>(m_context, RequiredCapabilities::ComputeOnly, m_logger));
        ASSERT_TRUE(design::seedVolumetricTemplate(&document).success);
        auto const assembly = document.getAssembly();
        auto const model = assembly->findModel(3);
        ASSERT_NE(model, nullptr);
        using nodes::FieldNames;
        auto * inverse = model->create<nodes::Inverse>();
        auto * transform = model->create<nodes::MatrixVectorMultiplication>();
        auto * coordinates = model->create<nodes::DecomposeVector>();
        auto const link = [&](nodes::NodeBase & source, auto const & output, nodes::NodeBase & target, auto const & input)
        {
            return model->addLink(source.outputs().at(output).getId(), target.parameter().at(input).getId());
        };
        nodes::Matrix4x4 const matrix{{{{2.f, 0.f, 0.f, 0.f}}, {{1.f, 3.f, 0.f, 0.f}},
                                     {{0.f, 0.f, 4.f, 0.f}}, {{4.f, -3.f, 0.f, 1.f}}}};
        auto & inverseInput = inverse->parameter().at(FieldNames::A);
        inverseInput.setValue(matrix);
        inverseInput.setInputSourceRequired(false);
        ASSERT_TRUE(link(*inverse, FieldNames::Matrix, *transform, FieldNames::A));
        ASSERT_TRUE(link(*model->getBeginNode(), FieldNames::Pos, *transform, FieldNames::B));
        ASSERT_TRUE(link(*transform, FieldNames::Result, *coordinates, FieldNames::A));
        ASSERT_TRUE(link(*coordinates, FieldNames::X, *model->getEndNode(), FieldNames::Shape));
        ASSERT_NO_THROW(document.refreshModelBlocking());
        ASSERT_FALSE(document.getIssueList().hasErrors());

        auto const core = document.getCore();
        ASSERT_TRUE(core->updateParameterBlocking(*assembly));
        auto const program = core->getProgramManager().getManifoldDualContouringProgram();
        auto const primitives = core->getPrimitives();
        ASSERT_NE(program, nullptr);
        ASSERT_NE(primitives, nullptr);
        std::vector<Eigen::Vector3f> const samples{{9.f, 3.f, 1.f}, {-2.f, 12.f, -1.f}, {4.f, -3.f, 2.f}};
        auto const gpu = program->evaluateSdfBatch(samples, *primitives, 0.f);
        ASSERT_EQ(gpu.size(), samples.size());
        EXPECT_NEAR(gpu[0], 1.5f, 1.e-5f);
        EXPECT_NEAR(gpu[1], -5.5f, 1.e-5f);
        EXPECT_NEAR(gpu[2], 0.f, 1.e-5f);

        auto const snapshot = design::captureSurfaceInspection(document);
        auto workspace = snapshot.evaluator.createWorkspace();
        for (std::size_t i = 0; i < samples.size(); ++i)
        {
            auto const & p = samples[i];
            EXPECT_LT(std::abs(snapshot.evaluator.evaluate({p.x(), p.y(), p.z()}, workspace).distance - gpu[i]),
                      1.e-5f);
        }
    }

    TEST_F(SdfBackendTest, SurfaceInspector_FractionalMath_MatchesEachBackend)
    {
        Document document(
          std::make_shared<ComputeCore>(m_context, RequiredCapabilities::ComputeOnly, m_logger));
        ASSERT_TRUE(design::seedVolumetricTemplate(&document).success);
        ExpressionParser parser;
        auto const report = ProgramSnippetApplier::apply(
          "// Function: main (ID: 3)\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.5, 0.5, 0.5);\n"
          "  float fraction = fract(pos.y);\n"
          "  float selected = select(pos.y, 0.0, fraction, pow(fraction, 2.0));\n"
          "  shape = round(sign(pos.x) * 0.5) + selected + fmod(pos.z, 2.0) + log10(9.5 + pos.x);\n"
          "}\n",
          *document.getAssembly(), parser);
        ASSERT_TRUE(report.isComplete());
        using nodes::FieldNames;
        auto const model = document.getAssembly()->findModel(3);
        ASSERT_NE(model, nullptr);
        auto & shapeInput = model->getEndNode()->parameter().at(FieldNames::Shape);
        auto const source = shapeInput.getSource();
        ASSERT_TRUE(source);
        auto * mix = model->create<nodes::Mix>();
        auto & right = mix->parameter().at(FieldNames::B);
        right.setValue(2.f);
        right.setInputSourceRequired(false);
        auto & ratio = mix->parameter().at(FieldNames::Ratio);
        ratio.setValue(0.25f);
        ratio.setInputSourceRequired(false);
        ASSERT_TRUE(model->addLink(source->portId, mix->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model->addLink(mix->outputs().at(FieldNames::Result).getId(), shapeInput.getId()));
        document.invalidatePrimitiveData();
        ASSERT_NO_THROW(document.refreshModelBlocking());
        ASSERT_FALSE(document.getIssueList().hasErrors());

        auto const core = document.getCore();
        auto const previewSource = core->getProgramManager().getPreviewModelSource();
        EXPECT_NE(previewSource.find("(GETPARAM(0,0)) < (GETPARAM(1,0)) ? (GETPARAM(2,0)) : (GETPARAM(3,0))"),
                  std::string::npos);
        ASSERT_TRUE(core->updateParameterBlocking(*document.getAssembly()));
        auto const openClProgram = core->getProgramManager().getManifoldDualContouringProgram();
        ASSERT_NE(openClProgram, nullptr);
        auto const primitives = core->getPrimitives();
        ASSERT_NE(primitives, nullptr);
        auto const flatAssembly = document.getFlatAssembly();
        ASSERT_NE(flatAssembly, nullptr);
        auto const wgsl = compute::AnalyticRenderSceneSnapshotFactory::create(*flatAssembly, 1u);
        ASSERT_TRUE(wgsl.isValid());
        webgpu::WebGPUSdfEvaluator webGpuEvaluator;
        if (!webGpuEvaluator.isAvailable())
        {
            GTEST_SKIP() << "WebGPU device unavailable: " << webGpuEvaluator.getErrorMessage();
        }

        std::vector<Eigen::Vector3f> const points{{0.5f, -0.25f, -5.25f},
                                                  {-2.5f, 0.125f, 5.25f},
                                                  {1.5f, -0.5f, 3.75f}};
        auto const openCl = openClProgram->evaluateSdfBatch(points, *primitives, 0.f);
        auto const webGpu = webGpuEvaluator.evaluate(
          {.positions = toWebGpuPoints(points),
           .isoValue = 0.f,
           .shaderSource = webgpu::WebGPUSdfShaderComposer::compose(wgsl.analyticEvaluatorWgsl),
           .parameterValues = wgsl.parameterValues}).values;
        ASSERT_EQ(openCl.size(), points.size());
        ASSERT_EQ(webGpu.size(), points.size());
        EXPECT_NEAR(openCl.front(), 1.625f, 1.e-5f);
        EXPECT_NEAR(webGpu.front(), 0.875f, 1.e-5f);

        auto const snapshot = design::captureSurfaceInspection(document);
        auto openClWorkspace = snapshot.evaluator.createWorkspace();
        auto preview = document.getPreviewAssembly();
        ASSERT_NE(preview, nullptr);
        nodes::InstrumentedCpuVisitor const webGpuCpu{
          *preview, preview->getAssemblyModelId(), nullptr, compute::ComputeBackendKind::WebGPU};
        auto webGpuWorkspace = webGpuCpu.createWorkspace();
        for (std::size_t i = 0; i < points.size(); ++i)
        {
            SCOPED_TRACE(i);
            auto const & point = points[i];
            nodes::float3 const position{point.x(), point.y(), point.z()};
            EXPECT_LT(std::abs(snapshot.evaluator.evaluate(position, openClWorkspace).distance - openCl[i]), 1.e-5f);
            EXPECT_LT(std::abs(webGpuCpu.evaluate(position, webGpuWorkspace).distance - webGpu[i]), 1.e-5f);
        }

        core->setCodeGenerator(CodeGenerator::CommandStream);
        core->refreshProgram(flatAssembly);
        ASSERT_NO_THROW(core->recompileBlockingNoLock());
        ASSERT_TRUE(core->updateParameterBlocking(*document.getAssembly()));
        auto const streamed = openClProgram->evaluateSdfBatch(points, *primitives, 0.f);
        ASSERT_EQ(streamed.size(), openCl.size());
        for (std::size_t i = 0; i < streamed.size(); ++i)
        {
            EXPECT_LT(std::abs(streamed[i] - openCl[i]), 1.e-5f) << i;
        }
    }

    TEST_F(SdfBackendTest, SurfaceInspector_ScalarAndVectorMath_MatchesEachBackend)
    {
        std::vector<std::string> const expressions{
          "sin(pos.x) + cos(pos.y) + tan(0.25 * pos.z) + asin(0.25 * pos.x)"
          " + acos(0.25 * pos.y) + atan(pos.z)"
          " + sinh(0.25 * pos.x) + cosh(0.25 * pos.y) + tanh(pos.z)"
          " + exp(0.25 * pos.x) + log(2.0 + pos.y) + log2(3.0 + pos.z)"
          " + log10(4.0 + pos.x) + sqrt(5.0 + pos.x) + abs(pos.y - 0.5)"
          " + length(sin(vec3(pos.x, pos.y, pos.z)))"
          " + dot(cos(vec3(0.25 * pos.x, 0.25 * pos.y, 0.25 * pos.z)), vec3(1.0, 2.0, 3.0))"
          " + length(cross(pos, vec3(0.5, -0.25, 2.0)))"};
        std::vector<Eigen::Vector3f> const points{
          {0.37f, 0.63f, 0.42f}, {1.2f, 0.31f, -0.47f}, {0.43f, 0.27f, 0.61f}};
        std::vector<Eigen::Vector3f> samples;
        constexpr float step = 0.01f;
        for (auto const & point : points)
        {
            samples.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                auto const delta = Eigen::Vector3f::Unit(axis) * step;
                samples.push_back(point + delta);
                samples.push_back(point - delta);
            }
        }
        for (auto const & expression : expressions)
        {
            SCOPED_TRACE(expression);
            Document document(std::make_shared<ComputeCore>(
              m_context, RequiredCapabilities::ComputeOnly, m_logger));
            ASSERT_TRUE(design::seedVolumetricTemplate(&document).success);
            ExpressionParser parser;
            auto const report = ProgramSnippetApplier::apply(
              "// Function: main (ID: 3)\n"
              "(vec3 color, float shape) main_3(vec3 pos) {\n"
              "  color = vec3(0.5, 0.5, 0.5);\n"
              "  shape = " + expression + ";\n"
              "}\n",
              *document.getAssembly(),
              parser);
            ASSERT_TRUE(report.isComplete())
              << (!report.failed.empty() ? report.failed.front().message
                  : !report.skipped.empty() ? report.skipped.front().message
                                            : std::string{"unknown snippet failure"});
            document.invalidatePrimitiveData();
            ASSERT_NO_THROW(document.refreshModelBlocking());
            ASSERT_FALSE(document.getIssueList().hasErrors());

            auto const snapshot = design::captureSurfaceInspection(document);
            auto cpuWorkspace = snapshot.evaluator.createWorkspace();
            auto const core = document.getCore();
            ASSERT_TRUE(core->updateParameterBlocking(*document.getAssembly()));
            auto const openClProgram =
              core->getProgramManager().getManifoldDualContouringProgram();
            ASSERT_NE(openClProgram, nullptr);
            auto const primitives = core->getPrimitives();
            ASSERT_NE(primitives, nullptr);
            auto const flatAssembly = document.getFlatAssembly();
            ASSERT_NE(flatAssembly, nullptr);
            auto const wgsl =
              compute::AnalyticRenderSceneSnapshotFactory::create(*flatAssembly, 1u);
            ASSERT_TRUE(wgsl.isValid());
            webgpu::WebGPUSdfEvaluator webGpuEvaluator;
            if (!webGpuEvaluator.isAvailable())
            {
                GTEST_SKIP() << "WebGPU device unavailable: " << webGpuEvaluator.getErrorMessage();
            }

            auto const openCl = openClProgram->evaluateSdfBatch(samples, *primitives, 0.f);
            auto const webGpu = webGpuEvaluator.evaluate(
              {.positions = toWebGpuPoints(samples),
               .isoValue = 0.f,
               .shaderSource =
                 webgpu::WebGPUSdfShaderComposer::compose(wgsl.analyticEvaluatorWgsl),
               .parameterValues = wgsl.parameterValues})
                                   .values;
            ASSERT_EQ(openCl.size(), samples.size());
            ASSERT_EQ(webGpu.size(), samples.size());
            for (std::size_t sample = 0; sample < points.size(); ++sample)
            {
                SCOPED_TRACE(sample);
                auto const base = sample * 7u;
                auto const & point = points[sample];
                auto const trace = snapshot.evaluator.evaluateInstrumented(
                  {point.x(), point.y(), point.z()}, cpuWorkspace);
                ASSERT_TRUE(trace.gradient);
                Eigen::Vector3f const gradient{
                  trace.gradient->x, trace.gradient->y, trace.gradient->z};
                for (auto const * backend : {&openCl, &webGpu})
                {
                    SCOPED_TRACE(backend == &openCl ? "OpenCL" : "WebGPU");
                    EXPECT_LT(std::abs(backend->at(base) - trace.value.distance), 1.e-5f)
                      << "CPU=" << trace.value.distance << " GPU=" << backend->at(base);
                    Eigen::Vector3f const numerical{
                      backend->at(base + 1) - backend->at(base + 2),
                      backend->at(base + 3) - backend->at(base + 4),
                      backend->at(base + 5) - backend->at(base + 6)};
                    ASSERT_GT(gradient.norm(), 0.f);
                    ASSERT_GT(numerical.norm(), 0.f);
                    EXPECT_LT((gradient.normalized() - numerical.normalized()).norm(), 1.e-4f);
                }
            }
        }
    }

    TEST_F(SdfBackendTest, SurfaceInspector_Sphere_MatchesBackendFieldAndNormalizedGradient)
    {
        Document document(
          std::make_shared<ComputeCore>(m_context, RequiredCapabilities::ComputeOnly, m_logger));
        ASSERT_TRUE(design::seedVolumetricTemplate(&document).success);
        ExpressionParser parser;
        auto const report = ProgramSnippetApplier::apply(
          "// Function: main (ID: 3)\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.5, 0.5, 0.5);\n"
          "  shape = length(pos) - 5.0;\n"
          "}\n",
          *document.getAssembly(), parser);
        ASSERT_TRUE(report.isComplete());
        document.update3mfModel();
        ASSERT_NO_THROW(document.refreshModelBlocking());

        auto const executable = design::captureSurfaceInspection(document);
        auto workspace = executable.evaluator.createWorkspace();
        auto const core = document.getCore();
        ASSERT_TRUE(core->updateParameterBlocking(*document.getAssembly()));
        auto const openClProgram = core->getProgramManager().getManifoldDualContouringProgram();
        ASSERT_NE(openClProgram, nullptr);
        auto const primitives = core->getPrimitives();
        ASSERT_NE(primitives, nullptr);
        auto const flatAssembly = document.getFlatAssembly();
        ASSERT_NE(flatAssembly, nullptr);
        auto const wgsl = compute::AnalyticRenderSceneSnapshotFactory::create(*flatAssembly, 1u);
        ASSERT_TRUE(wgsl.isValid());
        webgpu::WebGPUSdfEvaluator webGpuEvaluator;
        if (!webGpuEvaluator.isAvailable())
        {
            GTEST_SKIP() << "WebGPU device unavailable: " << webGpuEvaluator.getErrorMessage();
        }

        std::vector<Eigen::Vector3f> const points{{5.f, 0.f, 0.f}, {0.f, 5.f, 0.f},
                                                  {0.f, 0.f, 5.f}, {3.f, 4.f, 0.5f}};
        std::vector<Eigen::Vector3f> samples;
        constexpr float step = 0.0625f;
        for (auto const & point : points)
        {
            samples.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                auto const delta = Eigen::Vector3f::Unit(axis) * step;
                samples.push_back(point + delta);
                samples.push_back(point - delta);
            }
        }
        auto const openCl = openClProgram->evaluateSdfBatch(samples, *primitives, 0.0f);
        auto const webGpu = webGpuEvaluator.evaluate(
          {.positions = toWebGpuPoints(samples),
           .isoValue = 0.f,
           .shaderSource = webgpu::WebGPUSdfShaderComposer::compose(wgsl.analyticEvaluatorWgsl),
           .parameterValues = wgsl.parameterValues}).values;
        ASSERT_EQ(openCl.size(), samples.size());
        ASSERT_EQ(webGpu.size(), samples.size());

        for (std::size_t index = 0; index < points.size(); ++index)
        {
            auto const & point = points[index];
            auto const trace = executable.evaluator.evaluateInstrumented(
              {point.x(), point.y(), point.z()}, workspace);
            ASSERT_TRUE(trace.gradient);
            Eigen::Vector3f const gradient{trace.gradient->x, trace.gradient->y, trace.gradient->z};
            ASSERT_GT(gradient.norm(), 0.f);
            for (auto const * backend : {&openCl, &webGpu})
            {
                auto const start = index * 7;
                EXPECT_LT(std::abs(backend->at(start) - trace.value.distance), 1.e-5f);
                Eigen::Vector3f numerical;
                for (Eigen::Index axis = 0; axis < 3; ++axis)
                {
                    auto const positive = start + 1 + 2 * static_cast<std::size_t>(axis);
                    numerical[axis] = (backend->at(positive) - backend->at(positive + 1)) / (2.f * step);
                }
                ASSERT_GT(numerical.norm(), 0.f);
                EXPECT_LT((numerical.normalized() - gradient.normalized()).norm(), 1.e-4f);
            }
        }
    }

    void SdfBackendTest::assertImageSamplerParity(bool const useVdb)
    {
        Document document(
          std::make_shared<ComputeCore>(m_context, RequiredCapabilities::ComputeOnly, m_logger));
        ASSERT_TRUE(design::seedVolumetricTemplate(&document).success);
        auto const assembly = document.getAssembly();
        auto const model = assembly->findModel(3);
        ASSERT_NE(model, nullptr);

        ResourceId const imageId = 42u;
        io::ImageStack stack{imageId};
        io::Image image(io::ImageData{255, 0, 0, 0, 0, 0, 255, 255}, 2u, 1u);
        image.setFormat(io::PixelFormat::RGBA_8BIT);
        stack.push_back(image);
        document.getResourceManager().addResource(ResourceKey{imageId, ResourceType::ImageStack},
                                                   std::move(stack));
#if defined(GLADIUS_ENABLE_OPENVDB)
        if (useVdb)
        {
            openvdb::initialize();
            auto grid = openvdb::FloatGrid::create(-1.f);
            for (int z = 0; z < 2; ++z)
            {
                for (int y = 0; y < 2; ++y)
                {
                    for (int x = 0; x < 2; ++x)
                    {
                        grid->tree().setValueOn({x, y, z}, static_cast<float>(x));
                    }
                }
            }
            document.getResourceManager().addResource(ResourceKey{imageId, ResourceType::Vdb},
                                                       std::move(grid));
        }
#endif
        auto * resource = model->create<nodes::Resource>();
        auto * sampler = model->create<nodes::ImageSampler>();
        resource->parameter().at(nodes::FieldNames::ResourceId).setValue(imageId);
        sampler->parameter().at(nodes::FieldNames::Filter).setValue(
          static_cast<int>(useVdb ? SF_NEAREST : SF_LINEAR));
        for (auto const & axis : {nodes::FieldNames::TileStyleU, nodes::FieldNames::TileStyleV,
                                 nodes::FieldNames::TileStyleW})
        {
            sampler->parameter().at(axis).setValue(static_cast<int>(TTS_CLAMP));
        }
        ASSERT_TRUE(model->addLink(resource->getOutputValue().getId(),
                                   sampler->parameter().at(nodes::FieldNames::ResourceId).getId()));
        ASSERT_TRUE(model->addLink(model->getBeginNode()->outputs().at(nodes::FieldNames::Pos).getId(),
                                   sampler->parameter().at(nodes::FieldNames::UVW).getId()));
        ASSERT_TRUE(model->addLink(sampler->outputs().at(nodes::FieldNames::Alpha).getId(),
                                   model->getEndNode()->parameter().at(nodes::FieldNames::Shape).getId()));
        ASSERT_NO_THROW(sampler->updateMemoryOffsets(document.getGeneratorContext()));
        document.invalidatePrimitiveData();
        ASSERT_NO_THROW(document.refreshModelBlocking());
        ASSERT_FALSE(document.getIssueList().hasErrors());

        auto const executable = design::captureSurfaceInspection(document);
        auto workspace = executable.evaluator.createWorkspace();
        auto const core = document.getCore();
        ASSERT_TRUE(core->updateParameterBlocking(*assembly));
        auto const program = core->getProgramManager().getManifoldDualContouringProgram();
        auto const primitives = core->getPrimitives();
        ASSERT_NE(program, nullptr);
        ASSERT_NE(primitives, nullptr);

        Eigen::Vector3f const point{0.25f, -0.25f, -0.25f};
        if (useVdb)
        {
            nodes::InstrumentedCpuVisitor const denseEvaluator{
              *assembly, assembly->getAssemblyModelId(), &document.getResourceManager(),
              compute::ComputeBackendKind::WebGPU};
            auto denseWorkspace = denseEvaluator.createWorkspace();
            EXPECT_FLOAT_EQ(denseEvaluator.evaluate({point.x(), point.y(), point.z()}, denseWorkspace).distance,
                            0.f);
            EXPECT_FLOAT_EQ(executable.evaluator.evaluate({point.x(), point.y(), point.z()}, workspace).distance,
                            0.25f);
        }
        constexpr float step = 0.0625f;
        std::vector<Eigen::Vector3f> samples{point};
        for (Eigen::Index axis = 0; axis < 3; ++axis)
        {
            auto const delta = Eigen::Vector3f::Unit(axis) * step;
            samples.push_back(point + delta);
            samples.push_back(point - delta);
        }
        auto const values = program->evaluateSdfBatch(samples, *primitives, 0.f);
        ASSERT_EQ(values.size(), samples.size());
        for (std::size_t sample = 0; sample < samples.size(); ++sample)
        {
            auto const & p = samples[sample];
            auto const cpu = executable.evaluator.evaluate({p.x(), p.y(), p.z()}, workspace);
            EXPECT_LT(std::abs(cpu.distance - values[sample]), 1.e-5f);
        }
        auto const gradient =
          executable.evaluator.evaluateGradient({point.x(), point.y(), point.z()}, workspace);
        ASSERT_TRUE(gradient);
        Eigen::Vector3f const cpuGradient{gradient->x, gradient->y, gradient->z};
        Eigen::Vector3f const openClGradient{values[1] - values[2], values[3] - values[4],
                                             values[5] - values[6]};
        ASSERT_GT(cpuGradient.norm(), 0.f);
        ASSERT_GT(openClGradient.norm(), 0.f);
        EXPECT_LT((cpuGradient.normalized() - openClGradient.normalized()).norm(), 1.e-4f);
    }

    TEST_F(SdfBackendTest, SurfaceInspector_DenseImageStack_MatchesOpenClFieldAndNormal)
    {
        assertImageSamplerParity(false);
    }

#if defined(GLADIUS_ENABLE_OPENVDB)
    TEST_F(SdfBackendTest, SurfaceInspector_VdbImage_MatchesOpenClAndUsesDenseDataForWebGpu)
    {
        assertImageSamplerParity(true);
    }
#endif

    TEST_P(SdfBackendParityTest, AnalyticGyroidSdfValuesMatchAcrossBackends)
    {
        auto const fixture = GetParam();
        auto document = std::make_shared<Document>(
          std::make_shared<ComputeCore>(m_context, RequiredCapabilities::ComputeOnly, m_logger));
        ASSERT_TRUE(std::filesystem::exists(fixture.path)) << fixture.path;
        ASSERT_NO_THROW(document->load(fixture.path));
        ASSERT_NO_THROW(document->refreshModelBlocking());

        auto const assembly = document->getAssembly();
        auto const flatAssembly = document->getFlatAssembly();
        ASSERT_NE(assembly, nullptr);
        ASSERT_NE(assembly->assemblyModel(), nullptr);
        ASSERT_NE(flatAssembly, nullptr);
        ASSERT_NE(flatAssembly->assemblyModel(), nullptr);
        auto const core = document->getCore();
        ASSERT_NE(core, nullptr);
        ASSERT_TRUE(core->updateParameterBlocking(*assembly));
        ASSERT_TRUE(core->updateBBox());

        std::size_t spatialMeshCount = 0u;
        for (auto const & [key, resource] : document->getResourceManager().getResourceMap())
        {
            (void)key;
            if (dynamic_cast<SpatialMeshResource *>(resource.get()) != nullptr)
            {
                ++spatialMeshCount;
            }
        }
        ASSERT_EQ(spatialMeshCount, 0u) << fixture.name << " must remain an analytic/no-mesh fixture";

        auto const bbox = core->getBoundingBox();
        ASSERT_TRUE(bbox.has_value());
        auto const points = createTestPoints(*bbox);

        auto const openClProgram = core->getProgramManager().getManifoldDualContouringProgram();
        ASSERT_NE(openClProgram, nullptr);
        auto const primitives = core->getPrimitives();
        ASSERT_NE(primitives, nullptr);
        auto const openClValues = openClProgram->evaluateSdfBatch(points, *primitives, 0.0f);

        auto const snapshot = compute::AnalyticRenderSceneSnapshotFactory::create(*flatAssembly, 1u);
        ASSERT_TRUE(snapshot.isValid());
        std::unique_ptr<webgpu::WebGPUSdfEvaluator> webGpuEvaluator;
        try
        {
            webGpuEvaluator = std::make_unique<webgpu::WebGPUSdfEvaluator>();
        }
        catch (std::exception const & exception)
        {
            GTEST_SKIP() << "WebGPU device unavailable: " << exception.what();
        }
        if (!webGpuEvaluator->isAvailable())
        {
            GTEST_SKIP() << "WebGPU device unavailable: " << webGpuEvaluator->getErrorMessage();
        }

        auto const request = compute::SdfEvaluationRequest{
          .positions = toWebGpuPoints(points),
          .isoValue = 0.0f,
          .shaderSource = webgpu::WebGPUSdfShaderComposer::compose(snapshot.analyticEvaluatorWgsl),
          .parameterValues = snapshot.parameterValues};
        auto const webGpuValues = webGpuEvaluator->evaluate(request).values;

        assertSdfValuesMatch(fixture.name, points, openClValues, webGpuValues);
    }

    INSTANTIATE_TEST_SUITE_P(GyroidFixtures,
                             SdfBackendParityTest,
                             ::testing::ValuesIn(GYROID_FIXTURES),
                             [](auto const & info)
                             { return info.param.name; });
}

#endif

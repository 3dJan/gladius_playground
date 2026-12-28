/// @file MeshSdfBackendParity_tests.cpp
/// @brief Compares signed-distance values computed by the OpenCL and WebGPU
///        mesh SDF implementations on the same mesh payload.
///
/// The OpenCL side evaluates the full sdf.cl dispatch (pure-BVH path, matching
/// what SpatialMeshResource uploads), while the WebGPU side evaluates the WGSL
/// port (mesh_sdf.wgsl) through WebGPUSdfEvaluator. Both must agree on sign
/// and magnitude within a tight tolerance for points inside, outside and near
/// sharp features of the mesh.

#include "BBox.h"
#include "ComputeContext.h"
#include "EventLogger.h"
#include "MeshBVH.h"
#include "MeshPayloadSerializer.h"
#include "SpatialMeshResource.h"
#include "compute/ComputeCore.h"
#include "compute/ManifoldDualContouringProgram.h"
#include "nodes/CpuMeshDistance.h"
#include "webgpu/WebGPUSdfEvaluator.h"
#include "webgpu/WebGPUSdfShaderComposer.h"

#include <gtest/gtest.h>

#include <Eigen/Core>

#include <array>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#if defined(GLADIUS_ENABLE_OPENCL) && defined(GLADIUS_ENABLE_WEBGPU)

namespace gladius::tests
{
    namespace
    {
        void createCubeMesh(std::vector<float4> & vertices, std::vector<TriangleIndices> & indices)
        {
            vertices = {
              {-0.5f, -0.5f, -0.5f, 0.f}, {0.5f, -0.5f, -0.5f, 0.f},  {0.5f, 0.5f, -0.5f, 0.f},
              {-0.5f, 0.5f, -0.5f, 0.f},  {-0.5f, -0.5f, 0.5f, 0.f},  {0.5f, -0.5f, 0.5f, 0.f},
              {0.5f, 0.5f, 0.5f, 0.f},    {-0.5f, 0.5f, 0.5f, 0.f},
            };

            indices = {
              {4, 5, 6}, {4, 6, 7}, {1, 0, 3}, {1, 3, 2},
              {5, 1, 2}, {5, 2, 6}, {0, 4, 7}, {0, 7, 3},
              {7, 6, 2}, {7, 2, 3}, {0, 1, 5}, {0, 5, 4},
            };
        }

        [[nodiscard]] std::vector<Eigen::Vector3f> createTestPoints()
        {
            // Points exercising inside/outside and axis-aligned face proximity.
            return {
                {0.0f, 0.0f, 0.0f},     // deep inside
                {2.0f, 0.0f, 0.0f},     // outside
                {0.45f, 0.0f, 0.0f},    // near +X face, inside
                {0.55f, 0.0f, 0.0f},    // near +X face, outside
                {-0.55f, 0.0f, 0.0f},   // near -X face, outside
                {0.0f, 0.48f, 0.1f},    // near +Y face, inside
                {0.0f, -0.52f, 0.1f},   // near -Y face, outside
                {0.3f, 0.3f, 0.49f},    // near +Z face, inside
                {0.3f, 0.3f, 0.51f},    // near +Z face, outside
                {0.6f, 0.6f, 0.6f},     // diagonal outside near corner
            };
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
    }

    class MeshSdfBackendParityTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            if (std::getenv("GLADIUS_RUN_GPU_TESTS") == nullptr ||
                std::getenv("GLADIUS_RUN_WEBGPU_TESTS") == nullptr)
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

        [[nodiscard]] std::vector<float> evaluateOnOpenCl(
          std::vector<Eigen::Vector3f> const & points,
          SpatialMeshData meshData) const
        {
            MeshSdfEvaluationConfig config{};
            config.method = MeshSdfMethod::PureBVH;
            config.useEarlyExit = false;
            config.inflationDistance = 0.f;
            SpatialMeshResource resource{ResourceKey{2000u, ResourceType::Mesh}, std::move(meshData), config};
            return evaluateOnOpenCl(points, resource);
        }

        [[nodiscard]] std::vector<float> evaluateOnOpenCl(
          std::vector<Eigen::Vector3f> const & points,
          SpatialMeshResource & resource) const
        {
            auto core = std::make_shared<ComputeCore>(
              m_context, RequiredCapabilities::ComputeOnly, m_logger);
            auto primitives = core->getPrimitives();
            EXPECT_NE(primitives, nullptr);

            gladius::compute::ManifoldDualContouringProgram sampler(m_context,
                                                                    core->getResourceContext());
            sampler.setLogger(m_logger);
            sampler.setModelKernel(R"CLC(
    float4 model(float3 pos, PAYLOAD_ARGS)
    {
        float const distance = payload(pos, 0, primitivesSize, PASS_PAYLOAD_ARGS);
        return (float4)(0.0f, 0.0f, 0.0f, distance);
    }
    )CLC");

            auto const & config = resource.evaluationConfig();
            auto & settings = core->getResourceContext()->getRenderingSettings();
            settings.meshInflationDistance = config.inflationDistance;
            settings.flags |= RF_DISABLE_MESH_EARLY_EXIT;
            if (config.method == MeshSdfMethod::FastWindingNumber)
            {
                settings.flags |= RF_USE_MESH_FWN;
                settings.meshFwnBeta = config.fwnBeta;
                settings.meshFwnFarFieldFactor = config.fwnFarFieldFactor;
            }
            else
            {
                settings.flags &= ~RF_USE_MESH_FWN;
            }

            primitives->clear();
            resource.write(*primitives);
            if (auto const params = resource.getVoxelGridBuildParams())
            {
                if (core->buildMeshVoxelGrids({*params}) != 1u)
                {
                    ADD_FAILURE() << "Could not prepare the OpenCL mesh voxel grid";
                    return {};
                }
                resource.markVoxelGridBuilt(primitives->data.getData());
            }
            else
            {
                primitives->write();
            }
            if (config.method == MeshSdfMethod::FastWindingNumber)
            {
                auto const aggregateParams = resource.getFwnAggregateBuildParams();
                if (!aggregateParams ||
                    core->buildMeshFwnAggregates({*aggregateParams}) != 1u)
                {
                    ADD_FAILURE() << "Could not prepare the OpenCL FWN aggregates";
                    return {};
                }
                resource.markFwnAggregatesBuilt(primitives->data.getData());
                if (config.fwnUseSignCache)
                {
                    while (resource.needsSignCacheBuild())
                    {
                        auto const signParams = resource.getSignCacheBuildParams();
                        if (!signParams)
                        {
                            break;
                        }
                        if (core->buildMeshSignCaches({*signParams}) != 1u)
                        {
                            ADD_FAILURE() << "Could not prepare the OpenCL FWN sign cache";
                            return {};
                        }
                        resource.markSignCacheBuildQueued(*signParams,
                                                          primitives->data.getData());
                    }
                    if (resource.needsSignCacheBuild())
                    {
                        ADD_FAILURE() << "OpenCL FWN sign cache did not complete";
                        return {};
                    }
                }
            }

            return sampler.evaluateSdfBatch(points, *primitives, 0.0f);
        }

        [[nodiscard]] std::vector<float> evaluateOnWebGpu(
          std::vector<Eigen::Vector3f> const & points,
          SpatialMeshData const & meshData,
          bool * skipped) const
        {
            *skipped = false;
            std::unique_ptr<webgpu::WebGPUSdfEvaluator> evaluator;
            try
            {
                evaluator = std::make_unique<webgpu::WebGPUSdfEvaluator>();
            }
            catch (std::exception const & exception)
            {
                (void)exception; // availability failure is signalled via *skipped
                *skipped = true;
                return {};
            }
            if (!evaluator->isAvailable())
            {
                *skipped = true;
                return {};
            }

            // Minimal WGSL model: pure signed distance to mesh resource 0.
            std::string const modelEvaluator = R"WGSL(
fn evaluateModel(pos: vec3<f32>) -> vec4<f32> {
    let d = gladiusSignedDistanceToMesh(pos, 0u);
    return vec4<f32>(0.0, 0.0, 0.0, d);
}
)WGSL";

            compute::SdfEvaluationRequest request{
              .positions = toWebGpuPoints(points),
              .isoValue = 0.0f,
              .shaderSource =
                webgpu::WebGPUSdfShaderComposer::composeWithMeshSupport(modelEvaluator),
              .parameterValues = {},
              .meshPayloadTable = {io::serializeSpatialMeshPayload(meshData)}};
            return evaluator->evaluate(request).values;
        }

        std::shared_ptr<ComputeContext> m_context;
        std::shared_ptr<events::Logger> m_logger;
    };

    TEST_F(MeshSdfBackendParityTest, CubeMesh_SignedDistanceMatchesAcrossBackends)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);

        MeshBVHBuilder builder;
        auto const meshData = builder.build(vertices, indices);
        ASSERT_FALSE(meshData.nodes.empty());
        ASSERT_FALSE(meshData.triangles.empty());

        auto const points = createTestPoints();

        auto const openClValues = evaluateOnOpenCl(points, meshData);
        ASSERT_EQ(openClValues.size(), points.size());
        bool skipped = false;
        auto const webGpuValues = evaluateOnWebGpu(points, meshData, &skipped);
        if (skipped)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }
        ASSERT_EQ(webGpuValues.size(), points.size());

        constexpr float absoluteTolerance = 2.0e-4f;
        constexpr float relativeTolerance = 1.0e-4f;
        for (std::size_t index = 0u; index < points.size(); ++index)
        {
            ASSERT_TRUE(std::isfinite(openClValues[index]))
              << "OpenCL value at point " << index;
            ASSERT_TRUE(std::isfinite(webGpuValues[index]))
              << "WebGPU value at point " << index;

            // Sign must match exactly: sign flips are the primary failure mode.
            ASSERT_EQ((openClValues[index] < 0.0f), (webGpuValues[index] < 0.0f))
              << "Sign mismatch at point " << index << " (" << points[index].x() << ", "
              << points[index].y() << ", " << points[index].z() << "): OpenCL="
              << openClValues[index] << ", WebGPU=" << webGpuValues[index];

            auto const error = std::abs(openClValues[index] - webGpuValues[index]);
            auto const tolerance =
              absoluteTolerance + relativeTolerance * std::abs(openClValues[index]);
            EXPECT_LE(error, tolerance)
              << "Point " << index << " (" << points[index].x() << ", " << points[index].y()
              << ", " << points[index].z() << "): OpenCL=" << openClValues[index]
              << ", WebGPU=" << webGpuValues[index] << ", error=" << error;
        }
    }

    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_PureBvhMatchesBackendFieldAndNormal)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        auto const mesh = MeshBVHBuilder{}.build(vertices, indices);
        MeshSdfEvaluationConfig config;
        config.method = MeshSdfMethod::PureBVH;
        SpatialMeshResource const resource{
          ResourceKey{2000u, ResourceType::Mesh}, SpatialMeshData{mesh}, config};
        nodes::CpuMeshDistance const openClCpu{resource, false};
        nodes::CpuMeshDistance const webGpuCpu{resource, true};

        std::array<Eigen::Vector3f, 4> const samples{
          Eigen::Vector3f{0.35f, 0.1f, 0.2f}, Eigen::Vector3f{0.75f, 0.2f, -0.1f},
          Eigen::Vector3f{0.8f, 0.7f, 0.1f}, Eigen::Vector3f{0.8f, 0.7f, 0.65f}};
        constexpr float step = 0.002f;
        std::vector<Eigen::Vector3f> points;
        for (auto const & point : samples)
        {
            points.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                Eigen::Vector3f const delta = step * Eigen::Vector3f::Unit(axis);
                points.emplace_back(point + delta);
                points.emplace_back(point - delta);
            }
        }
        auto const openCl = evaluateOnOpenCl(points, mesh);
        bool skipped = false;
        auto const webGpu = evaluateOnWebGpu(points, mesh, &skipped);
        if (skipped)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }
        ASSERT_EQ(openCl.size(), points.size());
        ASSERT_EQ(webGpu.size(), points.size());
        auto const compare = [&](nodes::CpuMeshDistance const & evaluator, std::vector<float> const & backend)
        {
            for (std::size_t i = 0; i < samples.size(); ++i)
            {
                auto const base = i * 7;
                auto const & point = samples[i];
                auto const [value, dx, dy, dz] = evaluator.evaluate({point.x(), point.y(), point.z()}, true, false);
                EXPECT_LT(std::abs(value - backend[base]), 1.e-5f) << "Sample " << i;
                Eigen::Vector3f const normal{dx, dy, dz};
                Eigen::Vector3f const reference{backend[base + 1] - backend[base + 2],
                                                backend[base + 3] - backend[base + 4],
                                                backend[base + 5] - backend[base + 6]};
                EXPECT_LT((normal.normalized() - reference.normalized()).norm(), 1.e-4f) << "Sample " << i;
            }
        };
        compare(openClCpu, openCl);
        compare(webGpuCpu, webGpu);
    }

    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_VoxelMeshMatchesPreparedOpenClCache)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::VoxelAccelerated;
        config.voxelGridResolution = 8;
        config.inflationDistance = 0.02f;
        SpatialMeshResource resource{ResourceKey{2000u, ResourceType::Mesh},
                                     MeshBVHBuilder{}.build(vertices, indices), config};
        EXPECT_THROW((void) nodes::CpuMeshDistance(resource, false), std::invalid_argument);

        // The first three points share one voxel but have different closest faces.
        std::array<Eigen::Vector3f, 5> const samples{{{0.08f, 0.02f, 0.03f},
                                                     {0.02f, 0.08f, 0.03f},
                                                     {0.02f, 0.03f, 0.08f},
                                                     {0.47f, 0.06f, 0.07f},
                                                     {0.61f, 0.06f, 0.07f}}};
        constexpr float step = 0.001953125f;
        std::vector<Eigen::Vector3f> points;
        for (auto const & point : samples)
        {
            points.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                Eigen::Vector3f const offset = step * Eigen::Vector3f::Unit(axis);
                points.emplace_back(point + offset);
                points.emplace_back(point - offset);
            }
        }
        points.emplace_back(0.f, 0.02f, 0.03f);
        auto const gpu = evaluateOnOpenCl(points, resource);
        ASSERT_EQ(gpu.size(), points.size());
        ASSERT_NE(resource.getVoxelGridSnapshot(), nullptr);
        nodes::CpuMeshDistance const evaluator{resource, false};

        config.method = MeshSdfMethod::PureBVH;
        EXPECT_TRUE(resource.setEvaluationConfig(config));
        EXPECT_EQ(resource.getVoxelGridSnapshot(), nullptr);
        EXPECT_FALSE(resource.getVoxelGridBuildParams());
        nodes::CpuMeshDistance const exact{resource, false};
        auto const pureGpu = evaluateOnOpenCl(points, resource);
        ASSERT_EQ(pureGpu.size(), points.size());
        bool observedCachedTriangle = false;
        for (std::size_t sample = 0; sample < samples.size(); ++sample)
        {
            SCOPED_TRACE(sample);
            auto const base = sample * 7u;
            auto const & p = samples[sample];
            nodes::float3 const point{p.x(), p.y(), p.z()};
            auto const [value, dx, dy, dz] = evaluator.evaluate(point, true, false);
            EXPECT_LT(std::abs(value - gpu[base]), 1.e-5f);
            EXPECT_LT(std::abs(evaluator.evaluate(point, false, true)[0] - std::abs(gpu[base])), 1.e-5f);
            Eigen::Vector3f const normal{dx, dy, dz};
            Eigen::Vector3f const reference{gpu[base + 1] - gpu[base + 2],
                                            gpu[base + 3] - gpu[base + 4],
                                            gpu[base + 5] - gpu[base + 6]};
            ASSERT_GT(reference.norm(), 0.f);
            EXPECT_LT((normal.normalized() - reference.normalized()).norm(), 1.e-4f);
            auto const exactDistance = exact.evaluate(point, false, false)[0];
            EXPECT_LT(std::abs(pureGpu[base] - exactDistance), 1.e-5f);
            if (sample < 3)
            {
                observedCachedTriangle |= std::abs(gpu[base] - pureGpu[base]) > 0.01f;
            }
            else
            {
                EXPECT_LT(std::abs(gpu[base] - exactDistance), 1.e-5f);
            }
        }
        EXPECT_TRUE(observedCachedTriangle);
        auto const boundary = evaluator.evaluate({0.f, 0.02f, 0.03f}, true, false);
        EXPECT_LT(std::abs(boundary[0] - gpu.back()), 1.e-5f);
        EXPECT_TRUE(std::isnan(boundary[1]));
    }

    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_FastWindingNumberMatchesOpenCl)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        auto const mesh = MeshBVHBuilder{}.build(vertices, indices);
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::FastWindingNumber;
        config.fwnBeta = 2.f;
        config.fwnFarFieldFactor = 0.5f;
        config.fwnUseSignCache = true;
        config.inflationDistance = 0.f;
        SpatialMeshResource resource{
          ResourceKey{2001u, ResourceType::Mesh}, SpatialMeshData{mesh}, config};

        std::vector<Eigen::Vector3f> const samples{{0.25f, 0.13f, 0.17f},
                                                     {0.45f, 0.13f, 0.17f},
                                                     {0.57f, 0.13f, 0.17f},
                                                     {0.70f, 0.13f, 0.17f},
                                                     {0.8f, 0.8f, 0.8f}};
        constexpr float step = 0.002f;
        std::vector<Eigen::Vector3f> points;
        for (auto const & point : samples)
        {
            points.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                auto const offset = Eigen::Vector3f::Unit(axis) * step;
                points.push_back(point + offset);
                points.push_back(point - offset);
            }
        }
        auto const gpu = evaluateOnOpenCl(points, resource);
        ASSERT_EQ(gpu.size(), points.size());
        ASSERT_NE(resource.getFwnSnapshot(), nullptr);
        nodes::CpuMeshDistance const cpu{resource, false};
        ASSERT_EQ(cpu.getMode(), nodes::CpuMeshDistance::Mode::FastWindingNumber);
        EXPECT_TRUE(cpu.isUsingFwnSignCache());
        for (std::size_t sample = 0; sample < samples.size(); ++sample)
        {
            SCOPED_TRACE(sample);
            auto const base = sample * 7u;
            auto const & point = samples[sample];
            auto const cpuValue = cpu.evaluate({point.x(), point.y(), point.z()}, true, false);
            EXPECT_LT(std::abs(cpuValue[0] - gpu[base]), 1.e-5f);
            Eigen::Vector3f const cpuGradient{cpuValue[1], cpuValue[2], cpuValue[3]};
            Eigen::Vector3f const numerical{gpu[base + 1] - gpu[base + 2],
                                            gpu[base + 3] - gpu[base + 4],
                                            gpu[base + 5] - gpu[base + 6]};
            ASSERT_GT(cpuGradient.norm(), 0.f);
            ASSERT_GT(numerical.norm(), 0.f);
            EXPECT_LT((cpuGradient.normalized() - numerical.normalized()).norm(), 1.e-4f);
        }
    }

    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_FastWindingNumberWithoutSignCacheMatchesOpenCl)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        auto const mesh = MeshBVHBuilder{}.build(vertices, indices);
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::FastWindingNumber;
        config.fwnBeta = 2.f;
        config.fwnFarFieldFactor = 0.5f;
        config.fwnUseSignCache = false;
        config.inflationDistance = 0.01f;
        SpatialMeshResource resource{
          ResourceKey{2002u, ResourceType::Mesh}, SpatialMeshData{mesh}, config};

        std::vector<Eigen::Vector3f> const samples{{0.25f, 0.13f, 0.17f},
                                                     {0.45f, 0.13f, 0.17f},
                                                     {0.57f, 0.13f, 0.17f},
                                                     {0.70f, 0.13f, 0.17f}};
        constexpr float step = 0.002f;
        std::vector<Eigen::Vector3f> points;
        for (auto const & point : samples)
        {
            points.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                auto const offset = Eigen::Vector3f::Unit(axis) * step;
                points.push_back(point + offset);
                points.push_back(point - offset);
            }
        }
        auto const gpu = evaluateOnOpenCl(points, resource);
        ASSERT_EQ(gpu.size(), points.size());
        nodes::CpuMeshDistance const cpu{resource, false};
        ASSERT_EQ(cpu.getMode(), nodes::CpuMeshDistance::Mode::FastWindingNumber);
        EXPECT_FALSE(cpu.isUsingFwnSignCache());
        for (std::size_t sample = 0; sample < samples.size(); ++sample)
        {
            SCOPED_TRACE(sample);
            auto const base = sample * 7u;
            auto const & point = samples[sample];
            auto const cpuValue = cpu.evaluate({point.x(), point.y(), point.z()}, true, false);
            EXPECT_LT(std::abs(cpuValue[0] - gpu[base]), 1.e-5f);
            Eigen::Vector3f const cpuGradient{cpuValue[1], cpuValue[2], cpuValue[3]};
            Eigen::Vector3f const numerical{gpu[base + 1] - gpu[base + 2],
                                            gpu[base + 3] - gpu[base + 4],
                                            gpu[base + 5] - gpu[base + 6]};
            ASSERT_GT(cpuGradient.norm(), 0.f);
            ASSERT_GT(numerical.norm(), 0.f);
            EXPECT_LT((cpuGradient.normalized() - numerical.normalized()).norm(), 1.e-4f);
        }
    }

    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_FastWindingNumberWithoutAggregatesThrows)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        auto const mesh = MeshBVHBuilder{}.build(vertices, indices);
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::FastWindingNumber;
        SpatialMeshResource const resource{
          ResourceKey{2003u, ResourceType::Mesh}, SpatialMeshData{mesh}, config};
        EXPECT_EQ(resource.getFwnSnapshot(), nullptr);
        EXPECT_THROW((void) nodes::CpuMeshDistance(resource, false), std::invalid_argument);
    }

#if defined(GLADIUS_ENABLE_OPENVDB)
    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_NanoVdbMatchesOpenCl)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        for (auto & vertex : vertices)
        {
            vertex.x *= 4.f;
            vertex.y *= 4.f;
            vertex.z *= 4.f;
        }
        auto const mesh = MeshBVHBuilder{}.build(vertices, indices);
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::NanoVDB;
        config.nanovdbVoxelSize_mm = 0.1f;
        config.inflationDistance = 0.f;
        SpatialMeshResource resource{
          ResourceKey{2004u, ResourceType::Mesh}, SpatialMeshData{mesh}, config};
        ASSERT_FALSE(resource.hasNanoVdbBuildIssue());
        ASSERT_NE(resource.getNanoVdbSnapshot(), nullptr);

        std::vector<Eigen::Vector3f> const samples{{0.53f, 0.73f, 0.91f},
                                                     {1.93f, 0.17f, 0.23f},
                                                     {2.07f, 0.17f, 0.23f},
                                                     {2.73f, 0.17f, 0.23f},
                                                     {28.3f, 0.17f, 0.23f}};
        constexpr float step = 0.002f;
        std::vector<Eigen::Vector3f> points;
        for (auto const & point : samples)
        {
            points.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                auto const offset = Eigen::Vector3f::Unit(axis) * step;
                points.push_back(point + offset);
                points.push_back(point - offset);
            }
        }
        auto const gpu = evaluateOnOpenCl(points, resource);
        ASSERT_EQ(gpu.size(), points.size());
        nodes::CpuMeshDistance const cpu{resource, false};
        ASSERT_EQ(cpu.getMode(), nodes::CpuMeshDistance::Mode::NanoVdb);
        for (std::size_t sample = 0; sample < samples.size(); ++sample)
        {
            SCOPED_TRACE(sample);
            auto const base = sample * 7u;
            auto const & point = samples[sample];
            auto const cpuValue = cpu.evaluate({point.x(), point.y(), point.z()}, true, false);
            EXPECT_LT(std::abs(cpuValue[0] - gpu[base]), 1.e-5f);
            Eigen::Vector3f const cpuGradient{cpuValue[1], cpuValue[2], cpuValue[3]};
            Eigen::Vector3f const numerical{gpu[base + 1] - gpu[base + 2],
                                            gpu[base + 3] - gpu[base + 4],
                                            gpu[base + 5] - gpu[base + 6]};
            ASSERT_GT(cpuGradient.norm(), 0.f);
            ASSERT_GT(numerical.norm(), 0.f);
            EXPECT_LT((cpuGradient.normalized() - numerical.normalized()).norm(), 1.e-4f);
        }
    }

    TEST_F(MeshSdfBackendParityTest, SurfaceInspector_NanoVdbPreflightRejectedMatchesOpenClBvh)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);
        auto const mesh = MeshBVHBuilder{}.build(vertices, indices);
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::NanoVDB;
        config.nanovdbVoxelSize_mm = 0.1f;
        config.inflationDistance = 0.f;
        NanoVdbBuildPolicy policy{};
        policy.budgetBytes = 1u;
        policy.failurePolicy = NanoVdbFailurePolicy::Degrade;
        SpatialMeshResource resource{
          ResourceKey{2005u, ResourceType::Mesh}, SpatialMeshData{mesh}, config, policy};
        ASSERT_TRUE(resource.hasNanoVdbBuildIssue());
        EXPECT_EQ(resource.getNanoVdbSnapshot(), nullptr);

        std::vector<Eigen::Vector3f> const samples{{0.2f, 0.12f, 0.17f},
                                                     {0.45f, 0.12f, 0.17f},
                                                     {0.62f, 0.12f, 0.17f},
                                                     {0.8f, 0.7f, 0.6f}};
        constexpr float step = 0.002f;
        std::vector<Eigen::Vector3f> points;
        for (auto const & point : samples)
        {
            points.push_back(point);
            for (Eigen::Index axis = 0; axis < 3; ++axis)
            {
                auto const offset = Eigen::Vector3f::Unit(axis) * step;
                points.push_back(point + offset);
                points.push_back(point - offset);
            }
        }
        auto const gpu = evaluateOnOpenCl(points, resource);
        ASSERT_EQ(gpu.size(), points.size());
        nodes::CpuMeshDistance const cpu{resource, false};
        ASSERT_EQ(cpu.getMode(), nodes::CpuMeshDistance::Mode::DegradedNanoVdbBvh);
        for (std::size_t sample = 0; sample < samples.size(); ++sample)
        {
            SCOPED_TRACE(sample);
            auto const base = sample * 7u;
            auto const & point = samples[sample];
            auto const cpuValue = cpu.evaluate({point.x(), point.y(), point.z()}, true, false);
            EXPECT_LT(std::abs(cpuValue[0] - gpu[base]), 1.e-5f);
            Eigen::Vector3f const cpuGradient{cpuValue[1], cpuValue[2], cpuValue[3]};
            Eigen::Vector3f const numerical{gpu[base + 1] - gpu[base + 2],
                                            gpu[base + 3] - gpu[base + 4],
                                            gpu[base + 5] - gpu[base + 6]};
            ASSERT_GT(cpuGradient.norm(), 0.f);
            ASSERT_GT(numerical.norm(), 0.f);
            EXPECT_LT((cpuGradient.normalized() - numerical.normalized()).norm(), 1.e-4f);
        }
    }
#endif

    TEST_F(MeshSdfBackendParityTest, CubeMesh_KnownAnalyticDistancesMatchOnBothBackends)
    {
        std::vector<float4> vertices;
        std::vector<TriangleIndices> indices;
        createCubeMesh(vertices, indices);

        MeshBVHBuilder builder;
        auto const meshData = builder.build(vertices, indices);

        auto const points = createTestPoints();
        auto const openClValues = evaluateOnOpenCl(points, meshData);
        bool skipped = false;
        auto const webGpuValues = evaluateOnWebGpu(points, meshData, &skipped);
        if (skipped)
        {
            GTEST_SKIP() << "WebGPU device unavailable";
        }
        ASSERT_EQ(openClValues.size(), webGpuValues.size());

        // Analytic expectations for the unit cube (half extent 0.5).
        struct Expectation
        {
            float expected;
            float tolerance;
        };
        std::array<Expectation, 10u> const expectations{{
          {-0.5f, 0.01f},   // center
          {1.5f, 0.05f},    // far outside along X
          {-0.05f, 0.01f},  // near +X face inside
          {0.05f, 0.01f},   // near +X face outside
          {0.05f, 0.01f},   // near -X face outside
          {-0.02f, 0.02f},  // near +Y face inside
          {0.02f, 0.02f},   // near -Y face outside
          {-0.01f, 0.02f},  // near +Z face inside
          {0.01f, 0.02f},   // near +Z face outside
          {std::sqrt(3.0f) * 0.1f, 0.05f}, // diagonal outside near corner
        }};

        for (std::size_t index = 0u; index < openClValues.size(); ++index)
        {
            EXPECT_NEAR(openClValues[index], expectations[index].expected, expectations[index].tolerance)
              << "OpenCL analytic mismatch at point " << index;
            EXPECT_NEAR(webGpuValues[index], expectations[index].expected, expectations[index].tolerance)
              << "WebGPU analytic mismatch at point " << index;
        }
    }
}

#endif // GLADIUS_ENABLE_OPENCL && GLADIUS_ENABLE_WEBGPU

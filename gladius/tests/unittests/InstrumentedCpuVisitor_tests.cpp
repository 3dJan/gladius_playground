#include "ExpressionToGraphConverter.h"
#include "BeamLatticeResource.h"
#include "ExpressionParser.h"
#include "ImageStackResource.h"
#include "SpatialMeshResource.h"
#include "compute/ComputeBackend.h"
#if defined(GLADIUS_ENABLE_OPENVDB)
#include "VdbResource.h"
#include "nodes/CpuImageSampling.h"

#include <openvdb/openvdb.h>
#endif
#include "nodes/Assembly.h"
#include "nodes/CpuMeshDistance.h"
#include "nodes/InstrumentedCpuVisitor.h"

#include <Eigen/Geometry>
#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <iterator>
#include <random>

namespace gladius::nodes::tests
{
    TEST(InstrumentedCpuVisitor, EvaluateInstrumented_UnionSeam_SeparatesGradientFromAttribution)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * coordinates = model.create<DecomposeVector>();
        auto * takeMinimum = model.create<Min>();
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  coordinates->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(coordinates->outputs().at(FieldNames::X).getId(),
                                  takeMinimum->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(coordinates->outputs().at(FieldNames::Y).getId(),
                                  takeMinimum->parameter().at(FieldNames::B).getId()));
        ASSERT_TRUE(model.addLink(takeMinimum->outputs().at(FieldNames::Result).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId()};
        auto workspace = evaluator.createWorkspace();
        auto const seam = evaluator.evaluateInstrumented({0.f, 0.f, 1.f}, workspace);
        auto const away = evaluator.evaluateInstrumented({-1.f, 0.f, 1.f}, workspace);
        auto const gradientOnly = evaluator.evaluateGradient({0.f, 0.f, 1.f}, workspace);

        auto const yPort = coordinates->outputs().at(FieldNames::Y).getId();
        auto const seamY = std::ranges::find(seam.ports, yPort, &CpuPortTrace::port);
        auto const awayY = std::ranges::find(away.ports, yPort, &CpuPortTrace::port);
        ASSERT_NE(seamY, seam.ports.end());
        ASSERT_NE(awayY, away.ports.end());
        ASSERT_TRUE(seam.gradient);
        ASSERT_TRUE(gradientOnly);
        EXPECT_FLOAT_EQ(gradientOnly->x, seam.gradient->x);
        EXPECT_FLOAT_EQ(gradientOnly->y, seam.gradient->y);
        EXPECT_FLOAT_EQ(gradientOnly->z, seam.gradient->z);
        EXPECT_FLOAT_EQ(seam.gradient->x, 1.f);
        EXPECT_FLOAT_EQ(seam.gradient->y, 0.f);
        EXPECT_FLOAT_EQ(seamY->sensitivity.at(0), 0.f);
        EXPECT_FLOAT_EQ(seamY->attribution.at(0), 0.5f);
        EXPECT_FLOAT_EQ(awayY->attribution.at(0), 0.f);
        auto const seamInput = std::ranges::find_if(seam.ports,
          [&](CpuPortTrace const & entry)
          {
              return entry.isInput && entry.node == takeMinimum->getId() &&
                     entry.name == FieldNames::B;
          });
        ASSERT_NE(seamInput, seam.ports.end());
        EXPECT_EQ(seamInput->value, std::vector{0.f});
        EXPECT_EQ(seamInput->sensitivity, std::vector{0.f});
        EXPECT_EQ(seamInput->attribution, std::vector{0.5f});
        EXPECT_FLOAT_EQ(evaluator.evaluate({-1.f, 0.f, 1.f}, workspace).distance, -1.f);

        auto const & firstTrace = evaluator.evaluateTrace({0.f, 0.f, 1.f}, workspace);
        auto const firstY = std::ranges::find(firstTrace.ports, yPort, &CpuPortTrace::port);
        ASSERT_NE(firstY, firstTrace.ports.end());
        auto const * storage = firstY->attribution.data();
        ASSERT_FLOAT_EQ(*storage, 0.5f);
        auto const & nextTrace = evaluator.evaluateTrace({-1.f, 0.f, 1.f}, workspace);
        auto const nextY = std::ranges::find(nextTrace.ports, yPort, &CpuPortTrace::port);
        ASSERT_NE(nextY, nextTrace.ports.end());
        EXPECT_EQ(nextY->attribution.data(), storage);
        EXPECT_FLOAT_EQ(nextY->attribution.front(), 0.f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_WithForeignWorkspace_ThrowsInvalidArgument)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * length = model.create<Length>();
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  length->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(length->outputs().at(FieldNames::Result).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));
        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId()};
        auto workspace = evaluator.createWorkspace();
        InstrumentedCpuVisitor const other{assembly, assembly.getAssemblyModelId()};
        EXPECT_THROW((void) other.evaluateTrace({0.f, 0.f, 1.f}, workspace), std::invalid_argument);
    }

    TEST(InstrumentedCpuVisitor, EvaluateInstrumented_RepeatedFunction_SeparatesInstances)
    {
        ResourceId const function = 42;
        Assembly assembly;
        ASSERT_TRUE(assembly.addModelIfNotExisting(function));
        auto & child = *assembly.findModel(function);
        child.createBeginEndWithDefaultInAndOuts();
        auto * length = child.create<Length>();
        ASSERT_TRUE(child.addLink(child.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  length->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(child.addLink(length->outputs().at(FieldNames::Result).getId(),
                                  child.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        auto & root = *assembly.assemblyModel();
        root.createBeginEndWithDefaultInAndOuts();
        auto * first = root.createFunctionCallNode(function, child);
        auto * second = root.createFunctionCallNode(function, child);
        auto * transform = root.create<Transformation>();
        auto * sum = root.create<Addition>();
        auto const pos = root.getBeginNode()->outputs().at(FieldNames::Pos).getId();
        ASSERT_TRUE(root.addLink(pos, first->parameter().at(FieldNames::Pos).getId()));
        Matrix4x4 matrix{};
        matrix[0][0] = matrix[2][2] = matrix[3][3] = 1.f;
        matrix[1][1] = 0.5f;
        matrix[3][0] = -3.f;
        transform->parameter().at(FieldNames::Transformation).setValue(matrix);
        ASSERT_TRUE(root.addLink(pos, transform->parameter().at(FieldNames::Pos).getId()));
        ASSERT_TRUE(root.addLink(transform->outputs().at(FieldNames::Pos).getId(),
                                 second->parameter().at(FieldNames::Pos).getId()));
        ASSERT_TRUE(root.addLink(first->outputs().at(FieldNames::Shape).getId(),
                                 sum->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(root.addLink(second->outputs().at(FieldNames::Shape).getId(),
                                 sum->parameter().at(FieldNames::B).getId()));
        ASSERT_TRUE(root.addLink(sum->outputs().at(FieldNames::Result).getId(),
                                 root.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId()};
        auto workspace = evaluator.createWorkspace();
        auto const trace = evaluator.evaluateInstrumented({3.f, 4.f, 0.f}, workspace);
        auto const hasInstance = [&](NodeId const call, float const distance)
        {
            return std::ranges::any_of(trace.ports,
                                       [&](CpuPortTrace const & entry)
                                       {
                                           return !entry.isInput && entry.model == function &&
                                                  entry.node == length->getId() &&
                                                  entry.callStack == std::vector{call} &&
                                                  entry.value == std::vector{distance};
                                       });
        };

        ASSERT_TRUE(trace.gradient);
        EXPECT_NEAR(trace.gradient->x, 0.6f, 1.e-6f);
        EXPECT_NEAR(trace.gradient->y, 1.3f, 1.e-6f);
        EXPECT_FLOAT_EQ(trace.value.distance, 7.f);
        EXPECT_TRUE(hasInstance(first->getId(), 5.f));
        EXPECT_TRUE(hasInstance(second->getId(), 2.f));
    }

    TEST(InstrumentedCpuVisitor, EvaluateInstrumented_QuadraticUnion_MatchesAnalyticBlend)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEnd();
        ExpressionParser parser;
        ASSERT_NE(ExpressionToGraphConverter::convertSnippetToGraph(
                    "float a = pos.x + sin(pos.z);\n"
                    "float b = pos.y + sin(pos.z);\n"
                    "float h = max(2.0 - abs(a - b), 0.0) / 2.0;\n"
                    "return min(a, b) - h * h * 0.5;",
                    model, parser, {}, {FieldNames::Shape, ArgumentType::Scalar}, &assembly), 0);

        for (auto const backend : {compute::ComputeBackendKind::OpenCL,
                                   compute::ComputeBackendKind::WebGPU})
        {
            InstrumentedCpuVisitor const evaluator{
              assembly, assembly.getAssemblyModelId(), nullptr, backend};
            auto workspace = evaluator.createWorkspace();
            std::mt19937 samples{4711};
            for (int i = 0; i < 32; ++i)
            {
                float const x = static_cast<float>(samples() % 17) * 0.125f - 1.f;
                float const z = static_cast<float>(samples() % 17) * 0.125f - 1.f;
                float const y = x + (i % 2 == 0 ? 1.f : -1.f) * (i % 4 < 2 ? 0.5f : 2.5f);
                float const h = std::max(2.f - std::abs(x - y), 0.f) * 0.5f;
                float const weightX = x < y ? 1.f - h * 0.5f : h * 0.5f;
                auto const trace = evaluator.evaluateTrace({x, y, z}, workspace);
                SCOPED_TRACE(i);
                EXPECT_NEAR(trace.value.distance, std::min(x, y) + std::sin(z) - h * h * 0.5f, 1.e-6f);
                ASSERT_TRUE(trace.gradient);
                EXPECT_NEAR(trace.gradient->x, weightX, 1.e-6f);
                EXPECT_NEAR(trace.gradient->y, 1.f - weightX, 1.e-6f);
                EXPECT_NEAR(trace.gradient->z, std::cos(z), 1.e-6f);
            }
        }
    }

    TEST(InstrumentedCpuVisitor, EvaluateGradient_BoxFaceAndInterior_StayDifferentiable)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * box = model.create<BoxMinMax>();
        box->parameter().at(FieldNames::Min).setValue(float3{-1.f, -2.f, -3.f});
        box->parameter().at(FieldNames::Max).setValue(float3{1.f, 2.f, 3.f});
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  box->parameter().at(FieldNames::Pos).getId()));
        ASSERT_TRUE(model.addLink(box->outputs().at(FieldNames::Shape).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId()};
        auto workspace = evaluator.createWorkspace();
        for (float const x : {0.5f, 1.f, 1.5f})
        {
            SCOPED_TRACE(x);
            auto const & trace = evaluator.evaluateTrace({x, 0.f, 0.f}, workspace);
            EXPECT_FLOAT_EQ(trace.value.distance, x - 1.f);
            ASSERT_TRUE(trace.gradient);
            EXPECT_FLOAT_EQ(trace.gradient->x, 1.f);
            EXPECT_FLOAT_EQ(trace.gradient->y, 0.f);
            EXPECT_FLOAT_EQ(trace.gradient->z, 0.f);
        }
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_PowerAndMix_PropagateBothOperandAndRatioSensitivity)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEnd();
        ExpressionParser parser;
        auto const powerId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return pow(pos.x, pos.y);",
          model, parser, {}, {FieldNames::Shape, ArgumentType::Scalar}, &assembly);
        auto const power = model.getNode(powerId);
        ASSERT_TRUE(power);
        auto * coordinates = model.create<DecomposeVector>();
        auto * mix = model.create<Mix>();
        auto const link = [&](NodeBase & source, auto const & output, NodeBase & target, auto const & input)
        {
            return model.addLink(source.outputs().at(output).getId(), target.parameter().at(input).getId());
        };
        ASSERT_TRUE(link(*model.getBeginNode(), FieldNames::Pos, *coordinates, FieldNames::A));
        ASSERT_TRUE(link(**power, FieldNames::Value, *mix, FieldNames::A));
        ASSERT_TRUE(link(*coordinates, FieldNames::Z, *mix, FieldNames::Ratio));
        mix->parameter().at(FieldNames::B).setValue(12.f);
        ASSERT_TRUE(link(*mix, FieldNames::Result, *model.getEndNode(), FieldNames::Shape));

        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId()};
        auto workspace = evaluator.createWorkspace();
        auto const & trace = evaluator.evaluateTrace({2.f, 3.f, 0.25f}, workspace);
        EXPECT_FLOAT_EQ(trace.value.distance, 9.f);
        ASSERT_TRUE(trace.gradient);
        EXPECT_FLOAT_EQ(trace.gradient->x, 9.f);
        EXPECT_FLOAT_EQ(trace.gradient->y, 6.f * std::log(2.f));
        EXPECT_FLOAT_EQ(trace.gradient->z, 4.f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_Inverse_PropagatesShapeAdjointsAndRejectsUnsupportedBackend)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * inverse = model.create<Inverse>();
        auto * transform = model.create<MatrixVectorMultiplication>();
        auto * coordinates = model.create<DecomposeVector>();
        auto const link = [&](NodeBase & source, auto const & output, NodeBase & target, auto const & input)
        {
            return model.addLink(source.outputs().at(output).getId(), target.parameter().at(input).getId());
        };
        ASSERT_TRUE(link(*inverse, FieldNames::Matrix, *transform, FieldNames::A));
        ASSERT_TRUE(link(*model.getBeginNode(), FieldNames::Pos, *transform, FieldNames::B));
        ASSERT_TRUE(link(*transform, FieldNames::Result, *coordinates, FieldNames::A));
        ASSERT_TRUE(link(*coordinates, FieldNames::X, *model.getEndNode(), FieldNames::Shape));

        Matrix4x4 matrix{{{{2.f, 0.f, 0.f, 0.f}}, {{1.f, 3.f, 0.f, 0.f}},
                         {{0.f, 0.f, 4.f, 0.f}}, {{4.f, -3.f, 0.f, 1.f}}}};
        inverse->parameter().at(FieldNames::A).setValue(matrix);
        auto const root = assembly.getAssemblyModelId();
        InstrumentedCpuVisitor const evaluator{assembly, root, nullptr, compute::ComputeBackendKind::OpenCL};
        auto workspace = evaluator.createWorkspace();
        auto const & trace = evaluator.evaluateTrace({9.f, 3.f, 1.f}, workspace);
        EXPECT_FLOAT_EQ(trace.value.distance, 1.5f);
        ASSERT_TRUE(trace.gradient);
        EXPECT_FLOAT_EQ(trace.gradient->x, 0.5f);
        EXPECT_FLOAT_EQ(trace.gradient->y, -1.f / 6.f);
        EXPECT_FLOAT_EQ(trace.gradient->z, 0.f);
        auto const inverseInput = std::ranges::find_if(
          trace.ports, [&](CpuPortTrace const & port)
          { return port.isInput && port.node == inverse->getId() && port.name == FieldNames::A; });
        ASSERT_NE(inverseInput, trace.ports.end());
        EXPECT_FLOAT_EQ(inverseInput->sensitivity.at(0), -0.75f);
        EXPECT_THROW((void) (InstrumentedCpuVisitor{assembly, root, nullptr, compute::ComputeBackendKind::WebGPU}),
                     std::invalid_argument);

        matrix[2][2] = 0.f;
        inverse->parameter().at(FieldNames::A).setValue(matrix);
        InstrumentedCpuVisitor const singular{assembly, root, nullptr, compute::ComputeBackendKind::OpenCL};
        auto singularWorkspace = singular.createWorkspace();
        EXPECT_FALSE(std::isfinite(singular.evaluate({9.f, 3.f, 1.f}, singularWorkspace).distance));
        EXPECT_FALSE(singular.evaluateGradient({9.f, 3.f, 1.f}, singularWorkspace));
    }

    TEST(InstrumentedCpuVisitor,
         ConvertGraphToSnippet_InlineExpression_MapsNodesToGeneratedStatement)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * length = model.create<Length>();
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  length->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(length->outputs().at(FieldNames::Result).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        GeneratedSnippetMap mapping;
        auto const snippet = ExpressionToGraphConverter::convertGraphToSnippet(
          model, {}, std::vector{FunctionOutput::defaultOutput()}, &assembly, &mapping);

        ASSERT_TRUE(mapping.contains(length->getId()));
        EXPECT_EQ(mapping.at(length->getId()).line, 1u);
        EXPECT_EQ(mapping.at(length->getId()).statement, snippet);
        EXPECT_EQ(snippet, "return length(in_pos);");
    }

    TEST(InstrumentedCpuVisitor, EvaluateInstrumented_ScaledPlane_UsesSampledGradientAndNormalizesShape)
    {
        ResourceId const function = 42;
        Assembly assembly;
        ASSERT_TRUE(assembly.addModelIfNotExisting(function));
        auto & child = *assembly.findModel(function);
        child.createBeginEnd();
        ExpressionParser parser;
        ASSERT_NE(ExpressionToGraphConverter::convertSnippetToGraph(
                    "return 2 * pos.x;", child, parser, {}, {FieldNames::Shape, ArgumentType::Scalar},
                    &assembly), 0);

        auto & root = *assembly.assemblyModel();
        root.createBeginEndWithDefaultInAndOuts();
        auto const configure = [&](auto & node)
        {
            node.setFunctionId(function);
            node.updateInputsAndOutputs(child);
            node.setSelectedVectorInput(FieldNames::Pos);
            node.setSelectedScalarOutput(FieldNames::Shape);
            node.setStepSize(0.125f);
            root.registerInputs(node);
            root.registerOutputs(node);
            ASSERT_TRUE(root.addLink(root.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                      node.parameter().at(FieldNames::Pos).getId()));
        };
        auto * gradient = root.create<FunctionGradient>();
        auto * normalized = root.create<NormalizeDistanceField>();
        configure(*gradient);
        configure(*normalized);
        auto * end = root.getEndNode();
        ASSERT_TRUE(root.addLink(gradient->outputs().at(FieldNames::Gradient).getId(),
                                  end->parameter().at(FieldNames::Color).getId()));
        ASSERT_TRUE(root.addLink(normalized->outputs().at(FieldNames::Result).getId(),
                                  end->parameter().at(FieldNames::Shape).getId()));

        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId()};
        auto workspace = evaluator.createWorkspace();
        auto const sample = evaluator.evaluateInstrumented({3.f, 4.f, 5.f}, workspace);

        EXPECT_FLOAT_EQ(sample.value.distance, 3.f);
        ASSERT_TRUE(sample.value.color);
        EXPECT_FLOAT_EQ(sample.value.color->x, 2.f);
        EXPECT_FLOAT_EQ(sample.value.color->y, 0.f);
        EXPECT_FLOAT_EQ(sample.value.color->z, 0.f);
        ASSERT_TRUE(sample.gradient);
        EXPECT_FLOAT_EQ(sample.gradient->x, 1.f);
        EXPECT_FLOAT_EQ(sample.gradient->y, 0.f);
        EXPECT_FLOAT_EQ(sample.gradient->z, 0.f);
    }

    TEST(InstrumentedCpuVisitor, ConvertSnippetToGraph_RewrittenConditional_PreservesAuthoredSpan)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEnd();
        ExpressionParser parser;
        std::string const condition = "if (pos.x < pos.y) { d = pos.x; } else { d = pos.y; }";
        std::string const snippet = "/* ignored;\nstill ignored */\n" + condition + "\nreturn d;";

        auto const result = ExpressionToGraphConverter::convertSnippetToGraph(
          snippet, model, parser, {}, FunctionOutput::defaultOutput());

        ASSERT_NE(result, 0);
        auto const & source = model.getSnippetProvenance();
        ASSERT_TRUE(source.spans.contains(result)) << source.canonicalSnippet;
        auto const & span = source.spans.at(result);
        EXPECT_EQ(span.startLine, 3u);
        EXPECT_EQ(span.endLine, 3u);
        EXPECT_EQ(span.symbol, "d");
        EXPECT_EQ(span.excerpt, condition);
    }

    TEST(InstrumentedCpuVisitor, SnippetProvenance_LiteralChangesWithoutChangingGeneratedText_IsStale)
    {
        Model model;
        model.createBeginEnd();
        ExpressionParser parser;
        auto const output = FunctionOutput::defaultOutput();
        auto const result = ExpressionToGraphConverter::convertSnippetToGraph(
          "return 3.1415927;", model, parser, {}, output);
        ASSERT_TRUE(model.hasCurrentSnippetProvenance());
        auto const node = model.getNode(result);
        ASSERT_TRUE(node);
        auto & literal = (*node)->parameter().at(FieldNames::Value);
        auto const original = std::get<float>(literal.getValue());
        literal.setValue(std::nextafter(original, 4.f));

        EXPECT_EQ(ExpressionToGraphConverter::convertGraphToSnippet(model, {}, output),
                  model.getSnippetProvenance().canonicalSnippet);
        EXPECT_FALSE(model.hasCurrentSnippetProvenance());
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_DenseImageStack_UsesDetachedRGBAAndAlphaGradient)
    {
        ResourceId const imageId = 42u;
        ResourceKey const key{imageId, ResourceType::ImageStack};
        ResourceManager resources{nullptr, {}};
        io::ImageStack stack{imageId};
        io::Image image(io::ImageData{255, 0, 0, 0, 0, 0, 255, 255}, 2u, 1u);
        image.setFormat(io::PixelFormat::RGBA_8BIT);
        stack.push_back(image);
        resources.addResource(key, std::move(stack));

        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * resource = model.create<Resource>();
        auto * sampler = model.create<ImageSampler>();
        resource->parameter().at(FieldNames::ResourceId).setValue(imageId);
        sampler->parameter().at(FieldNames::Filter).setValue(static_cast<int>(SF_LINEAR));
        sampler->parameter().at(FieldNames::TileStyleU).setValue(static_cast<int>(TTS_REPEAT));
        sampler->parameter().at(FieldNames::TileStyleV).setValue(static_cast<int>(TTS_CLAMP));
        sampler->parameter().at(FieldNames::TileStyleW).setValue(static_cast<int>(TTS_CLAMP));
        ASSERT_TRUE(model.addLink(resource->getOutputValue().getId(),
                                  sampler->parameter().at(FieldNames::ResourceId).getId()));
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  sampler->parameter().at(FieldNames::UVW).getId()));
        for (auto const & [port, output] : {std::pair{FieldNames::Alpha, FieldNames::Shape},
                                           std::pair{FieldNames::Color, FieldNames::Color}})
        {
            ASSERT_TRUE(model.addLink(sampler->outputs().at(port).getId(),
                                      model.getEndNode()->parameter().at(output).getId()));
        }

        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId(), &resources};
        auto workspace = evaluator.createWorkspace();
        sampler->parameter().at(FieldNames::Filter).setValue(static_cast<int>(SF_NEAREST));
        InstrumentedCpuVisitor const nearest{assembly, assembly.getAssemblyModelId(), &resources};
        auto nearestWorkspace = nearest.createWorkspace();
        resources.deleteResource(key);

        float3 const point{-0.75f, -0.25f, -0.25f};
        EXPECT_FLOAT_EQ(evaluator.evaluate(point, workspace).distance, 0.5f);
        auto const & trace = evaluator.evaluateTrace(point, workspace);
        EXPECT_FLOAT_EQ(trace.value.distance, 0.5f);
        ASSERT_TRUE(trace.value.color);
        EXPECT_FLOAT_EQ(trace.value.color->x, 0.5f);
        EXPECT_FLOAT_EQ(trace.value.color->z, 0.5f);
        ASSERT_TRUE(trace.gradient);
        EXPECT_FLOAT_EQ(trace.gradient->x, 2.f);
        EXPECT_FLOAT_EQ(trace.gradient->y, 0.f);
        EXPECT_FLOAT_EQ(trace.gradient->z, 0.f);
        auto const & nearestInterior =
          nearest.evaluateTrace({0.25f, -0.25f, -0.25f}, nearestWorkspace);
        EXPECT_FLOAT_EQ(nearestInterior.value.distance, 0.f);
        ASSERT_TRUE(nearestInterior.gradient);
        EXPECT_FLOAT_EQ(nearestInterior.gradient->x, 0.f);

        auto const & nearestBoundary =
          nearest.evaluateTrace({0.5f, -0.25f, -0.25f}, nearestWorkspace);
        EXPECT_FLOAT_EQ(nearestBoundary.value.distance, 1.f);
        EXPECT_FALSE(nearestBoundary.gradient);
        EXPECT_THROW((void) (InstrumentedCpuVisitor{assembly, assembly.getAssemblyModelId(), &resources}),
                     std::invalid_argument);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_RequestedTranslucencyDoesNotAffectShapeGradient)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        VariantParameter channel{VariantType{0.f}};
        channel.setInputSourceRequired(true);
        model.addFunctionOutput(FieldNames::Translucency, channel);
        auto * coordinates = model.create<DecomposeVector>();
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  coordinates->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(coordinates->outputs().at(FieldNames::X).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));
        ASSERT_TRUE(model.addLink(coordinates->outputs().at(FieldNames::Y).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Translucency).getId()));

        InstrumentedCpuVisitor const shapeOnly{assembly, assembly.getAssemblyModelId()};
        auto shapeWorkspace = shapeOnly.createWorkspace();
        EXPECT_FALSE(shapeOnly.evaluate({0.5f, 0.25f, 0.f}, shapeWorkspace).translucency);

        InstrumentedCpuVisitor const withTranslucency{
          assembly, assembly.getAssemblyModelId(), nullptr, std::nullopt, true};
        auto workspace = withTranslucency.createWorkspace();
        auto const & trace = withTranslucency.evaluateTrace({0.5f, 0.25f, 0.f}, workspace);
        EXPECT_FLOAT_EQ(trace.value.distance, 0.5f);
        ASSERT_TRUE(trace.value.translucency);
        EXPECT_FLOAT_EQ(*trace.value.translucency, 0.25f);
        ASSERT_TRUE(trace.gradient);
        EXPECT_FLOAT_EQ(trace.gradient->x, 1.f);
        EXPECT_FLOAT_EQ(trace.gradient->y, 0.f);
        auto const yPort = coordinates->outputs().at(FieldNames::Y).getId();
        auto const entry = std::ranges::find(trace.ports, yPort, &CpuPortTrace::port);
        ASSERT_NE(entry, trace.ports.end());
        EXPECT_FLOAT_EQ(entry->value.at(0), 0.25f);
        EXPECT_FLOAT_EQ(entry->sensitivity.at(0), 0.f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_ColumnCompositionMatchesEachBackend)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * column = model.create<ComposeVector>();
        auto * matrix = model.create<ComposeMatrixFromColumns>();
        auto * transpose = model.create<Transpose>();
        auto * decompose = model.create<DecomposeMatrix>();
        column->parameter().at(FieldNames::X).setValue(2.f);
        column->parameter().at(FieldNames::Y).setValue(3.f);
        column->parameter().at(FieldNames::Z).setValue(5.f);
        for (auto const * input : {FieldNames::X, FieldNames::Y, FieldNames::Z})
        {
            column->parameter().at(input).setInputSourceRequired(false);
        }
        ASSERT_TRUE(model.addLink(column->outputs().at(FieldNames::Result).getId(),
                                  matrix->parameter().at(FieldNames::Col0).getId()));
        for (auto const * input : {FieldNames::Col1, FieldNames::Col2, FieldNames::Col3})
        {
            matrix->parameter().at(input).setValue(float3{7.f, 11.f, 13.f});
            matrix->parameter().at(input).setInputSourceRequired(false);
        }
        ASSERT_TRUE(model.addLink(matrix->outputs().at(FieldNames::Result).getId(),
                                  transpose->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(transpose->outputs().at(FieldNames::Matrix).getId(),
                                  decompose->parameter().at(FieldNames::Matrix).getId()));
        ASSERT_TRUE(model.addLink(decompose->outputs().at(FieldNames::M30).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        InstrumentedCpuVisitor const openCl{
          assembly, assembly.getAssemblyModelId(), nullptr, compute::ComputeBackendKind::OpenCL};
        InstrumentedCpuVisitor const webGpu{
          assembly, assembly.getAssemblyModelId(), nullptr, compute::ComputeBackendKind::WebGPU};
        auto openClWorkspace = openCl.createWorkspace();
        auto webGpuWorkspace = webGpu.createWorkspace();
        EXPECT_FLOAT_EQ(openCl.evaluate({1.f, 2.f, 3.f}, openClWorkspace).distance, 7.f);
        EXPECT_FLOAT_EQ(webGpu.evaluate({1.f, 2.f, 3.f}, webGpuWorkspace).distance, 7.f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_MeshSnapshotPreservesSignedAndUnsignedDistance)
    {
        std::array<float4, 3> const vertices{{{0.f, 0.f, 0.f, 0.f},
                                             {2.f, 0.f, 0.f, 0.f},
                                             {0.f, 2.f, 0.f, 0.f}}};
        std::array<TriangleIndices, 1> const indices{{{0, 1, 2}}};
        ResourceId const meshId = 42u;
        ResourceKey const key{meshId, ResourceType::Mesh};
        ResourceManager resources{nullptr, {}};
        MeshSdfEvaluationConfig config;
        config.method = MeshSdfMethod::PureBVH;
        config.inflationDistance = 0.125f;
        resources.addResource(key, MeshBVHBuilder{}.build(vertices, indices), config, {});

        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * resource = model.create<Resource>();
        resource->parameter().at(FieldNames::ResourceId).setValue(meshId);
        auto * signedNode = model.create<SignedDistanceToMesh>();
        auto * unsignedNode = model.create<UnsignedDistanceToMesh>();
        for (auto * node : {static_cast<NodeBase *>(signedNode), static_cast<NodeBase *>(unsignedNode)})
        {
            ASSERT_TRUE(model.addLink(resource->getOutputValue().getId(),
                                      node->parameter().at(FieldNames::Mesh).getId()));
            ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                      node->parameter().at(FieldNames::Pos).getId()));
        }
        auto const output = model.getEndNode()->parameter().at(FieldNames::Shape).getId();
        ASSERT_TRUE(model.addLink(signedNode->outputs().at(FieldNames::Distance).getId(), output));
        InstrumentedCpuVisitor const signedEvaluator{assembly, assembly.getAssemblyModelId(), &resources};
        ASSERT_TRUE(model.addLink(unsignedNode->outputs().at(FieldNames::Distance).getId(), output));
        InstrumentedCpuVisitor const unsignedEvaluator{assembly, assembly.getAssemblyModelId(), &resources};
        resources.deleteResource(key);

        auto signedWorkspace = signedEvaluator.createWorkspace();
        auto unsignedWorkspace = unsignedEvaluator.createWorkspace();
        float3 const inside{0.25f, 0.5f, -0.5f};
        auto const & signedTrace = signedEvaluator.evaluateTrace(inside, signedWorkspace);
        auto const & unsignedTrace = unsignedEvaluator.evaluateTrace(inside, unsignedWorkspace);
        EXPECT_FLOAT_EQ(signedTrace.value.distance, -0.625f);
        EXPECT_FLOAT_EQ(unsignedTrace.value.distance, 0.625f);
        ASSERT_TRUE(signedTrace.gradient);
        ASSERT_TRUE(unsignedTrace.gradient);
        EXPECT_FLOAT_EQ(signedTrace.gradient->z, 1.f);
        EXPECT_FLOAT_EQ(unsignedTrace.gradient->z, -1.f);
        EXPECT_FALSE(unsignedEvaluator.evaluateGradient({0.25f, 0.5f, 0.125f}, unsignedWorkspace));
        EXPECT_FALSE(signedEvaluator.evaluateGradient({-0.25f, 0.5f, 0.f}, signedWorkspace));

        config.method = MeshSdfMethod::VoxelAccelerated;
        resources.addResource(key, MeshBVHBuilder{}.build(vertices, indices), config, {});
        EXPECT_THROW((void) (InstrumentedCpuVisitor{assembly, assembly.getAssemblyModelId(), &resources}),
                     std::invalid_argument);
        InstrumentedCpuVisitor const webGpu{
          assembly, assembly.getAssemblyModelId(), &resources, compute::ComputeBackendKind::WebGPU};
        auto webGpuWorkspace = webGpu.createWorkspace();
        EXPECT_FLOAT_EQ(webGpu.evaluate(inside, webGpuWorkspace).distance, 0.5f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateMesh_SharedEdgeHasOneClosestPoint)
    {
        std::array<float4, 4> const vertices{{{0.5f, 0.5f, -0.5f, 0.f},
                                             {0.5f, 0.5f, 0.5f, 0.f},
                                             {0.5f, -0.5f, 0.5f, 0.f},
                                             {-0.5f, 0.5f, 0.5f, 0.f}}};
        std::array<TriangleIndices, 2> const indices{{{0, 1, 2}, {1, 0, 3}}};
        MeshSdfEvaluationConfig config;
        config.method = MeshSdfMethod::PureBVH;
        SpatialMeshResource const resource{
          ResourceKey{42u, ResourceType::Mesh}, MeshBVHBuilder{}.build(vertices, indices), config};
        CpuMeshDistance const evaluator{resource, false};

        auto const [value, dx, dy, dz] = evaluator.evaluate({0.8f, 0.7f, 0.1f}, true, false);
        auto const expectedDistance = std::hypot(0.3f, 0.2f);
        EXPECT_NEAR(value, expectedDistance, 1.e-6f);
        EXPECT_NEAR(dx, 0.3f / expectedDistance, 1.e-6f);
        EXPECT_NEAR(dy, 0.2f / expectedDistance, 1.e-6f);
        EXPECT_NEAR(dz, 0.f, 1.e-6f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_BeamLatticeUsesDetachedCapsTaperAndBalls)
    {
        ResourceId const latticeId = 42u;
        ResourceKey const key{latticeId, ResourceType::BeamLattice};
        ResourceManager resources{nullptr, {}};
        BeamData const beam{.startPos = {0.f, 0.f, 0.f, 0.f},
                            .endPos = {8.f, 0.f, 0.f, 0.f},
                            .startRadius = 1.f,
                            .endRadius = 2.f,
                            .startCapStyle = 2,
                            .endCapStyle = 1};
        BallData const ball{.positionRadius = {20.f, 0.f, 0.f, 2.f}};
        resources.addResource(key, std::make_unique<BeamLatticeResource>(
                                     key, std::vector{beam}, std::vector{ball}, BeamLatticeBallConfig{}));

        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * resource = model.create<Resource>();
        auto * lattice = model.create<SignedDistanceToBeamLattice>();
        resource->parameter().at(FieldNames::ResourceId).setValue(latticeId);
        ASSERT_TRUE(model.addLink(resource->getOutputValue().getId(),
                                  lattice->parameter().at(FieldNames::BeamLattice).getId()));
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  lattice->parameter().at(FieldNames::Pos).getId()));
        ASSERT_TRUE(model.addLink(lattice->outputs().at(FieldNames::Distance).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));
        InstrumentedCpuVisitor const evaluator{assembly, assembly.getAssemblyModelId(), &resources};
        auto workspace = evaluator.createWorkspace();
        resources.deleteResource(key);

        auto const & tapered = evaluator.evaluateTrace({4.f, 2.f, 0.f}, workspace);
        EXPECT_FLOAT_EQ(tapered.value.distance, 0.5f);
        ASSERT_TRUE(tapered.gradient);
        EXPECT_FLOAT_EQ(tapered.gradient->x, -0.125f);
        EXPECT_FLOAT_EQ(tapered.gradient->y, 1.f);
        auto const & cap = evaluator.evaluateTrace({-0.25f, 0.f, 0.f}, workspace);
        EXPECT_FLOAT_EQ(cap.value.distance, 0.25f);
        ASSERT_TRUE(cap.gradient);
        EXPECT_FLOAT_EQ(cap.gradient->x, -1.f);
        EXPECT_FALSE(evaluator.evaluateGradient({0.f, 0.f, 0.f}, workspace));
        auto const & vertex = evaluator.evaluateTrace({20.f, 0.f, 2.f}, workspace);
        EXPECT_FLOAT_EQ(vertex.value.distance, 0.f);
        ASSERT_TRUE(vertex.gradient);
        EXPECT_FLOAT_EQ(vertex.gradient->z, 1.f);

#if defined(GLADIUS_ENABLE_OPENVDB)
        auto voxelResource = std::make_unique<BeamLatticeResource>(
          key, std::vector{beam}, std::vector{ball}, BeamLatticeBallConfig{},
          BeamLatticeAcceleration::Voxel);
        ASSERT_TRUE(voxelResource->load());
        ASSERT_FALSE(voxelResource->getVoxelPayload().empty());
        resources.addResource(key, std::move(voxelResource));
        InstrumentedCpuVisitor const voxelEvaluator{assembly, assembly.getAssemblyModelId(), &resources};
        auto voxelWorkspace = voxelEvaluator.createWorkspace();
        resources.deleteResource(key);

        auto const point = float3{20.125f, 0.125f, 2.125f};
        auto const expectedDistance = std::hypot(0.125f, 0.125f, 2.125f) - 2.f;
        EXPECT_NEAR(voxelEvaluator.evaluate(point, voxelWorkspace).distance, expectedDistance, 1.e-6f);
        auto const & voxelTrace = voxelEvaluator.evaluateTrace(point, voxelWorkspace);
        EXPECT_NEAR(voxelTrace.value.distance, expectedDistance, 1.e-6f);
        ASSERT_TRUE(voxelTrace.gradient);
        EXPECT_NEAR(voxelTrace.gradient->z, 2.125f / (expectedDistance + 2.f), 1.e-6f);
        EXPECT_FALSE(voxelEvaluator.evaluateGradient({20.f, 0.125f, 2.125f}, voxelWorkspace));
#endif
    }

#if defined(GLADIUS_ENABLE_OPENVDB)
    TEST(InstrumentedCpuVisitor, SampleVdbImage_DetachedGridUsesBackgroundAndTrilinearPartials)
    {
        openvdb::initialize();
        auto source = openvdb::FloatGrid::create(-1.f);
        source->tree().setValueOn({0, 0, 0}, 0.f);
        source->tree().setValueOn({1, 0, 0}, 1.f);
        VdbResource resource{ResourceKey{42u, ResourceType::Vdb}, openvdb::GridBase::Ptr{source}};
        CpuVoxelImage const snapshot{resource.getGridSize(), resource.createVoxelSampler()};
        source->tree().setValueOn({0, 0, 0}, 100.f);

        std::array<int, 3> const tiles{TTS_NONE, TTS_REPEAT, TTS_MIRROR};
        auto const [value, dx, dy, dz] = sampleCpuVoxelImage(snapshot, tiles, {0.25f, 0.f, 0.f}, true);
        EXPECT_FLOAT_EQ(value, 0.25f);
        EXPECT_FLOAT_EQ(dx, 1.f);
        EXPECT_FLOAT_EQ(dy, 0.f);
        EXPECT_FLOAT_EQ(dz, 0.f);
        EXPECT_FLOAT_EQ(sampleCpuVoxelImage(snapshot, tiles, {-2.f, 0.f, 0.f}, false)[0], -1.f);
    }
#endif

    TEST(InstrumentedCpuVisitor, EvaluateAcceptedSignatureMatrix_MatchesExpectedValues)
    {
        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        ExpressionParser parser;
        std::vector<FunctionArgument> const arguments{{"pos", ArgumentType::Vector}};
        auto const result = ExpressionToGraphConverter::convertSnippetToGraph(
          "return sin(pos.x) + cos(pos.y) + tan(0.25 * pos.z) + asin(0.25 * pos.x) "
          "+ acos(0.25 * pos.y) + atan(pos.z) + sinh(0.25 * pos.x) + cosh(0.25 * pos.y) "
          "+ tanh(pos.z) + exp(0.25 * pos.x) + log(2.0 + pos.y) + log2(3.0 + pos.z) "
          "+ log10(4.0 + pos.x) + sqrt(5.0 + pos.x) + abs(pos.y - 0.5) + ceil(pos.z) "
          "+ floor(pos.y) + sign(pos.x) + fract(pos.z) + round(pos.x) + min(pos.x, pos.y) "
          "+ max(pos.y, pos.z) + clamp(pos.z, -2.0, 2.0) + pow(abs(pos.x), 0.5) "
          "+ atan2(pos.y, pos.x) + fmod(pos.z, 2.0) + mod(pos.y, 3.0) "
          "+ select(0.0, 1.0, pos.x, pos.y) + length(sin(vec3(pos.x, pos.y, pos.z))) "
          "+ dot(cos(vec3(0.25 * pos.x, 0.25 * pos.y, 0.25 * pos.z)), vec3(1.0, 2.0, 3.0)) "
          "+ length(cross(pos, vec3(0.5, -0.25, 2.0)));",
          model,
          parser,
          arguments,
          FunctionOutput{FieldNames::Shape, ArgumentType::Scalar});
        ASSERT_NE(result, 0);

        auto & shapeInput = model.getEndNode()->parameter().at(FieldNames::Shape);
        auto const source = shapeInput.getSource();
        ASSERT_TRUE(source);
        auto * mix = model.create<Mix>();
        auto & mixB = mix->parameter().at(FieldNames::B);
        mixB.setValue(0.5f);
        mixB.setInputSourceRequired(false);
        auto & mixRatio = mix->parameter().at(FieldNames::Ratio);
        mixRatio.setValue(0.25f);
        mixRatio.setInputSourceRequired(false);
        ASSERT_TRUE(model.addLink(source->portId, mix->parameter().at(FieldNames::A).getId()));
        ASSERT_TRUE(model.addLink(mix->outputs().at(FieldNames::Result).getId(), shapeInput.getId()));

        InstrumentedCpuVisitor const openCl{
          assembly, assembly.getAssemblyModelId(), nullptr, compute::ComputeBackendKind::OpenCL};
        InstrumentedCpuVisitor const webGpu{
          assembly, assembly.getAssemblyModelId(), nullptr, compute::ComputeBackendKind::WebGPU};
        auto openClWorkspace = openCl.createWorkspace();
        auto webGpuWorkspace = webGpu.createWorkspace();
        float const x = -2.5f;
        float const y = 1.5f;
        float const z = -0.25f;
        auto const expected = [&](bool const wgslRound)
        {
            float const roundedX = wgslRound ? std::nearbyint(x) : std::round(x);
            float const expression =
              std::sin(x) + std::cos(y) + std::tan(0.25f * z) + std::asin(0.25f * x) +
              std::acos(0.25f * y) + std::atan(z) + std::sinh(0.25f * x) +
              std::cosh(0.25f * y) + std::tanh(z) + std::exp(0.25f * x) +
              std::log(2.f + y) + std::log2(3.f + z) + std::log10(4.f + x) +
              std::sqrt(5.f + x) + std::abs(y - 0.5f) + std::ceil(z) + std::floor(y) +
              std::copysign(1.f, x) + (z - std::floor(z)) + roundedX + std::min(x, y) +
              std::max(y, z) + std::clamp(z, -2.f, 2.f) + std::pow(std::abs(x), 0.5f) +
              std::atan2(y, x) + std::fmod(z, 2.f) + (y - 3.f * std::floor(y / 3.f)) +
              (0.f < 1.f ? x : y) +
              Eigen::Vector3f{std::sin(x), std::sin(y), std::sin(z)}.norm() +
              Eigen::Vector3f{std::cos(0.25f * x), std::cos(0.25f * y), std::cos(0.25f * z)}
                .dot(Eigen::Vector3f{1.f, 2.f, 3.f}) +
              Eigen::Vector3f{x, y, z}.cross(Eigen::Vector3f{0.5f, -0.25f, 2.f}).norm();
            return expression + (0.5f - expression) * 0.25f;
        };
        auto const openClValue = openCl.evaluateInstrumented({x, y, z}, openClWorkspace);
        auto const webGpuValue = webGpu.evaluateInstrumented({x, y, z}, webGpuWorkspace);
        EXPECT_NEAR(openClValue.value.distance, expected(false), 1.e-4f);
        EXPECT_NEAR(webGpuValue.value.distance, expected(true), 1.e-4f);
        EXPECT_NEAR(webGpuValue.value.distance - openClValue.value.distance, 0.75f, 1.e-5f);
        EXPECT_TRUE(openClValue.gradient.has_value());
        EXPECT_TRUE(webGpuValue.gradient.has_value());
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_MeshFastWindingNumberUsesPreparedSnapshot)
    {
        std::array<float4, 4> const vertices{{{0.f, 0.f, 0.f, 0.f},
                                             {1.f, 0.f, 0.f, 0.f},
                                             {0.f, 1.f, 0.f, 0.f},
                                             {0.f, 0.f, 1.f, 0.f}}};
        std::array<TriangleIndices, 4> const indices{{{0, 2, 1}, {0, 1, 3}, {1, 2, 3}, {0, 3, 2}}};
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::FastWindingNumber;
        config.fwnBeta = 2.f;
        config.fwnUseSignCache = false;
        config.inflationDistance = 0.01f;
        SpatialMeshResource resource{
          ResourceKey{77u, ResourceType::Mesh}, MeshBVHBuilder{}.build(vertices, indices), config};
        resource.markFwnAggregatesBuilt();
        ASSERT_NE(resource.getFwnSnapshot(), nullptr);

        CpuMeshDistance const evaluator{resource, false};
        ASSERT_EQ(evaluator.getMode(), CpuMeshDistance::Mode::FastWindingNumber);
        auto const inside = evaluator.evaluate({0.25f, 0.25f, 0.25f}, true, false);
        EXPECT_NEAR(inside[0], -0.25f / std::sqrt(3.f) - 0.01f, 1.e-5f);
        EXPECT_TRUE(std::isfinite(inside[1]));
        auto const outside = evaluator.evaluate({0.5f, 0.5f, 0.5f}, false, false);
        EXPECT_NEAR(outside[0], 0.5f / std::sqrt(3.f) - 0.01f, 1.e-5f);
    }

#if defined(GLADIUS_ENABLE_OPENVDB)
    TEST(InstrumentedCpuVisitor, EvaluateTrace_MeshNanoVdbUsesPreparedSnapshot)
    {
        openvdb::initialize();
        std::array<float4, 4> const vertices{{{0.f, 0.f, 0.f, 0.f},
                                             {4.f, 0.f, 0.f, 0.f},
                                             {0.f, 4.f, 0.f, 0.f},
                                             {0.f, 0.f, 4.f, 0.f}}};
        std::array<TriangleIndices, 4> const indices{{{0, 2, 1}, {0, 1, 3}, {1, 2, 3}, {0, 3, 2}}};
        MeshSdfEvaluationConfig config{};
        config.method = MeshSdfMethod::NanoVDB;
        config.nanovdbVoxelSize_mm = 0.1f;
        config.inflationDistance = 0.02f;
        SpatialMeshResource resource{
          ResourceKey{78u, ResourceType::Mesh}, MeshBVHBuilder{}.build(vertices, indices), config};
        ASSERT_FALSE(resource.hasNanoVdbBuildIssue());
        ASSERT_NE(resource.getNanoVdbSnapshot(), nullptr);

        CpuMeshDistance const evaluator{resource, false};
        ASSERT_EQ(evaluator.getMode(), CpuMeshDistance::Mode::NanoVdb);
        auto const inside = evaluator.evaluate({1.f, 0.9f, 0.8f}, true, false);
        EXPECT_TRUE(std::isfinite(inside[0]));
        EXPECT_LT(inside[0], 0.f);
        EXPECT_TRUE(std::isfinite(inside[1]));
        auto const outside = evaluator.evaluate({2.f, 2.f, 2.f}, false, false);
        EXPECT_TRUE(std::isfinite(outside[0]));
        EXPECT_GT(outside[0], 0.f);
    }

    TEST(InstrumentedCpuVisitor, EvaluateTrace_VdbImageUsesDetachedGridAndTrilinearPartials)
    {
        openvdb::initialize();
        auto source = openvdb::FloatGrid::create(-1.f);
        source->tree().setValueOn({0, 0, 0}, 0.f);
        source->tree().setValueOn({1, 0, 0}, 1.f);
        ResourceId const imageId = 44u;
        ResourceKey const key{imageId, ResourceType::Vdb};
        ResourceManager resources{nullptr, {}};
        resources.addResource(key, openvdb::GridBase::Ptr{source});

        Assembly assembly;
        auto & model = *assembly.assemblyModel();
        model.createBeginEndWithDefaultInAndOuts();
        auto * resource = model.create<Resource>();
        auto * sampler = model.create<ImageSampler>();
        resource->parameter().at(FieldNames::ResourceId).setValue(imageId);
        for (auto const & axis : {FieldNames::TileStyleU, FieldNames::TileStyleV, FieldNames::TileStyleW})
        {
            sampler->parameter().at(axis).setValue(static_cast<int>(TTS_CLAMP));
        }
        ASSERT_TRUE(model.addLink(resource->getOutputValue().getId(),
                                  sampler->parameter().at(FieldNames::ResourceId).getId()));
        ASSERT_TRUE(model.addLink(model.getBeginNode()->outputs().at(FieldNames::Pos).getId(),
                                  sampler->parameter().at(FieldNames::UVW).getId()));
        ASSERT_TRUE(model.addLink(sampler->outputs().at(FieldNames::Alpha).getId(),
                                  model.getEndNode()->parameter().at(FieldNames::Shape).getId()));

        InstrumentedCpuVisitor const evaluator{
          assembly, assembly.getAssemblyModelId(), &resources,
          compute::ComputeBackendKind::OpenCL};
        auto workspace = evaluator.createWorkspace();
        resources.deleteResource(key);
        source->tree().setValueOn({0, 0, 0}, 100.f);

        auto const trace = evaluator.evaluateTrace({0.25f, 0.f, 0.f}, workspace);
        EXPECT_FLOAT_EQ(trace.value.distance, 0.25f);
        ASSERT_TRUE(trace.gradient);
        EXPECT_FLOAT_EQ(trace.gradient->x, 1.f);
        EXPECT_FLOAT_EQ(trace.gradient->y, 0.f);
        EXPECT_FLOAT_EQ(trace.gradient->z, 0.f);
    }
#endif
}

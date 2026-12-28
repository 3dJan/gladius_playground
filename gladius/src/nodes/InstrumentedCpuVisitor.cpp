#include "InstrumentedCpuOps.h"

#include "Assembly.h"
#include "BeamLatticeResource.h"
#include "CpuBeamLattice.h"
#include "CpuImageSampling.h"
#include "CpuMeshDistance.h"
#include "ImagePayloadSerializer.h"
#include "ImageStackResource.h"
#include "Model.h"
#include "ModelUtils.h"
#include "SpatialMeshResource.h"
#include "Visitor.h"
#include "compute/ComputeBackend.h"

#if defined(GLADIUS_ENABLE_OPENVDB)
#include "VdbResource.h"
#endif

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace gladius::nodes
{
    class InstrumentedCpuVisitor::Compiler : public Visitor
    {
      public:
        Compiler(InstrumentedCpuVisitor & target,
                 Assembly & assembly,
                 ResourceId const root,
                 ResourceManager const * resources,
                 std::optional<compute::ComputeBackendKind> const backend,
                 bool const includeTranslucency)
            : m_target(target)
            , m_assembly(assembly)
            , m_resources(resources)
            , m_backend(backend)
        {
            for (int component = 0; component < 3; ++component)
            {
                emit(Op::Constant);
            }
            auto model = findModel(root);
            Frame frame{*model, {{FieldNames::Pos, {0, 1, 2}}}, {}, {}};
            m_frame = &frame;
            m_activeModels.insert(root);
            auto const & outputs = getEnd(*model).constParameter();
            auto const shape = outputs.find(FieldNames::Shape);
            if (shape == outputs.end())
            {
                throw std::invalid_argument("CPU evaluator: missing root shape output");
            }
            m_target.m_shape = getScalar(getInput(shape->second));
            if (auto const color = outputs.find(FieldNames::Color); color != outputs.end())
            {
                auto const components = getInput(color->second);
                requireSize(components, 3);
                m_target.m_color = std::array{components[0], components[1], components[2]};
            }
            if (includeTranslucency && isQualifiedForTranslucency(*model))
            {
                m_target.m_translucency = getScalar(getInput(outputs.at(FieldNames::Translucency)));
            }
        }

      private:
        using Components = std::vector<Slot>;
        using Arguments = std::map<ParameterName, Components>;

        struct Frame
        {
            Model & model;
            Arguments arguments;
            std::map<PortId, Components> ports;
            std::set<NodeId> active;
        };

        SharedModel findModel(ResourceId const id)
        {
            auto model = m_assembly.findModel(id);
            if (!model)
            {
                throw std::invalid_argument("CPU evaluator: missing function " +
                                            std::to_string(id));
            }
            return model;
        }

        End const & getEnd(Model & model)
        {
            if (auto const * end = model.getEndNode())
            {
                return *end;
            }
            throw std::invalid_argument("CPU evaluator: function has no End node");
        }

        Slot emit(Op const op, std::array<Slot, 4> inputs = {}, float const literal = 0.f)
        {
            m_target.m_code.push_back({op, inputs, literal});
            return m_target.m_code.size() - 1;
        }

        Slot constant(float const value)
        {
            return emit(Op::Constant, {}, value);
        }

        Slot emitResourceSample(Components const & position, ResourceSample sample)
        {
            requireSize(position, 3);
            auto const index = m_target.m_resourceSamples.size();
            m_target.m_resourceSamples.push_back(std::move(sample));
            return emit(Op::Sample, {position[0], position[1], position[2], index});
        }

        void requireSize(Components const & value, std::size_t const size)
        {
            if (value.size() != size)
            {
                throw std::invalid_argument("CPU evaluator: incompatible port dimensions");
            }
        }

        Slot getScalar(Components const & value)
        {
            requireSize(value, 1);
            return value.front();
        }

        Components getInput(VariantParameter const & parameter)
        {
            if (auto const & source = parameter.getConstSource())
            {
                auto const * port = m_frame->model.getPort(source->portId);
                auto const node = m_frame->model.getNode(source->nodeId);
                if (!port || !node || port->getParentId() != source->nodeId)
                {
                    throw std::invalid_argument("CPU evaluator: input references a missing port");
                }
                if (!m_frame->ports.contains(source->portId))
                {
                    if (!m_frame->active.insert(source->nodeId).second)
                    {
                        throw std::invalid_argument("CPU evaluator: cyclic graph");
                    }
                    (*node)->accept(*this);
                    m_frame->active.erase(source->nodeId);
                }
                auto const binding = m_frame->ports.find(source->portId);
                if (binding == m_frame->ports.end())
                {
                    throw std::invalid_argument("CPU evaluator: unsupported output on " +
                                                (*node)->name());
                }
                return binding->second;
            }

            auto const value = parameter.getValue();
            if (auto const * scalar = std::get_if<float>(&value))
            {
                return {constant(*scalar)};
            }
            if (auto const * vector = std::get_if<float3>(&value))
            {
                return {constant(vector->x), constant(vector->y), constant(vector->z)};
            }
            if (auto const * matrix = std::get_if<Matrix4x4>(&value))
            {
                Components components;
                for (auto const & column : *matrix)
                {
                    for (auto const entry : column)
                    {
                        components.push_back(constant(entry));
                    }
                }
                return components;
            }
            throw std::invalid_argument("CPU evaluator: unsupported literal type");
        }

        Components getInput(NodeBase const & node, ParameterName const & name)
        {
            auto const input = node.constParameter().find(name);
            if (input == node.constParameter().end())
            {
                throw std::invalid_argument("CPU evaluator: missing " + node.name() + " input " +
                                            name);
            }
            return bindInput(node, name, input->second);
        }

        Components bindInput(NodeBase const & node,
                             ParameterName const & name,
                             VariantParameter const & parameter)
        {
            auto values = getInput(parameter);
            if (!m_recordBindings)
            {
                return values;
            }
            for (auto & slot : values)
            {
                slot = emit(Op::Copy, {slot});
            }
            m_target.m_bindings.push_back({{m_frame->model.getResourceId(),
                                            m_callStack,
                                            node.getId(),
                                            {},
                                            node.name(),
                                            name,
                                            true,
                                            {},
                                            {},
                                            {}},
                                           values});
            return values;
        }

        void bind(NodeBase const & node, PortName const & output, Components values)
        {
            auto const & port = node.outputs().at(output);
            if (!m_recordBindings)
            {
                m_frame->ports.emplace(port.getId(), std::move(values));
                return;
            }
            for (auto & slot : values)
            {
                slot = emit(Op::Copy, {slot});
            }
            m_frame->ports.emplace(port.getId(), values);
            m_target.m_bindings.push_back({{m_frame->model.getResourceId(),
                                            m_callStack,
                                            node.getId(),
                                            port.getId(),
                                            node.name(),
                                            output,
                                            false,
                                            {},
                                            {},
                                            {}},
                                           std::move(values)});
        }

        void visit(Begin & node) override
        {
            for (auto const & [name, argument] : m_frame->arguments)
            {
                if (node.outputs().contains(name))
                {
                    bind(node, name, argument);
                }
            }
        }

        void visit(ImageSampler & node) override
        {
            auto const id = resolveResourceId(node, FieldNames::ResourceId);
            if (!m_resources)
            {
                throw std::invalid_argument("CPU evaluator: no image resources available");
            }
            auto const getMode = [&node](ParameterName const & name)
            {
                auto const & parameter = node.constParameter().at(name);
                auto const value = parameter.getValue();
                if (auto const * mode = std::get_if<int>(&value); mode && !parameter.getConstSource())
                {
                    return *mode;
                }
                throw std::invalid_argument("CPU evaluator: image sampling mode must be an integer literal");
            };
            auto const filter = getMode(FieldNames::Filter);
            std::array const tiles{getMode(FieldNames::TileStyleU), getMode(FieldNames::TileStyleV),
                                   getMode(FieldNames::TileStyleW)};
            if ((filter != SF_NEAREST && filter != SF_LINEAR) ||
                std::ranges::any_of(tiles, [](int const mode) { return mode < TTS_REPEAT || mode > TTS_NONE; }))
            {
                throw std::invalid_argument("CPU evaluator: invalid image sampling mode");
            }
            auto const uvw = getInput(node, FieldNames::UVW);
#if defined(GLADIUS_ENABLE_OPENVDB)
            ResourceKey const vdbKey{id, ResourceType::Vdb};
            if (m_backend != compute::ComputeBackendKind::WebGPU && m_resources->hasResource(vdbKey))
            {
                auto & snapshot = m_voxelImages[id];
                if (!snapshot)
                {
                    auto const * resource =
                      dynamic_cast<VdbResource const *>(&m_resources->getResource(vdbKey));
                    if (!resource)
                    {
                        throw std::invalid_argument("CPU evaluator: invalid VDB image " +
                                                    std::to_string(id));
                    }
                    snapshot = std::make_shared<CpuVoxelImage const>(CpuVoxelImage{
                      resource->getGridSize(), resource->createVoxelSampler()});
                }
                // OpenCL's VDB image path always interpolates and broadcasts one scalar to RGBA.
                auto const value = emitResourceSample(uvw,
                  [image = snapshot, tiles](float3 const point, bool const differentiate)
                  { return sampleCpuVoxelImage(*image, tiles, point, differentiate); });
                bind(node, FieldNames::Color, {value, value, value});
                bind(node, FieldNames::Alpha, {value});
                return;
            }
#endif
            auto & payload = m_images[id];
            if (!payload)
            {
                ResourceKey const key{id, ResourceType::ImageStack};
                if (!m_resources->hasResource(key))
                {
                    if (m_backend == compute::ComputeBackendKind::WebGPU &&
                        m_resources->hasResource(ResourceKey{id, ResourceType::Vdb}))
                    {
                        throw std::invalid_argument("CPU evaluator: WebGPU requires a dense stack for VDB image " +
                                                    std::to_string(id));
                    }
                    throw std::invalid_argument("CPU evaluator: missing dense image stack " +
                                                std::to_string(id));
                }
                auto const * image =
                  dynamic_cast<ImageStackResource const *>(&m_resources->getResource(key));
                if (!image || image->getImageStack()->empty())
                {
                    throw std::invalid_argument("CPU evaluator: invalid dense image stack " +
                                                std::to_string(id));
                }
                payload = std::make_shared<std::vector<std::uint32_t> const>(
                  io::serializeImageStackPayload(*image->getImageStack()));
            }
            auto const addChannel = [&](std::size_t const channel)
            {
                return emitResourceSample(uvw, [pixels = payload, tiles, linear = filter == SF_LINEAR, channel](
                                   float3 const point, bool const differentiate)
                                 { return sampleCpuImage(*pixels, tiles, linear, channel, point, differentiate); });
            };
            bind(node, FieldNames::Color, {addChannel(0), addChannel(1), addChannel(2)});
            bind(node, FieldNames::Alpha, {addChannel(3)});
        }

        void visit(SignedDistanceToBeamLattice & node) override
        {
            auto const id = resolveResourceId(node, FieldNames::BeamLattice);
            auto & lattice = m_beams[id];
            if (!lattice)
            {
                ResourceKey const key{id, ResourceType::BeamLattice};
                if (!m_resources || !m_resources->hasResource(key))
                {
                    throw std::invalid_argument("CPU evaluator: missing beam lattice " + std::to_string(id));
                }
                auto const * resource =
                  dynamic_cast<BeamLatticeResource const *>(&m_resources->getResource(key));
                if (!resource)
                {
                    throw std::invalid_argument("CPU evaluator: invalid beam lattice " + std::to_string(id));
                }
                lattice = std::make_shared<CpuBeamLattice const>(
                  *resource, m_backend == compute::ComputeBackendKind::WebGPU);
            }
            auto const output = emitResourceSample(
              getInput(node, FieldNames::Pos),
              [snapshot = lattice](float3 const point, bool const differentiate)
              { return snapshot->evaluate(point, differentiate); });
            bind(node, FieldNames::Distance, {output});
        }

        void visit(SignedDistanceToMesh & node) override
        {
            emitMeshDistance(node, false);
        }

        void visit(UnsignedDistanceToMesh & node) override
        {
            emitMeshDistance(node, true);
        }

        void emitMeshDistance(NodeBase & node, bool const unsignedDistance)
        {
            auto const id = resolveResourceId(node, FieldNames::Mesh);
            auto & mesh = m_meshes[id];
            if (!mesh)
            {
                ResourceKey const key{id, ResourceType::Mesh};
                if (!m_resources || !m_resources->hasResource(key))
                {
                    throw std::invalid_argument("CPU evaluator: missing mesh " + std::to_string(id));
                }
                auto const * resource =
                  dynamic_cast<SpatialMeshResource const *>(&m_resources->getResource(key));
                if (!resource)
                {
                    throw std::invalid_argument("CPU evaluator: unsupported mesh resource " + std::to_string(id));
                }
                mesh = std::make_shared<CpuMeshDistance const>(
                  *resource, m_backend == compute::ComputeBackendKind::WebGPU);
            }
            auto const output = emitResourceSample(
              getInput(node, FieldNames::Pos),
              [snapshot = mesh, unsignedDistance](float3 const point, bool const differentiate)
              { return snapshot->evaluate(point, differentiate, unsignedDistance); });
            bind(node, FieldNames::Distance, {output});
        }

        ResourceId resolveResourceId(NodeBase const & node, ParameterName const & name)
        {
            auto const & input = node.constParameter().at(name);
            auto value = input.getValue();
            if (auto const & source = input.getConstSource())
            {
                auto const resource = m_frame->model.getNode(source->nodeId);
                auto const * port = m_frame->model.getPort(source->portId);
                if (!resource || (*resource)->name() != "Resource" || !port ||
                    port->getParentId() != source->nodeId)
                {
                    throw std::invalid_argument("CPU evaluator: unsupported " + name + " source");
                }
                value = (*resource)->constParameter().at(FieldNames::ResourceId).getValue();
            }
            else if (name != FieldNames::FunctionId)
            {
                throw std::invalid_argument("CPU evaluator: " + name + " must reference a Resource node");
            }
            if (auto const * id = std::get_if<ResourceId>(&value))
            {
                return *id;
            }
            throw std::invalid_argument("CPU evaluator: invalid " + name);
        }

        ResourceId resolveFunctionId(NodeBase const & node)
        {
            return resolveResourceId(node, FieldNames::FunctionId);
        }

        template <typename SelectOutput>
        Arguments compileCall(NodeId const callerId,
                              ResourceId const id,
                              Arguments arguments,
                              SelectOutput selectOutput,
                              bool const recordBindings = true)
        {
            auto model = findModel(id);
            Frame called{*model, std::move(arguments), {}, {}};
            if (!m_activeModels.insert(id).second)
            {
                throw std::invalid_argument("CPU evaluator: recursive function call");
            }
            auto * caller = m_frame;
            bool const savedBindingState = m_recordBindings;
            m_frame = &called;
            m_recordBindings = m_recordBindings && recordBindings;
            m_callStack.push_back(callerId);
            Arguments results;
            for (auto const & [name, output] : getEnd(*model).constParameter())
            {
                if (selectOutput(name))
                {
                    results.emplace(name, getInput(output));
                }
            }
            m_callStack.pop_back();
            m_frame = caller;
            m_recordBindings = savedBindingState;
            m_activeModels.erase(id);
            return results;
        }

        void visit(FunctionCall & node) override
        {
            Arguments arguments;
            for (auto const & [name, argument] : node.getArguments())
            {
                arguments.emplace(name, bindInput(node, name, *argument));
            }
            auto results = compileCall(node.getId(), resolveFunctionId(node), std::move(arguments),
                                       [&node](auto const & name) { return node.outputs().contains(name); });
            for (auto & [name, result] : results)
            {
                bind(node, name, std::move(result));
            }
        }

        template <typename Node>
        void emitSampledGradient(Node & node, bool const normalizeDistance)
        {
            auto const function = resolveFunctionId(node);
            auto const & inputName = node.getSelectedVectorInput();
            auto const & outputName = node.getSelectedScalarOutput();
            Arguments arguments;
            for (auto const & [name, parameter] : node.constParameter())
            {
                if (parameter.isArgument())
                {
                    arguments.emplace(name, bindInput(node, name, parameter));
                }
            }
            auto const input = arguments.find(inputName);
            if (input == arguments.end() || outputName.empty())
            {
                throw std::invalid_argument("CPU evaluator: gradient needs a vector input and scalar output");
            }
            auto const base = input->second;
            requireSize(base, 3);
            auto const evaluate = [&](bool const recordBindings)
            {
                auto result = compileCall(
                  node.getId(), function, arguments,
                  [&outputName](auto const & name) { return name == outputName; }, recordBindings);
                auto const selected = result.find(outputName);
                if (selected == result.end())
                {
                    throw std::invalid_argument("CPU evaluator: missing gradient output " + outputName);
                }
                return getScalar(selected->second);
            };

            auto const epsilon = constant(1.e-8f);
            auto const rawStep = getScalar(getInput(node, FieldNames::StepSize));
            auto const step = emit(Op::Max, {epsilon, emit(Op::Abs, {rawStep})});
            auto const width = emit(Op::Multiply, {constant(2.f), step});
            Components gradient;
            gradient.reserve(3);
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                input->second[axis] = emit(Op::Add, {base[axis], step});
                auto const positive = evaluate(false);
                input->second[axis] = emit(Op::Subtract, {base[axis], step});
                auto const negative = evaluate(false);
                input->second[axis] = base[axis];
                gradient.push_back(emit(Op::Divide, {emit(Op::Subtract, {positive, negative}), width}));
            }
            auto const magnitude = emit(Op::Sqrt, {dot(gradient, gradient)});
            if (normalizeDistance)
            {
                auto const distance = evaluate(true);
                auto const denominator = emit(Op::Max, {epsilon, magnitude});
                bind(node, FieldNames::Result, {emit(Op::Divide, {distance, denominator})});
                return;
            }
            auto const zero = constant(0.f);
            auto normalized = gradient;
            for (auto & slot : normalized)
            {
                slot = emit(Op::Select, {epsilon, magnitude, emit(Op::Divide, {slot, magnitude}), zero});
            }
            bind(node, FieldNames::NormalizedGradient, std::move(normalized));
            bind(node, FieldNames::Gradient, std::move(gradient));
            bind(node, FieldNames::Magnitude, {magnitude});
        }

        void visit(FunctionGradient & node) override
        {
            emitSampledGradient(node, false);
        }

        void visit(NormalizeDistanceField & node) override
        {
            emitSampledGradient(node, true);
        }

        Slot dot(Components const & a, Components const & b)
        {
            requireSize(a, 3);
            requireSize(b, 3);
            auto const xy =
              emit(Op::Add, {emit(Op::Multiply, {a[0], b[0]}), emit(Op::Multiply, {a[1], b[1]})});
            return emit(Op::Add, {xy, emit(Op::Multiply, {a[2], b[2]})});
        }

        void visit(Inverse & node) override
        {
            if (m_backend == compute::ComputeBackendKind::WebGPU)
            {
                throw std::invalid_argument("CPU evaluator: Inverse is not supported by the WebGPU renderer");
            }

            auto const matrix = getInput(node, FieldNames::A);
            requireSize(matrix, 16);
            auto const cofactor = [&](std::size_t const row, std::size_t const column)
            {
                std::array<Slot, 9> minor{};
                std::size_t index = 0;
                for (std::size_t j = 0; j < 4; ++j)
                {
                    for (std::size_t i = 0; i < 4; ++i)
                    {
                        if (i != row && j != column)
                        {
                            minor[index++] = matrix[j * 4 + i];
                        }
                    }
                }
                auto const product = [&](std::size_t a, std::size_t b)
                { return emit(Op::Multiply, {minor[a], minor[b]}); };
                auto const difference = [&](std::size_t a, std::size_t b, std::size_t c, std::size_t d)
                { return emit(Op::Subtract, {product(a, b), product(c, d)}); };
                auto const first = emit(Op::Multiply, {minor[0], difference(4, 8, 5, 7)});
                auto const second = emit(Op::Multiply, {minor[1], difference(3, 8, 5, 6)});
                auto const third = emit(Op::Multiply, {minor[2], difference(3, 7, 4, 6)});
                auto const value = emit(Op::Add, {emit(Op::Subtract, {first, second}), third});
                return (row + column) % 2 == 0 ? value
                                              : emit(Op::Subtract, {constant(0.f), value});
            };

            Components adjugate;
            adjugate.reserve(16);
            for (std::size_t column = 0; column < 4; ++column)
            {
                for (std::size_t row = 0; row < 4; ++row)
                {
                    adjugate.push_back(cofactor(column, row));
                }
            }
            auto determinant = emit(Op::Multiply, {matrix[0], adjugate[0]});
            for (std::size_t column = 1; column < 4; ++column)
            {
                determinant = emit(Op::Add,
                                   {determinant, emit(Op::Multiply, {matrix[column * 4], adjugate[column]})});
            }
            for (auto & slot : adjugate)
            {
                slot = emit(Op::Divide, {slot, determinant});
            }
            bind(node, FieldNames::Matrix, std::move(adjugate));
        }

        void visit(Pow & node) override
        {
            auto const base = getScalar(getInput(node, FieldNames::Base));
            auto const exponent = getScalar(getInput(node, FieldNames::Exponent));
            bind(node, FieldNames::Value, {emit(Op::Pow, {base, exponent})});
        }

        void visit(NodeBase & node) override
        {
            auto const & type = node.name();
            auto const input = [this, &node](ParameterName const & name)
            { return getInput(node, name); };
            auto const scalar = [this, &input](ParameterName const & name)
            { return getScalar(input(name)); };

            if (type == "ConstantScalar")
            {
                return bind(node, FieldNames::Value, input(FieldNames::Value));
            }
            if (type == "ConstantVector" || type == "ComposeVector")
            {
                return bind(node,
                            type == "ConstantVector" ? FieldNames::Vector : FieldNames::Result,
                            {scalar(FieldNames::X), scalar(FieldNames::Y), scalar(FieldNames::Z)});
            }
            if (type == "DecomposeVector")
            {
                auto const vector = input(FieldNames::A);
                requireSize(vector, 3);
                bind(node, FieldNames::X, {vector[0]});
                bind(node, FieldNames::Y, {vector[1]});
                return bind(node, FieldNames::Z, {vector[2]});
            }
            if (type == "ConstantMatrix" || type == "ComposeMatrix")
            {
                Components matrix;
                for (char column = '0'; column <= '3'; ++column)
                {
                    for (char row = '0'; row <= '3'; ++row)
                    {
                        matrix.push_back(scalar(std::string{'m', column, row}));
                    }
                }
                return bind(node,
                            type == "ConstantMatrix" ? FieldNames::Matrix : FieldNames::Result,
                            std::move(matrix));
            }
            if (type == "Transpose" || type == "DecomposeMatrix")
            {
                auto const matrix = input(type == "Transpose" ? FieldNames::A : FieldNames::Matrix);
                requireSize(matrix, 16);
                Components transposed;
                for (std::size_t column = 0; column < 4; ++column)
                {
                    for (std::size_t row = 0; row < 4; ++row)
                    {
                        if (type == "Transpose")
                        {
                            transposed.push_back(matrix[row * 4 + column]);
                        }
                        else
                        {
                            auto const index = m_backend == compute::ComputeBackendKind::WebGPU
                                                 ? row * 4 + column
                                                 : column * 4 + row;
                            bind(node,
                                 "m" + std::to_string(column) + std::to_string(row),
                                 {matrix[index]});
                        }
                    }
                }
                if (type == "Transpose")
                {
                    bind(node, FieldNames::Matrix, std::move(transposed));
                }
                return;
            }
            if (type == "ComposeMatrixFromColumns" || type == "ComposeMatrixFromRows")
            {
                std::array<ParameterName, 4> const names =
                  type == "ComposeMatrixFromColumns"
                    ? std::array<ParameterName, 4>{FieldNames::Col0,
                                                   FieldNames::Col1,
                                                   FieldNames::Col2,
                                                   FieldNames::Col3}
                    : std::array<ParameterName, 4>{
                        FieldNames::Row0, FieldNames::Row1, FieldNames::Row2, FieldNames::Row3};
                Components matrix;
                for (auto const & name : names)
                {
                    auto const vector = input(name);
                    requireSize(vector, 3);
                    matrix.insert(matrix.end(), vector.begin(), vector.end());
                    matrix.push_back(constant(name == names.back() ? 1.f : 0.f));
                }
                if ((type == "ComposeMatrixFromColumns") !=
                    (m_backend == compute::ComputeBackendKind::WebGPU))
                {
                    for (std::size_t i = 0; i < 4; ++i)
                    {
                        for (std::size_t j = 0; j < i; ++j)
                        {
                            std::swap(matrix[i * 4 + j], matrix[j * 4 + i]);
                        }
                    }
                }
                return bind(node, FieldNames::Result, std::move(matrix));
            }
            if (type == "Length" || type == "DotProduct")
            {
                auto const a = input(FieldNames::A);
                Slot const result =
                  type == "Length" ? emit(Op::Sqrt, {dot(a, a)}) : dot(a, input(FieldNames::B));
                return bind(node, FieldNames::Result, {result});
            }
            if (type == "VectorFromScalar")
            {
                auto const a = scalar(FieldNames::A);
                return bind(node, FieldNames::Result, {a, a, a});
            }
            if (type == "CrossProduct")
            {
                auto const a = input(FieldNames::A);
                auto const b = input(FieldNames::B);
                requireSize(a, 3);
                requireSize(b, 3);
                Components result;
                for (std::size_t i = 0; i < 3; ++i)
                {
                    auto const j = (i + 1) % 3;
                    auto const k = (i + 2) % 3;
                    result.push_back(
                      emit(Op::Subtract,
                           {emit(Op::Multiply, {a[j], b[k]}), emit(Op::Multiply, {a[k], b[j]})}));
                }
                return bind(node, FieldNames::Result, std::move(result));
            }
            if (type == "Transformation" || type == "MatrixVectorMultiplication")
            {
                bool const transform = type == "Transformation";
                auto const matrix = input(transform ? FieldNames::Transformation : FieldNames::A);
                auto const vector = input(transform ? FieldNames::Pos : FieldNames::B);
                requireSize(matrix, 16);
                requireSize(vector, 3);
                Components result;
                for (std::size_t row = 0; row < 3; ++row)
                {
                    result.push_back(
                      emit(Op::Add,
                           {dot({matrix[row], matrix[row + 4], matrix[row + 8]}, vector),
                            matrix[row + 12]}));
                }
                return bind(
                  node, transform ? FieldNames::Pos : FieldNames::Result, std::move(result));
            }
            if (type == "BoxMinMax")
            {
                auto const position = input(FieldNames::Pos);
                auto const low = input(FieldNames::Min);
                auto const high = input(FieldNames::Max);
                requireSize(position, 3);
                requireSize(low, 3);
                requireSize(high, 3);
                auto const zero = constant(0.f);
                auto const half = constant(0.5f);
                Components d;
                Components outside;
                for (std::size_t i = 0; i < 3; ++i)
                {
                    auto const extent =
                      emit(Op::Multiply, {half, emit(Op::Subtract, {high[i], low[i]})});
                    auto const center = emit(Op::Add, {extent, low[i]});
                    d.push_back(
                      emit(Op::Subtract,
                           {emit(Op::Abs, {emit(Op::Subtract, {position[i], center})}), extent}));
                    outside.push_back(emit(Op::Max, {d.back(), zero}));
                }
                auto const interior =
                  emit(Op::Min, {emit(Op::Max, {d[0], emit(Op::Max, {d[1], d[2]})}), zero});
                auto const exterior = emit(Op::BoxExteriorLength, {outside[0], outside[1], outside[2]});
                return bind(node, FieldNames::Shape, {emit(Op::Add, {interior, exterior})});
            }

            emitElementwise(node);
        }

        void emitElementwise(NodeBase & node)
        {
            struct Operation
            {
                std::string_view type;
                Op op;
                std::initializer_list<char const *> inputs;
            };
            auto const & a = FieldNames::A;
            auto const & b = FieldNames::B;
            Operation const operations[] = {
              {"Addition", Op::Add, {a, b}},
              {"Subtraction", Op::Subtract, {a, b}},
              {"Multiplication", Op::Multiply, {a, b}},
              {"Division", Op::Divide, {a, b}},
              {"Min", Op::Min, {a, b}},
              {"Max", Op::Max, {a, b}},
              {"Abs", Op::Abs, {a}},
              {"Sqrt", Op::Sqrt, {a}},
              {"Sine", Op::Sin, {a}},
              {"Cosine", Op::Cos, {a}},
              {"Tangent", Op::Tan, {a}},
              {"ArcSin", Op::Asin, {a}},
              {"ArcCos", Op::Acos, {a}},
              {"ArcTan", Op::Atan, {a}},
              {"ArcTan2", Op::Atan2, {a, b}},
              {"SinH", Op::Sinh, {a}},
              {"CosH", Op::Cosh, {a}},
              {"TanH", Op::Tanh, {a}},
              {"Exp", Op::Exp, {a}},
              {"Log", Op::Log, {a}},
              {"Log2", Op::Log2, {a}},
              {"Log10", Op::Log10, {a}},
              {"Fmod", Op::Fmod, {a, b}},
              {"Mod", Op::Mod, {a, b}},
              {"Round", Op::Round, {a}},
              {"Ceil", Op::Ceil, {a}},
              {"Floor", Op::Floor, {a}},
              {"Sign", Op::Sign, {a}},
              {"Fract", Op::Fract, {a}},
              {"Mix", Op::Mix, {a, b, FieldNames::Ratio}},
              {"Clamp", Op::Clamp, {a, FieldNames::Min, FieldNames::Max}},
              {"Select", Op::Select, {a, b, FieldNames::C, FieldNames::D}}};

            auto const * operation = std::ranges::find(operations, node.name(), &Operation::type);
            if (operation == std::end(operations))
            {
                throw std::invalid_argument("CPU evaluator: unsupported node " + node.name());
            }
            auto op = operation->op;
            if (m_backend == compute::ComputeBackendKind::WebGPU)
            {
                switch (op)
                {
                case Op::Fmod:
                    op = Op::WgslFmod;
                    break;
                case Op::Round:
                    op = Op::RoundEven;
                    break;
                case Op::Fract:
                    op = Op::WgslFract;
                    break;
                default:
                    break;
                }
            }
            std::array<Components, 4> inputs;
            std::size_t size = 1;
            std::size_t argument = 0;
            for (auto const * name : operation->inputs)
            {
                auto & components = inputs[argument++];
                components = getInput(node, name);
                size = std::max(size, components.size());
            }
            Components result;
            result.reserve(size);
            if (op == Op::Multiply && size == 16 &&
                m_backend == compute::ComputeBackendKind::WebGPU)
            {
                requireSize(inputs[0], size);
                requireSize(inputs[1], size);
                for (std::size_t column = 0; column < 4; ++column)
                {
                    for (std::size_t row = 0; row < 4; ++row)
                    {
                        auto sum = emit(Op::Multiply, {inputs[0][row], inputs[1][column * 4]});
                        for (std::size_t k = 1; k < 4; ++k)
                        {
                            auto const term =
                              emit(Op::Multiply, {inputs[0][k * 4 + row], inputs[1][column * 4 + k]});
                            sum = emit(Op::Add, {sum, term});
                        }
                        result.push_back(sum);
                    }
                }
                return bind(node, FieldNames::Result, std::move(result));
            }
            for (std::size_t component = 0; component < size; ++component)
            {
                std::array<Slot, 4> arguments{};
                for (std::size_t i = 0; i < argument; ++i)
                {
                    if (inputs[i].size() != 1)
                    {
                        requireSize(inputs[i], size);
                    }
                    arguments[i] = inputs[i][inputs[i].size() == 1 ? 0 : component];
                }
                result.push_back(emit(op, arguments));
            }
            bind(node, FieldNames::Result, std::move(result));
        }

        InstrumentedCpuVisitor & m_target;
        Assembly & m_assembly;
        ResourceManager const * m_resources;
        std::optional<compute::ComputeBackendKind> m_backend;
        std::map<ResourceId, std::shared_ptr<std::vector<std::uint32_t> const>> m_images;
        std::map<ResourceId, std::shared_ptr<CpuBeamLattice const>> m_beams;
        std::map<ResourceId, std::shared_ptr<CpuMeshDistance const>> m_meshes;
#if defined(GLADIUS_ENABLE_OPENVDB)
        std::map<ResourceId, std::shared_ptr<CpuVoxelImage const>> m_voxelImages;
#endif
        Frame * m_frame{};
        bool m_recordBindings{true};
        std::set<ResourceId> m_activeModels;
        std::vector<NodeId> m_callStack;
    };

    InstrumentedCpuVisitor::InstrumentedCpuVisitor(Assembly & assembly,
                                                   ResourceId const root,
                                                   ResourceManager const * resources,
                                                   std::optional<compute::ComputeBackendKind> const backend,
                                                   bool const includeTranslucency)
    {
        Compiler compiler{*this, assembly, root, resources, backend, includeTranslucency};
    }

    InstrumentedCpuVisitor::Workspace InstrumentedCpuVisitor::createWorkspace() const
    {
        Workspace workspace;
        workspace.m_identity = m_workspaceIdentity;
        workspace.m_values.resize(m_code.size());
        workspace.m_sensitivity.resize(m_code.size());
        workspace.m_attribution.resize(m_code.size());
        workspace.m_trace.ports.reserve(m_bindings.size());
        for (auto const & binding : m_bindings)
        {
            auto & port = workspace.m_trace.ports.emplace_back(binding.identity);
            port.value.resize(binding.components.size());
            port.sensitivity.resize(binding.components.size());
            port.attribution.resize(binding.components.size());
        }
        return workspace;
    }

    CpuSurfaceValue InstrumentedCpuVisitor::evaluate(float3 const point,
                                                     Workspace & workspace) const
    {
        auto & values = workspace.m_values;
        if (workspace.m_identity != m_workspaceIdentity || !m_workspaceIdentity ||
            values.size() != m_code.size() || !std::isfinite(point.x) || !std::isfinite(point.y) ||
            !std::isfinite(point.z))
        {
            throw std::invalid_argument("CPU evaluator: invalid position or workspace");
        }
        values[0] = point.x;
        values[1] = point.y;
        values[2] = point.z;
        for (Slot slot = 3; slot < m_code.size(); ++slot)
        {
            auto const & instruction = m_code[slot];
            values[slot] = instruction.op == Op::Sample
                             ? sampleResource(instruction, values, false)[0]
                             : instruction.evaluate(values);
        }
        CpuSurfaceValue result{values[m_shape], std::nullopt, std::nullopt};
        if (m_color)
        {
            auto const [r, g, b] = *m_color;
            result.color.emplace(values[r], values[g], values[b]);
        }
        if (m_translucency)
        {
            result.translucency = values[*m_translucency];
        }
        return result;
    }

    std::array<float, 4> InstrumentedCpuVisitor::sampleResource(Instruction const & instruction,
                                                              std::vector<float> const & values,
                                                              bool const differentiate) const
    {
        auto const [x, y, z, resource] = instruction.inputs;
        return m_resourceSamples[resource]({values[x], values[y], values[z]}, differentiate);
    }

    void InstrumentedCpuVisitor::differentiate(std::vector<float> const & values,
                                               float const seamTolerance,
                                               std::vector<float> & adjoints) const
    {
        std::ranges::fill(adjoints, 0.f);
        adjoints[m_shape] = 1.f;
        for (Slot slot = m_code.size(); slot-- > 3;)
        {
            if (adjoints[slot] == 0.f)
            {
                continue;
            }
            auto const & instruction = m_code[slot];
            auto const partials = [&]
            {
                if (instruction.op == Op::Sample)
                {
                    auto const sample = sampleResource(instruction, values, true);
                    return std::array{sample[1], sample[2], sample[3], 0.f};
                }
                return instruction.differentiate(values, values[slot], seamTolerance);
            }();
            for (std::size_t i = 0; i < partials.size(); ++i)
            {
                if (partials[i] != 0.f)
                {
                    adjoints[instruction.inputs[i]] += adjoints[slot] * partials[i];
                }
            }
        }
    }

    std::optional<float3> InstrumentedCpuVisitor::getGradient(float const distance,
                                                            Workspace & workspace) const
    {
        auto & sensitivity = workspace.m_sensitivity;
        differentiate(workspace.m_values, 0.f, sensitivity);
        if (std::isfinite(distance) && std::isfinite(sensitivity[0]) &&
            std::isfinite(sensitivity[1]) && std::isfinite(sensitivity[2]))
        {
            return float3{sensitivity[0], sensitivity[1], sensitivity[2]};
        }
        return std::nullopt;
    }

    std::optional<float3> InstrumentedCpuVisitor::evaluateGradient(float3 const point,
                                                                 Workspace & workspace) const
    {
        return getGradient(evaluate(point, workspace).distance, workspace);
    }

    CpuSurfaceTrace const & InstrumentedCpuVisitor::evaluateTrace(float3 const point,
                                                                 Workspace & workspace,
                                                                 float const seamTolerance) const
    {
        if (!std::isfinite(seamTolerance) || seamTolerance < 0.f)
        {
            throw std::invalid_argument("CPU evaluator: invalid seam tolerance");
        }
        auto & trace = workspace.m_trace;
        trace.value = evaluate(point, workspace);
        trace.gradient = getGradient(trace.value.distance, workspace);
        auto const & values = workspace.m_values;
        auto & sensitivity = workspace.m_sensitivity;
        auto & attribution = workspace.m_attribution;
        differentiate(values, seamTolerance, attribution);
        for (std::size_t portIndex = 0; portIndex < m_bindings.size(); ++portIndex)
        {
            auto & port = trace.ports[portIndex];
            auto const & components = m_bindings[portIndex].components;
            for (std::size_t component = 0; component < components.size(); ++component)
            {
                auto const slot = components[component];
                port.value[component] = values[slot];
                port.sensitivity[component] = sensitivity[slot];
                port.attribution[component] = attribution[slot];
            }
        }
        return trace;
    }

    CpuSurfaceTrace InstrumentedCpuVisitor::evaluateInstrumented(float3 const point,
                                                                 Workspace & workspace,
                                                                 float const seamTolerance) const
    {
        return evaluateTrace(point, workspace, seamTolerance);
    }
}

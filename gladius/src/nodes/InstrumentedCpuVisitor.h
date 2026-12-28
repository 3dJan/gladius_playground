#pragma once

#include "nodesfwd.h"
#include "types.h"

#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gladius
{
    class ResourceManager;
}

namespace gladius::compute
{
    enum class ComputeBackendKind;
}

namespace gladius::nodes
{
    struct CpuSurfaceValue
    {
        float distance{};
        std::optional<float3> color;
        std::optional<float> translucency;
    };

    struct CpuPortTrace
    {
        ResourceId model{};
        std::vector<NodeId> callStack;
        NodeId node{};
        PortId port{};
        std::string nodeType;
        std::string name;
        bool isInput{};
        std::vector<float> value;
        std::vector<float> sensitivity;
        std::vector<float> attribution;
    };

    struct CpuSurfaceTrace
    {
        CpuSurfaceValue value;
        std::optional<float3> gradient;
        std::vector<CpuPortTrace> ports;
    };

    /// Compiled, detached evaluator for an editable assembly's shape and color outputs.
    /// Unsupported graph operations are rejected at preparation, rather than approximated.
    class InstrumentedCpuVisitor
    {
        struct WorkspaceIdentity {};

      public:
        class Workspace
        {
            friend class InstrumentedCpuVisitor;
            std::vector<float> m_values;
            std::vector<float> m_sensitivity;
            std::vector<float> m_attribution;
            CpuSurfaceTrace m_trace;
            std::shared_ptr<WorkspaceIdentity const> m_identity;
        };

        InstrumentedCpuVisitor(Assembly & assembly,
                               ResourceId root,
                               ResourceManager const * resources = nullptr,
                               std::optional<compute::ComputeBackendKind> backend = std::nullopt,
                               bool includeTranslucency = false);

        [[nodiscard]] Workspace createWorkspace() const;
        [[nodiscard]] CpuSurfaceValue evaluate(float3 point, Workspace & workspace) const;
        /// Evaluate the geometric gradient without producing a port trace.
        [[nodiscard]] std::optional<float3> evaluateGradient(float3 point,
                                                            Workspace & workspace) const;
        /// The returned trace remains valid until the next trace evaluation on the workspace.
        [[nodiscard]] CpuSurfaceTrace const & evaluateTrace(float3 point,
                                                          Workspace & workspace,
                                                          float seamTolerance = 0.001f) const;
        [[nodiscard]] CpuSurfaceTrace evaluateInstrumented(float3 point,
                                                           Workspace & workspace,
                                                           float seamTolerance = 0.001f) const;

      private:
        using Slot = std::size_t;
        enum class Op;
        struct Instruction
        {
            Op op{};
            std::array<Slot, 4> inputs{};
            float literal{};

            [[nodiscard]] float evaluate(std::vector<float> const & values) const;
            [[nodiscard]] std::array<float, 4> differentiate(std::vector<float> const & values,
                                                             float result,
                                                             float seamTolerance) const;
        };
        struct PortBinding
        {
            CpuPortTrace identity;
            std::vector<Slot> components;
        };
        class Compiler;
        using ResourceSample = std::function<std::array<float, 4>(float3, bool)>;

        [[nodiscard]] std::array<float, 4> sampleResource(Instruction const & instruction,
                                                          std::vector<float> const & values,
                                                          bool differentiate) const;
        [[nodiscard]] std::optional<float3> getGradient(float distance,
                                                       Workspace & workspace) const;
        void differentiate(std::vector<float> const & values,
                           float seamTolerance,
                           std::vector<float> & adjoints) const;

        std::vector<Instruction> m_code;
        std::vector<ResourceSample> m_resourceSamples;
        std::vector<PortBinding> m_bindings;
        Slot m_shape{};
        std::optional<std::array<Slot, 3>> m_color;
        std::optional<Slot> m_translucency;
        std::shared_ptr<WorkspaceIdentity const> m_workspaceIdentity =
          std::make_shared<WorkspaceIdentity>();
    };
}

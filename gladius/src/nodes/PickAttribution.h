#pragma once

#include "InstrumentedCpuVisitor.h"

#include <cstddef>
#include <string_view>

namespace gladius::nodes
{
    enum class PickRole
    {
        GeometryPrimitive,
        BooleanOrBlend,
        DomainTransform,
        FunctionInstance,
        ScalarModifier,
        Math
    };

    struct PickContribution
    {
        ResourceId model{};
        std::vector<NodeId> callStack;
        NodeId node{};
        std::string nodeType;
        PickRole role{PickRole::Math};
        float weight{};
    };

    [[nodiscard]] std::string_view getPickRoleName(PickRole role);
    [[nodiscard]] std::vector<PickContribution> rankPickContributions(CpuSurfaceTrace const & trace,
                                                                      std::size_t limit = 16);
}

#include "PickAttribution.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <stdexcept>
#include <tuple>

namespace gladius::nodes
{
    namespace
    {
        PickRole classify(std::string_view const type)
        {
            if (type == "BoxMinMax" || type == "ImageSampler" || type == "SignedDistanceToMesh" ||
                type == "UnsignedDistanceToMesh" || type == "SignedDistanceToBeamLattice")
            {
                return PickRole::GeometryPrimitive;
            }
            if (type == "Min" || type == "Max" || type == "Mix" || type == "Select")
            {
                return PickRole::BooleanOrBlend;
            }
            if (type == "Transformation" || type == "MatrixVectorMultiplication")
            {
                return PickRole::DomainTransform;
            }
            if (type == "FunctionCall")
            {
                return PickRole::FunctionInstance;
            }
            if (type == "Clamp" || type == "Addition" || type == "Subtraction")
            {
                return PickRole::ScalarModifier;
            }
            return PickRole::Math;
        }
    }

    std::string_view getPickRoleName(PickRole const role)
    {
        switch (role)
        {
        case PickRole::GeometryPrimitive:
            return "geometry_primitive";
        case PickRole::BooleanOrBlend:
            return "boolean_or_blend";
        case PickRole::DomainTransform:
            return "domain_transform";
        case PickRole::FunctionInstance:
            return "function_instance";
        case PickRole::ScalarModifier:
            return "scalar_modifier";
        case PickRole::Math:
            return "math";
        }
        throw std::invalid_argument("Unknown pick attribution role");
    }

    std::vector<PickContribution> rankPickContributions(CpuSurfaceTrace const & trace,
                                                        std::size_t const limit)
    {
        using Identity = std::tuple<ResourceId, std::vector<NodeId>, NodeId>;
        std::map<Identity, PickContribution> byNode;
        for (auto const & port : trace.ports)
        {
            if (port.isInput || port.nodeType == "Begin" || port.nodeType.starts_with("Constant"))
            {
                continue;
            }
            float weight = 0.f;
            for (float const adjoint : port.attribution)
            {
                if (std::isfinite(adjoint))
                {
                    weight = std::max(weight, std::abs(adjoint));
                }
            }
            if (weight > 0.f)
            {
                auto & contribution = byNode
                                        .try_emplace({port.model, port.callStack, port.node},
                                                     PickContribution{port.model,
                                                                      port.callStack,
                                                                      port.node,
                                                                      port.nodeType,
                                                                      classify(port.nodeType),
                                                                      weight})
                                        .first->second;
                contribution.weight = std::max(contribution.weight, weight);
            }
        }
        std::vector<PickContribution> result;
        result.reserve(byNode.size());
        for (auto & [identity, contribution] : byNode)
        {
            result.push_back(std::move(contribution));
        }
        auto const order = [](PickContribution const & lhs, PickContribution const & rhs)
        {
            if (lhs.weight != rhs.weight)
            {
                return lhs.weight > rhs.weight;
            }
            return std::tie(lhs.role, lhs.model, lhs.callStack, lhs.node) <
                   std::tie(rhs.role, rhs.model, rhs.callStack, rhs.node);
        };
        auto const count = std::min(result.size(), limit);
        std::partial_sort(result.begin(),
                          std::next(result.begin(), static_cast<std::ptrdiff_t>(count)),
                          result.end(),
                          order);
        result.resize(count);
        return result;
    }
}

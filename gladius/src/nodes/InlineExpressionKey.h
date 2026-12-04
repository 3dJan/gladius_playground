#pragma once

#include "nodesfwd.h"

#include <cstddef>
#include <cstdint>
#include <functional>

namespace gladius::nodes
{
    /// @brief Identifies one inlined output port expression by producer node and port.
    struct InlineExpressionKey
    {
        NodeId nodeId{};
        PortId portId{};

        bool operator==(InlineExpressionKey const & other) const noexcept
        {
            return nodeId == other.nodeId && portId == other.portId;
        }
    };

    struct InlineExpressionKeyHash
    {
        std::size_t operator()(InlineExpressionKey const & key) const noexcept
        {
            auto const nodeBits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(key.nodeId));
            auto const portBits = static_cast<std::uint64_t>(static_cast<std::uint32_t>(key.portId));
            auto const combined = (nodeBits << 32u) ^ portBits;
            return std::hash<std::uint64_t>{}(combined);
        }
    };
}

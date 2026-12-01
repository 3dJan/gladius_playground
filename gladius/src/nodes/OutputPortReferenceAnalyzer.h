#pragma once

#include "Visitor.h"
#include "nodesfwd.h"
#include "Parameter.h"
#include <map>
#include <set>
#include <vector>

namespace gladius::nodes
{
    /// @brief Identifies output port referenced by a parameter
    struct PortReference
    {
        NodeId nodeId{};
        PortName portName{};

        bool operator<(PortReference const & other) const
        {
            if (nodeId != other.nodeId)
            {
                return nodeId < other.nodeId;
            }
            return portName < other.portName;
        }

        bool operator==(PortReference const & other) const
        {
            return nodeId == other.nodeId && portName == other.portName;
        }
    };

    /// @brief Analyzes the node graph to determine how many times each output port is referenced
    /// This information is used to optimize code generation by inlining single-use expressions
    class OutputPortReferenceAnalyzer : public Visitor
    {
      public:
        OutputPortReferenceAnalyzer() = default;
        ~OutputPortReferenceAnalyzer() override = default;

        /// @brief Set the model to analyze
        void setModel(Model * model) override;

        /// @brief Analyze the model to build reference counts
        void analyze();

        /// @brief Get the number of times an output port is referenced
        /// @param nodeId The node ID
        /// @param portName The output port name
        /// @return The number of references
        [[nodiscard]] size_t getReferenceCount(NodeId nodeId, PortName const & portName) const;

        /// @brief Check if an output should be inlined
        ///
        /// Inlining is only allowed for outputs that are referenced exactly once and whose
        /// fully folded expression stays within the generator budgets below. Deeply nested
        /// single expressions make shader compilers recurse until they exhaust the thread
        /// stack, so over-budget outputs are emitted as variables instead.
        /// @param nodeId The node ID
        /// @param portName The output port name
        /// @return true if the output should be inlined
        [[nodiscard]] bool shouldInline(NodeId nodeId, PortName const & portName) const;

        /// @brief Nesting depth of the fully folded expression of an inlinable output
        /// @return The depth, 0 when the output is not inlined
        [[nodiscard]] std::size_t getFoldDepth(NodeId nodeId, PortName const & portName) const;

        /// @brief Length of the fully folded expression of an inlinable output
        /// @return The number of characters, 0 when the output is not inlined
        [[nodiscard]] std::size_t getFoldChars(NodeId nodeId, PortName const & portName) const;

        /// @brief Maximum nesting depth of one inlined expression.
        /// Shader compilers recurse once per level (measured ~0.9-2.3 KB per level in Dawn's
        /// tint resolver), so this keeps a folded expression far below a worker thread stack.
        inline static constexpr std::size_t MAX_INLINE_EXPRESSION_DEPTH = 16;

        /// @brief Maximum length of one inlined expression in characters.
        inline static constexpr std::size_t MAX_INLINE_EXPRESSION_CHARS = 640;

        /// @brief Check if a node is reachable from the End node
        /// @param nodeId The node ID
        /// @return true if the node is reachable
        [[nodiscard]] bool isNodeReachable(NodeId nodeId) const;

        /// @brief Get all consumers of an output port
        /// @param nodeId The node ID
        /// @param portName The output port name
        /// @return Vector of port references that consume this output
        [[nodiscard]] std::vector<PortReference> getConsumers(NodeId nodeId,
                                                               PortName const & portName) const;

        /// @brief Clear all analysis data
        void clear();

        // Visitor interface
        void visit(NodeBase & node) override;

      private:
        /// @brief Analyze a single node's parameters
        void analyzeNode(NodeBase & node);

        /// @brief Record a reference from parameter to output port
        void recordReference(VariantParameter const & param, NodeId consumingNodeId);

        /// @brief Mark reachable nodes using reverse topological order iteration
        /// This efficiently identifies which nodes can influence the End node
        void markReachableNodes();

        /// @brief Compute the folded depth/length of every single-use output port
        ///
        /// Runs in topological order, so a producer's metrics are known when its consumers are
        /// visited. Ports whose fold would exceed the budgets are left unrecorded, which both
        /// marks them as not inlinable and stops the fold from growing any further.
        void computeFoldMetrics();

        /// @brief Conservative text a single node adds to a folded expression
        /// Covers the operator, parentheses and the explicit casts OpenCL emits per operation.
        static constexpr std::size_t INLINE_NODE_TEXT_OVERHEAD = 24;

        Model * m_model = nullptr;
        std::map<PortReference, size_t> m_referenceCounts;
        std::map<PortReference, std::vector<PortReference>> m_consumers;
        std::map<PortReference, std::size_t> m_foldDepths;
        std::map<PortReference, std::size_t> m_foldChars;
        std::set<NodeId> m_reachableNodes;
        bool m_analyzed = false;
    };

} // namespace gladius::nodes

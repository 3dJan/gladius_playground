#pragma once

#include "../design/DesignGraph.h"
#include "providers/IAiProvider.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gladius
{
    class Document;
}

namespace gladius::agent
{
    /// @brief One frozen component as the integrator agent has to see and wire it
    struct FrozenComponent
    {
        std::string nodeId;
        /// @brief Display name of the component function inside the target document
        std::string functionName;
        /// @brief Resource id of `functionName` in the target document assembly
        std::uint64_t functionId = 0;
        /// @brief How the component combines with what precedes it
        ///        (`union`, `difference`, `intersection`, `smooth_union`)
        std::string composition = "union";
        /// @brief Blend radius for smooth_union, in millimetres
        double blendRadiusMm = 0.0;
        /// @brief Qualified target names of cut-like components, empty for plain solids
        std::vector<std::string> targetNames;
        /// @brief True when the function returns `(color, shape)` and calls read `.shape`
        bool hasShapePort = false;
    };

    /// @brief Everything the integration step knows before it talks to the model
    struct IntegrationRequest
    {
        std::string goal;
        /// @brief Frozen components to wire in, cuts already ordered after their targets
        std::vector<FrozenComponent> components;
        std::uint64_t rootFunctionId = 0;
        std::string rootFunctionName;
    };

    /// @brief Result of one bounded integrator agent run
    struct IntegratorRunOutcome
    {
        /// @brief Empty when the loop finished without error, otherwise the provider/loop error
        std::string error;
        std::size_t modelTurns = 0;
        std::size_t toolCalls = 0;
        TokenUsage usage;
    };

    /// @brief What one integration step (agent runs plus gates) cost and whether it worked
    struct IntegrationOutcome
    {
        /// @brief Empty on success; otherwise the concrete reason without an "Integration
        ///        failed:" prefix (the caller turns it into a warning, it never fails the run)
        std::string error;
        /// @brief Frozen components with no resolvable function; they are skipped from the
        ///        integration request and reported as a warning instead of failing the step
        std::vector<std::string> unresolvedComponents;
        /// @brief Integrator agent runs performed (one per attempt, retries included)
        std::size_t steps = 0;
        /// @brief Attempts after the first one
        std::size_t retries = 0;
        /// @brief Times the deterministic gate rejected an integrator run
        std::size_t gateFailures = 0;
        std::size_t modelTurns = 0;
        std::size_t toolCalls = 0;
        TokenUsage usage;
    };

    /// @brief Collect the frozen components the integrator must wire into the root function
    /// @details Resolves every frozen node to its assembly function (graph identity first,
    ///          display name second), orders cuts after their targets, and applies the
    ///          composition modes declared on nodes, selected variant interfaces and declarative
    ///          Feature nodes. Components with no resolvable function keep `functionId == 0` so
    ///          the caller can drop them from the request before spending an agent run on them.
    [[nodiscard]] std::vector<FrozenComponent>
    collectFrozenComponents(design::DesignGraph const & graph,
                            std::map<std::string, std::string> const & functionNameByNode,
                            Document const * document);

    /// @brief The user prompt of one integrator attempt, including optional gate feedback
    [[nodiscard]] std::string buildIntegrationPrompt(IntegrationRequest const & request,
                                                     std::string const & gateFeedback = {});

    /// @brief Deterministic post-agent gate: coverage of the frozen functions plus renderability
    /// @details Visits the root function's graph and requires every frozen component to be called
    ///          by a resolved `FunctionCall`, then requires the document to stay renderable. This
    ///          catches both the omitted-component and the broken-edit failure modes without
    ///          parsing generated text.
    /// @return Empty text when the gate passes, otherwise the concrete failure reason
    [[nodiscard]] std::string gateIntegration(Document & document,
                                              IntegrationRequest const & request);
} // namespace gladius::agent
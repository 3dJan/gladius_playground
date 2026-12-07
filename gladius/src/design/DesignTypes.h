#pragma once

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace gladius::design
{
    /// @brief Explicit phases of the systematic engineering-design process
    enum class DesignPhase
    {
        ClarifyRequirements,
        DecomposeFunctions,
        GenerateSolutionPrinciples,
        BuildSystemConcepts,
        EvaluateConcepts,
        InstantiateEnvelopes,
        DevelopComponents,
        IntegrateSystem,
        Validate,
        Refine,
        Complete
    };

    [[nodiscard]] inline char const * toString(DesignPhase phase) noexcept
    {
        switch (phase)
        {
        case DesignPhase::ClarifyRequirements:
            return "ClarifyRequirements";
        case DesignPhase::DecomposeFunctions:
            return "DecomposeFunctions";
        case DesignPhase::GenerateSolutionPrinciples:
            return "GenerateSolutionPrinciples";
        case DesignPhase::BuildSystemConcepts:
            return "BuildSystemConcepts";
        case DesignPhase::EvaluateConcepts:
            return "EvaluateConcepts";
        case DesignPhase::InstantiateEnvelopes:
            return "InstantiateEnvelopes";
        case DesignPhase::DevelopComponents:
            return "DevelopComponents";
        case DesignPhase::IntegrateSystem:
            return "IntegrateSystem";
        case DesignPhase::Validate:
            return "Validate";
        case DesignPhase::Refine:
            return "Refine";
        case DesignPhase::Complete:
            return "Complete";
        }
        return "ClarifyRequirements";
    }

    [[nodiscard]] inline DesignPhase designPhaseFromString(std::string const & str) noexcept
    {
        if (str == "DecomposeFunctions")
            return DesignPhase::DecomposeFunctions;
        if (str == "GenerateSolutionPrinciples")
            return DesignPhase::GenerateSolutionPrinciples;
        if (str == "BuildSystemConcepts")
            return DesignPhase::BuildSystemConcepts;
        if (str == "EvaluateConcepts")
            return DesignPhase::EvaluateConcepts;
        if (str == "InstantiateEnvelopes")
            return DesignPhase::InstantiateEnvelopes;
        if (str == "DevelopComponents")
            return DesignPhase::DevelopComponents;
        if (str == "IntegrateSystem")
            return DesignPhase::IntegrateSystem;
        if (str == "Validate")
            return DesignPhase::Validate;
        if (str == "Refine")
            return DesignPhase::Refine;
        if (str == "Complete")
            return DesignPhase::Complete;
        return DesignPhase::ClarifyRequirements;
    }

    enum class FidelityLevel
    {
        Symbolic,
        Envelope,
        Structural,
        Detailed
    };

    [[nodiscard]] inline char const * toString(FidelityLevel level) noexcept
    {
        switch (level)
        {
        case FidelityLevel::Symbolic:
            return "symbolic";
        case FidelityLevel::Envelope:
            return "envelope";
        case FidelityLevel::Structural:
            return "structural";
        case FidelityLevel::Detailed:
            return "detailed";
        }
        return "symbolic";
    }

    [[nodiscard]] inline FidelityLevel fidelityLevelFromString(std::string const & str) noexcept
    {
        if (str == "envelope")
            return FidelityLevel::Envelope;
        if (str == "structural")
            return FidelityLevel::Structural;
        if (str == "detailed")
            return FidelityLevel::Detailed;
        return FidelityLevel::Symbolic;
    }

    enum class DesignStatus
    {
        Proposed,
        Active,
        Frozen,
        Rejected
    };

    [[nodiscard]] inline char const * toString(DesignStatus status) noexcept
    {
        switch (status)
        {
        case DesignStatus::Proposed:
            return "proposed";
        case DesignStatus::Active:
            return "active";
        case DesignStatus::Frozen:
            return "frozen";
        case DesignStatus::Rejected:
            return "rejected";
        }
        return "proposed";
    }

    [[nodiscard]] inline DesignStatus designStatusFromString(std::string const & str) noexcept
    {
        if (str == "active")
            return DesignStatus::Active;
        if (str == "frozen")
            return DesignStatus::Frozen;
        if (str == "rejected")
            return DesignStatus::Rejected;
        return DesignStatus::Proposed;
    }

    enum class DesignNodeType
    {
        System,
        FunctionGroup,
        Function,
        Component,
        Feature
    };

    [[nodiscard]] inline char const * toString(DesignNodeType type) noexcept
    {
        switch (type)
        {
        case DesignNodeType::System:
            return "system";
        case DesignNodeType::FunctionGroup:
            return "function_group";
        case DesignNodeType::Function:
            return "function";
        case DesignNodeType::Component:
            return "component";
        case DesignNodeType::Feature:
            return "feature";
        }
        return "function";
    }

    [[nodiscard]] inline DesignNodeType designNodeTypeFromString(std::string const & str) noexcept
    {
        if (str == "system")
            return DesignNodeType::System;
        if (str == "function_group")
            return DesignNodeType::FunctionGroup;
        if (str == "component")
            return DesignNodeType::Component;
        if (str == "feature")
            return DesignNodeType::Feature;
        return DesignNodeType::Function;
    }

    struct Requirement
    {
        std::string id;
        std::string description;
        std::string category = "functional";
        bool mandatory = true;
        /// @brief True when an agent authored or derived this requirement, false for user input
        /// @details Provenance only: it never changes gating, but the leaf agents and the user
        ///          can tell an AI-derived constraint from something the user actually asked for.
        bool derivedByAi = false;
    };

    struct Constraint
    {
        std::string id;
        std::string expression;
        std::string rationale;
    };

    struct Interface
    {
        std::string id;
        std::string name;
        std::string kind;
        nlohmann::json specification = nlohmann::json::object();
    };

    /// @brief Separates calculated engineering facts from heuristic and subjective assessments
    struct Evaluation
    {
        std::vector<std::string> deterministicPassed;
        std::vector<std::string> deterministicWarnings;
        std::vector<std::string> heuristicNotes;
        std::vector<std::string> subjectiveNotes;
        double pruningScore = 0.0;
    };

    struct DesignVariant
    {
        std::string id;
        std::string nodeId;
        std::string name;
        std::string rationale;
        FidelityLevel fidelity = FidelityLevel::Symbolic;
        DesignStatus status = DesignStatus::Proposed;
        nlohmann::json parameters = nlohmann::json::object();
        std::vector<Constraint> constraints;
        std::vector<Interface> interfaces;
        Evaluation evaluation;
        uint32_t modelResourceId = 0;
        std::string functionName;
        std::vector<std::byte> previewPng;
        std::string userFeedback;
    };

    /// @brief Generated or attached visual reference image stored as a design artifact
    struct ReferenceImage
    {
        std::string id;
        std::string prompt;
        std::string caption;
        std::string linkedNodeId;
        std::string linkedVariantId;
        std::string mimeType = "image/png";
        std::vector<std::byte> pngBytes;
    };

    /// @brief Library entry a design node was imported from or exported to
    struct LibraryRef
    {
        std::string category;
        std::string name;
        std::string description;
        std::vector<std::string> tags;
        std::uint32_t functionId = 0;
    };

    /// @brief How a node's geometry combines with the rest of the body during integration
    enum class CompositionMode
    {
        Union,
        SmoothUnion,
        Difference,
        Intersection
    };

    [[nodiscard]] inline char const * toString(CompositionMode mode) noexcept
    {
        switch (mode)
        {
        case CompositionMode::Union:
            return "union";
        case CompositionMode::SmoothUnion:
            return "smooth_union";
        case CompositionMode::Difference:
            return "difference";
        case CompositionMode::Intersection:
            return "intersection";
        }
        return "union";
    }

    [[nodiscard]] inline CompositionMode compositionModeFromString(std::string const & str) noexcept
    {
        if (str == "smooth_union")
            return CompositionMode::SmoothUnion;
        if (str == "difference")
            return CompositionMode::Difference;
        if (str == "intersection")
            return CompositionMode::Intersection;
        return CompositionMode::Union;
    }

    struct DesignNode
    {
        std::string id;
        DesignNodeType type = DesignNodeType::Function;
        std::string name;
        std::vector<std::string> addressedRequirements;
        std::vector<std::string> children;
        std::vector<std::string> variantIds;
        DesignStatus status = DesignStatus::Proposed;
        /// @brief Where this component lives in the reusable library, once known
        std::optional<LibraryRef> libraryEntry;
        /// @brief How this node joins the body: a solid adds, a feature cuts or clips
        CompositionMode composition = CompositionMode::Union;
        /// @brief Blend radius of a smooth union, in millimetres
        double blendRadiusMm = 0.0;
        /// @brief Nodes this one modifies; empty means it combines with the whole body so far
        std::vector<std::string> targets;
        /// @brief Function-name prefix this node's leaf owns in the shared document
        std::string functionNamespace;
        /// @brief Function id of the selected variant's geometry, 0 until the leaf authored it
        unsigned primaryFunctionId = 0;
        /// @brief Function ids of helpers the leaf authored next to the primary function
        std::vector<unsigned> helperFunctionIds;
    };

    /// @brief Product-owner decision that closes one scrum iteration
    struct IterationDecision
    {
        /// @brief continue | complete | ask_user | redecompose
        std::string decision = "continue";
        std::string rationale;
        /// @brief Nodes the next iteration should refine
        std::vector<std::string> focusNodes;
        /// @brief Nodes the owner accepts as they are
        std::vector<std::string> acceptNodes;
        /// @brief Nodes the owner rejects; they are redesigned next iteration
        std::vector<std::string> rejectNodes;
        /// @brief Per-node instructions fed to the next leaf attempt
        std::map<std::string, std::string> instructionsByNode;
        /// @brief Requirement ids added by the owner in this review
        std::vector<std::string> addedRequirements;
        /// @brief Node ids added by the owner in this review
        std::vector<std::string> addedNodes;
    };

    struct Configuration
    {
        std::string id;
        std::string name;
        std::unordered_map<std::string, std::string> selectedVariants; // nodeId -> variantId
        Evaluation evaluation;
        bool active = false;
        std::vector<std::byte> previewPng;
        std::string userFeedback;
    };

    /// @brief Target additive manufacturing process used to select printability defaults
    enum class ManufacturingProcess
    {
        /// @brief Concept design: no manufacturing constraints are applied at all
        None,
        FDM,
        DMLS_AlSi10Mg,
        SLS_PA12,
        SLA
    };

    /// @brief Configurable manufacturing constraints for deterministic printability evaluation
    struct PrintabilityLimits
    {
        std::array<double, 3> maxBuildVolumeMm{250.0, 250.0, 250.0};
        double minWallThicknessMm = 1.2;
        double maxOverhangAngleDeg = 45.0;
        double maxUnsupportedOverhangRatio = 0.25;
        double maxBridgeLengthMm = 15.0;
        double minClearanceMm = 0.2;
        double bedZ_ToleranceMm = 0.5;
        /// @brief Powder-bed rules: enclosed unsintered powder is blocked above this volume
        double maxTrappedPowderVolumeMm3 = 0.0;
        /// @brief Powder-bed rules: closed cavities need openings of at least this area
        double minEvacuationOpeningAreaMm2 = 1.0;
    };

    [[nodiscard]] inline char const * toString(ManufacturingProcess process) noexcept
    {
        switch (process)
        {
        case ManufacturingProcess::None:
            return "unconstrained";
        case ManufacturingProcess::FDM:
            return "fdm";
        case ManufacturingProcess::DMLS_AlSi10Mg:
            return "dmls_alsi10mg";
        case ManufacturingProcess::SLS_PA12:
            return "sls_pa12";
        case ManufacturingProcess::SLA:
            return "sla";
        }
        return "fdm";
    }

    [[nodiscard]] inline ManufacturingProcess manufacturingProcessFromString(std::string const & str)
    {
        std::string lower;
        lower.reserve(str.size());
        for (char const c : str)
        {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower == "unconstrained" || lower == "none" || lower == "design_only"
            || lower == "free_form" || lower == "concept" || lower == "no_constraints")
        {
            return ManufacturingProcess::None;
        }
        if (lower == "dmls_alsi10mg" || lower == "dmls" || lower == "metal_am" || lower == "lpbf")
        {
            return ManufacturingProcess::DMLS_AlSi10Mg;
        }
        if (lower == "sls_pa12" || lower == "sls" || lower == "mjf")
        {
            return ManufacturingProcess::SLS_PA12;
        }
        if (lower == "sla" || lower == "dlp" || lower == "resin")
        {
            return ManufacturingProcess::SLA;
        }
        return ManufacturingProcess::FDM;
    }

    [[nodiscard]] inline PrintabilityLimits printabilityLimitsForProcess(ManufacturingProcess process) noexcept
    {
        PrintabilityLimits limits;
        switch (process)
        {
        case ManufacturingProcess::None:
            // Concept design never gates on these numbers, but they must still mirror the
            // "unconstrained-default" rule set instead of the FDM defaults: the values are
            // echoed back by the design tools and persisted with the graph, where FDM numbers
            // next to "unconstrained" mislead both the agent and any reader.
            limits.maxBuildVolumeMm = {1000.0, 1000.0, 1000.0};
            limits.minWallThicknessMm = 0.0;
            limits.maxOverhangAngleDeg = 90.0;
            limits.maxUnsupportedOverhangRatio = 1.0;
            limits.maxBridgeLengthMm = 1000.0;
            limits.minClearanceMm = 0.0;
            limits.minEvacuationOpeningAreaMm2 = 0.0;
            break;
        case ManufacturingProcess::FDM:
            break;
        case ManufacturingProcess::DMLS_AlSi10Mg:
            limits.maxBuildVolumeMm = {250.0, 250.0, 325.0};
            limits.minWallThicknessMm = 0.8;
            limits.maxOverhangAngleDeg = 45.0;
            limits.maxUnsupportedOverhangRatio = 0.35;
            limits.maxBridgeLengthMm = 8.0;
            limits.minClearanceMm = 0.25;
            limits.minEvacuationOpeningAreaMm2 = 12.5; // Ø4 mm vents, thin metal walls
            break;
        case ManufacturingProcess::SLS_PA12:
            limits.maxBuildVolumeMm = {300.0, 300.0, 300.0};
            limits.minWallThicknessMm = 0.8;
            limits.maxOverhangAngleDeg = 90.0;
            limits.maxUnsupportedOverhangRatio = 1.0;
            limits.maxBridgeLengthMm = 250.0;
            limits.minClearanceMm = 0.3;
            limits.minEvacuationOpeningAreaMm2 = 19.6; // Ø5 mm vents for PA12 powder flow
            break;
        case ManufacturingProcess::SLA:
            limits.maxBuildVolumeMm = {200.0, 200.0, 250.0};
            limits.minWallThicknessMm = 0.6;
            limits.maxOverhangAngleDeg = 45.0;
            limits.maxUnsupportedOverhangRatio = 0.40;
            limits.maxBridgeLengthMm = 10.0;
            limits.minClearanceMm = 0.15;
            break;
        }
        return limits;
    }
} // namespace gladius::design

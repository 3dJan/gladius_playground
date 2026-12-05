#pragma once

#include "DesignTypes.h"

#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace gladius::design
{
    struct ManufacturingReport;

    /// @brief How strongly a violated manufacturing rule blocks the design
    enum class RuleSeverity
    {
        Error,   ///< Blocking violation: configuration must not be finished
        Warning, ///< Advisory violation: finishable, but listed to the user
        Info     ///< Informational note, for example an unmeasurable metric
    };

    /// @brief Metric a rule compares against; each kind maps to one report field and limit
    enum class RuleKind
    {
        BuildVolume,       ///< dimensionsMm vs maxBuildVolumeMm
        WallThickness,     ///< minWallThicknessMm must reach the limit
        OverhangRatio,     ///< overhangRatio must stay below the limit
        BridgeSpan,        ///< maxBridgeLengthMm must stay below the limit
        TrappedPowder,     ///< trappedCavityVolumeMm3 must stay below the limit (powder beds)
        EvacuationOpening  ///< minEvacuationOpeningAreaMm2 must reach the limit (powder beds)
    };

    /// @brief Identifies which report metric a rule evaluates and how its messages read
    struct RuleDescriptor
    {
        std::string id;                    ///< Stable id used in JSON, UI and MCP
        RuleKind kind = RuleKind::WallThickness;
        char const * defaultName = "";     ///< Human-readable name for the UI
    };

    /// @brief One user-toggleable rule inside a rule set
    struct RuleSpec
    {
        std::string id;
        RuleSeverity severity = RuleSeverity::Warning;
        bool enabled = true;
    };

    /**
     * @brief Complete, user-adjustable DfAM rule set for one manufacturing process.
     * @details Limits carry every numeric threshold; rules decide which metrics are checked and
     *          how severely violations read. Loaded from resources/manufacturing_rules.json,
     *          overridden by the user config file, then by per-graph overrides.
     */
    struct ManufacturingRuleSet
    {
        std::string id;
        std::string displayName;
        /// @brief Process family: "extrusion", "powder-bed", "vat", "unconstrained"
        std::string family = "extrusion";
        PrintabilityLimits limits;
        std::vector<RuleSpec> rules;

        [[nodiscard]] nlohmann::json toJson() const;
        [[nodiscard]] bool fromJson(nlohmann::json const & json);

        /// @brief Look up a rule by id (nullptr when absent)
        [[nodiscard]] RuleSpec * findRule(std::string const & ruleId) noexcept;
        /// @brief Powder-bed families evaluate powder evacuation metrics
        [[nodiscard]] bool isPowderBed() const noexcept
        {
            return family == "powder-bed";
        }
        /// @brief Concept-design families carry no manufacturing constraints at all
        [[nodiscard]] bool isUnconstrained() const noexcept
        {
            return family == "unconstrained";
        }
    };

    /// @brief Result of comparing one enabled rule against a measured metric
    struct RuleFinding
    {
        std::string ruleId;
        RuleSeverity severity = RuleSeverity::Info;
        bool violated = false;
        /// @brief false when the metric could not be measured: never reads as a pass
        bool measured = false;
        double measuredValue = 0.0;
        double limitValue = 0.0;
        std::string message;
    };

    /**
     * @brief Catalogue of shipped and user-provided manufacturing rule sets.
     */
    class ManufacturingRuleCatalog
    {
      public:
        /// @brief Load shipped rule sets from resources/manufacturing_rules.json
        /// @details Falls back to the embedded baseline catalogue when no file is found, mirroring
          ///          DesignCatalogue's multi-path search convention.
        bool loadDefaultCatalogue();

        /// @brief Merge a user override file over the loaded sets (configDir/manufacturing_rules.json)
        /// @details Existing sets keep their id; overrides may change limits, severities and enabled
          ///          flags, and unknown ids add new rule sets. Silent no-op when the file is absent.
        bool loadUserOverrides(std::filesystem::path const & filePath);

        /// @brief Write the current user-visible state of one rule set to the override file
        bool saveUserOverride(std::filesystem::path const & filePath,
                              ManufacturingRuleSet const & ruleSet) const;

        [[nodiscard]] std::vector<ManufacturingRuleSet> const & ruleSets() const noexcept
        {
            return m_ruleSets;
        }

        /// @brief Find a rule set by id (nullptr when unknown)
        [[nodiscard]] ManufacturingRuleSet const * find(std::string const & ruleSetId) const noexcept;

        /// @brief Insert or replace a rule set (used by graph loading and UI edits)
        void upsert(ManufacturingRuleSet ruleSet);

        /// @brief Editable rule set by id (nullptr when unknown)
        [[nodiscard]] ManufacturingRuleSet * mutableFind(std::string const & ruleSetId) noexcept;

      private:
        std::vector<ManufacturingRuleSet> m_ruleSets;
    };

    /// @brief Rule severity as a lowercase JSON name ("error", "warning", "info")
    [[nodiscard]] char const * ruleSeverityName(RuleSeverity severity) noexcept;

    /// @brief Parse a lowercase severity name; false when unknown
    bool ruleSeverityFromString(std::string const & text, RuleSeverity & out) noexcept;

    /// @brief Id of the shipped rule set that applies no manufacturing constraints
    inline constexpr char const kUnconstrainedRuleSetId[] = "unconstrained-default";

    /// @brief Embedded baseline rule sets used when the shipped JSON is unreachable
    [[nodiscard]] ManufacturingRuleCatalog buildBaselineRuleCatalogue();

    /**
     * @brief The concept-design rule set: every rule disabled, so nothing can block a design
     * @details Shared by the baseline catalogue and by resolution when no catalogue is reachable, so
     *          a graph that selected "no constraints" keeps that choice in headless runs too.
     */
    [[nodiscard]] ManufacturingRuleSet buildUnconstrainedRuleSet();

    /// @brief Map the legacy process enum onto its default rule set id
    [[nodiscard]] char const * ruleSetIdForProcess(ManufacturingProcess process) noexcept;

    /// @brief Wrap raw PrintabilityLimits in an extrusion rule set reproducing the legacy checks
    [[nodiscard]] ManufacturingRuleSet ruleSetFromLimits(PrintabilityLimits const & limits);

    /**
     * @brief Evaluate all enabled rules of a rule set against a measured report.
     * @details One generic pass replaces the duplicated inline check blocks; findings carry exact
     *          wording so existing agent prompts and tests stay stable. Rules whose metric was not
     *          measured emit an Info finding instead of a silent pass.
     */
    [[nodiscard]] std::vector<RuleFinding> evaluateRules(ManufacturingReport const & report,
                                                         ManufacturingRuleSet const & ruleSet);

    /// @brief Legacy text: append non-violating findings to passedChecks and violations to warnings
    void applyFindingsToReport(ManufacturingReport & report, std::vector<RuleFinding> const & findings);

    /// @brief True when a measured violation with Error severity blocks the design
    [[nodiscard]] bool hasBlockingViolations(std::vector<RuleFinding> const & findings) noexcept;
} // namespace gladius::design

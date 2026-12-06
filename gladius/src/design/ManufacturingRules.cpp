#include "ManufacturingRules.h"

#include "ManufacturingValidator.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <vector>

namespace gladius::design
{
    namespace
    {
        /// @brief Registry of all known rule kinds; catalogue entries reference these ids only
        RuleDescriptor const kRuleDescriptors[] = {
          {"build-volume", RuleKind::BuildVolume, "Within build volume"},
          {"wall-thickness", RuleKind::WallThickness, "Minimum wall thickness"},
          {"overhang-ratio", RuleKind::OverhangRatio, "Unsupported overhang ratio"},
          {"bridge-span", RuleKind::BridgeSpan, "Bridge span"},
          {"trapped-powder", RuleKind::TrappedPowder, "Trapped powder volume"},
          {"evacuation-opening", RuleKind::EvacuationOpening, "Powder evacuation opening"}};

        [[nodiscard]] RuleDescriptor const * descriptorFor(std::string const & ruleId) noexcept
        {
            auto it = std::find_if(std::begin(kRuleDescriptors),
                                   std::end(kRuleDescriptors),
                                   [&ruleId](RuleDescriptor const & d) { return d.id == ruleId; });
            return it != std::end(kRuleDescriptors) ? &*it : nullptr;
        }

        [[nodiscard]] char const * severityName(RuleSeverity severity) noexcept
        {
            switch (severity)
            {
            case RuleSeverity::Error:
                return "error";
            case RuleSeverity::Warning:
                return "warning";
            case RuleSeverity::Info:
                return "info";
            }
            return "warning";
        }

        bool severityFromString(std::string const & text, RuleSeverity & out) noexcept
        {
            if (text == "error")
            {
                out = RuleSeverity::Error;
            }
            else if (text == "warning")
            {
                out = RuleSeverity::Warning;
            }
            else if (text == "info")
            {
                out = RuleSeverity::Info;
            }
            else
            {
                return false;
            }
            return true;
        }

        [[nodiscard]] nlohmann::json limitsToJson(PrintabilityLimits const & limits)
        {
            return {{"maxBuildVolumeMm", limits.maxBuildVolumeMm},
                    {"minWallThicknessMm", limits.minWallThicknessMm},
                    {"maxOverhangAngleDeg", limits.maxOverhangAngleDeg},
                    {"maxUnsupportedOverhangRatio", limits.maxUnsupportedOverhangRatio},
                    {"maxBridgeLengthMm", limits.maxBridgeLengthMm},
                    {"minClearanceMm", limits.minClearanceMm},
                    {"bedZ_ToleranceMm", limits.bedZ_ToleranceMm},
                    {"maxTrappedPowderVolumeMm3", limits.maxTrappedPowderVolumeMm3},
                    {"minEvacuationOpeningAreaMm2", limits.minEvacuationOpeningAreaMm2}};
        }

        void limitsFromJson(nlohmann::json const & json, PrintabilityLimits & limits)
        {
            if (json.contains("maxBuildVolumeMm") && json["maxBuildVolumeMm"].is_array()
                && json["maxBuildVolumeMm"].size() == 3u)
            {
                limits.maxBuildVolumeMm = {json["maxBuildVolumeMm"][0].get<double>(),
                                           json["maxBuildVolumeMm"][1].get<double>(),
                                           json["maxBuildVolumeMm"][2].get<double>()};
            }
            limits.minWallThicknessMm = json.value("minWallThicknessMm", limits.minWallThicknessMm);
            limits.maxOverhangAngleDeg = json.value("maxOverhangAngleDeg", limits.maxOverhangAngleDeg);
            limits.maxUnsupportedOverhangRatio =
              json.value("maxUnsupportedOverhangRatio", limits.maxUnsupportedOverhangRatio);
            limits.maxBridgeLengthMm = json.value("maxBridgeLengthMm", limits.maxBridgeLengthMm);
            limits.minClearanceMm = json.value("minClearanceMm", limits.minClearanceMm);
            limits.bedZ_ToleranceMm = json.value("bedZ_ToleranceMm", limits.bedZ_ToleranceMm);
            limits.maxTrappedPowderVolumeMm3 =
              json.value("maxTrappedPowderVolumeMm3", limits.maxTrappedPowderVolumeMm3);
            limits.minEvacuationOpeningAreaMm2 =
              json.value("minEvacuationOpeningAreaMm2", limits.minEvacuationOpeningAreaMm2);
        }

        [[nodiscard]] ManufacturingRuleSet makeRuleSet(std::string id,
                                                       std::string displayName,
                                                       std::string family,
                                                       PrintabilityLimits limits)
        {
            ManufacturingRuleSet set;
            set.id = std::move(id);
            set.displayName = std::move(displayName);
            bool const powderBed = family == "powder-bed";
            set.family = std::move(family);
            set.limits = limits;
            auto addRule = [&set](char const * ruleId, RuleSeverity severity, bool enabled)
            { set.rules.push_back(RuleSpec{ruleId, severity, enabled}); };

            addRule("build-volume", RuleSeverity::Error, true);
            addRule("wall-thickness", RuleSeverity::Warning, true);
            if (powderBed)
            {
                // Powder beds have no supports: unsupported overhangs block, enclosed powder or
                // undersized vents are hard failures, and bridge limits do not apply.
                addRule("overhang-ratio", RuleSeverity::Error, true);
                addRule("bridge-span", RuleSeverity::Info, false);
                addRule("trapped-powder", RuleSeverity::Error, true);
                addRule("evacuation-opening", RuleSeverity::Error, true);
            }
            else
            {
                addRule("overhang-ratio", RuleSeverity::Warning, true);
                addRule("bridge-span", RuleSeverity::Warning, true);
                addRule("trapped-powder", RuleSeverity::Warning, false);
                addRule("evacuation-opening", RuleSeverity::Warning, false);
            }
            return set;
        }

        [[nodiscard]] bool readJsonFile(std::filesystem::path const & path, nlohmann::json & out)
        {
            std::ifstream file(path);
            if (!file.is_open())
            {
                return false;
            }
            try
            {
                file >> out;
                return out.is_object();
            }
            catch (...)
            {
                return false;
            }
        }

        /// @brief Finding whose message wording matches the historical inline check strings
        [[nodiscard]] RuleFinding makeFinding(RuleSpec const & rule,
                                              RuleKind kind,
                                              bool violated,
                                              double measuredValue,
                                              double limitValue)
        {
            RuleFinding finding;
            finding.ruleId = rule.id;
            finding.severity = rule.severity;
            finding.violated = violated;
            finding.measured = true;
            finding.measuredValue = measuredValue;
            finding.limitValue = limitValue;

            switch (kind)
            {
            case RuleKind::BuildVolume:
                finding.message = violated ? "Model exceeds build volume limits" : "Within build volume";
                break;
            case RuleKind::WallThickness:
                finding.message = violated
                                    ? "Thin wall detected: " + std::to_string(measuredValue) + " mm < "
                                        + std::to_string(limitValue) + " mm"
                                    : "Minimum wall thickness >= " + std::to_string(limitValue) + " mm";
                break;
            case RuleKind::OverhangRatio:
                finding.message = violated
                                    ? "Excessive unsupported overhang ratio: " + std::to_string(measuredValue * 100.0) + "%"
                                    : "Unsupported overhang ratio within limit";
                break;
            case RuleKind::BridgeSpan:
                finding.message = violated
                                    ? "Long unsupported bridge span: " + std::to_string(measuredValue) + " mm"
                                    : "Bridge spans within printable limit";
                break;
            case RuleKind::TrappedPowder:
                finding.message = violated
                                    ? "Trapped powder volume: " + std::to_string(measuredValue) + " mm3 exceeds "
                                        + std::to_string(limitValue) + " mm3"
                                    : "No trapped powder cavities above limit";
                break;
            case RuleKind::EvacuationOpening:
                finding.message = violated
                                    ? "Powder evacuation opening too small: " + std::to_string(measuredValue)
                                        + " mm2 < " + std::to_string(limitValue) + " mm2"
                                    : "Powder evacuation openings sufficient";
                break;
            }
            return finding;
        }

        [[nodiscard]] RuleFinding notMeasuredFinding(RuleSpec const & rule, std::string const & name)
        {
            RuleFinding finding;
            finding.ruleId = rule.id;
            finding.severity = RuleSeverity::Info;
            finding.violated = false;
            finding.measured = false;
            finding.message = name + ": metric not measured, rule was not evaluated";
            return finding;
        }
    } // namespace

    char const * ruleSeverityName(RuleSeverity severity) noexcept
    {
        return severityName(severity);
    }

    bool ruleSeverityFromString(std::string const & text, RuleSeverity & out) noexcept
    {
        return severityFromString(text, out);
    }

    nlohmann::json ManufacturingRuleSet::toJson() const
    {
        nlohmann::json ruleList = nlohmann::json::array();
        for (auto const & rule : rules)
        {
            ruleList.push_back(
              {{"id", rule.id}, {"severity", severityName(rule.severity)}, {"enabled", rule.enabled}});
        }
        return {{"id", id},
                {"displayName", displayName},
                {"family", family},
                {"limits", limitsToJson(limits)},
                {"rules", ruleList}};
    }

    bool ManufacturingRuleSet::fromJson(nlohmann::json const & json)
    {
        if (!json.is_object() || !json.contains("id") || !json["id"].is_string())
        {
            return false;
        }
        id = json["id"].get<std::string>();
        displayName = json.value("displayName", id);
        family = json.value("family", std::string{"extrusion"});
        if (json.contains("limits") && json["limits"].is_object())
        {
            limitsFromJson(json["limits"], limits);
        }
        rules.clear();
        if (json.contains("rules") && json["rules"].is_array())
        {
            for (auto const & entry : json["rules"])
            {
                if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string())
                {
                    continue;
                }
                std::string const ruleId = entry["id"].get<std::string>();
                if (descriptorFor(ruleId) == nullptr)
                {
                    continue; // Forward compatible: unknown rule ids are ignored.
                }
                RuleSeverity severity = RuleSeverity::Warning;
                if (entry.contains("severity") && entry["severity"].is_string())
                {
                    severityFromString(entry["severity"].get<std::string>(), severity);
                }
                rules.push_back(RuleSpec{ruleId, severity, entry.value("enabled", true)});
            }
        }
        // A set whose every rule is disabled is a concept-design set whatever it calls itself, so a
        // graph keeps that choice even when the catalogue is not reachable.
        if (std::none_of(rules.begin(), rules.end(), [](RuleSpec const & r) { return r.enabled; }))
        {
            family = "unconstrained";
        }
        return !rules.empty();
    }

    RuleSpec * ManufacturingRuleSet::findRule(std::string const & ruleId) noexcept
    {
        auto it = std::find_if(rules.begin(), rules.end(), [&ruleId](RuleSpec const & r) { return r.id == ruleId; });
        return it != rules.end() ? &*it : nullptr;
    }

    ManufacturingRuleSet buildUnconstrainedRuleSet()
    {
        // The nominal limits are wide but real: they keep the panel editable and the report numeric
        // while no rule is enabled, so switching one check back on needs no new numbers.
        ManufacturingRuleSet set;
        set.id = kUnconstrainedRuleSetId;
        set.displayName = "No constraints (concept design)";
        set.family = "unconstrained";
        set.limits = PrintabilityLimits{.maxBuildVolumeMm = {1000.0, 1000.0, 1000.0},
                                        .minWallThicknessMm = 0.0,
                                        .maxOverhangAngleDeg = 90.0,
                                        .maxUnsupportedOverhangRatio = 1.0,
                                        .maxBridgeLengthMm = 1000.0,
                                        .minClearanceMm = 0.0,
                                        .minEvacuationOpeningAreaMm2 = 0.0};
        set.rules = {RuleSpec{"build-volume", RuleSeverity::Error, false},
                     RuleSpec{"wall-thickness", RuleSeverity::Warning, false},
                     RuleSpec{"overhang-ratio", RuleSeverity::Warning, false},
                     RuleSpec{"bridge-span", RuleSeverity::Warning, false},
                     RuleSpec{"trapped-powder", RuleSeverity::Warning, false},
                     RuleSpec{"evacuation-opening", RuleSeverity::Warning, false}};
        return set;
    }

    ManufacturingRuleCatalog buildBaselineRuleCatalogue()
    {
        ManufacturingRuleCatalog catalogue;
        catalogue.upsert(buildUnconstrainedRuleSet());
        catalogue.upsert(makeRuleSet("fdm-default",
                                     "FDM (filament)",
                                     "extrusion",
                                     printabilityLimitsForProcess(ManufacturingProcess::FDM)));
        catalogue.upsert(makeRuleSet("lpbf-default",
                                     "L-PBF (metal powder bed)",
                                     "powder-bed",
                                     printabilityLimitsForProcess(ManufacturingProcess::DMLS_AlSi10Mg)));
        catalogue.upsert(makeRuleSet("sls-pa12-default",
                                     "SLS PA12 (polymer powder bed)",
                                     "powder-bed",
                                     printabilityLimitsForProcess(ManufacturingProcess::SLS_PA12)));
        catalogue.upsert(makeRuleSet("sla-default",
                                     "SLA/DLP (vat photopolymer)",
                                     "vat",
                                     printabilityLimitsForProcess(ManufacturingProcess::SLA)));
        return catalogue;
    }

    char const * ruleSetIdForProcess(ManufacturingProcess process) noexcept
    {
        switch (process)
        {
        case ManufacturingProcess::None:
            return kUnconstrainedRuleSetId;
        case ManufacturingProcess::DMLS_AlSi10Mg:
            return "lpbf-default";
        case ManufacturingProcess::SLS_PA12:
            return "sls-pa12-default";
        case ManufacturingProcess::SLA:
            return "sla-default";
        case ManufacturingProcess::FDM:
            break;
        }
        return "fdm-default";
    }

    ManufacturingRuleSet ruleSetFromLimits(PrintabilityLimits const & limits)
    {
        ManufacturingRuleSet set;
        set.id = "custom-limits";
        set.displayName = "Custom limits";
        set.family = "extrusion";
        set.limits = limits;
        set.rules.push_back(RuleSpec{"build-volume", RuleSeverity::Error, true});
        set.rules.push_back(RuleSpec{"wall-thickness", RuleSeverity::Warning, true});
        set.rules.push_back(RuleSpec{"overhang-ratio", RuleSeverity::Warning, true});
        set.rules.push_back(RuleSpec{"bridge-span", RuleSeverity::Warning, true});
        return set;
    }

    bool ManufacturingRuleCatalog::loadDefaultCatalogue()
    {
        // The shipped JSON lives next to the sources; GLADIUS_SOURCE_DIR (from the top-level
        // project) finds it regardless of the working directory. The working-directory-relative
        // candidates cover installed layouts.
        std::vector<std::filesystem::path> candidatePaths;
#ifdef GLADIUS_SOURCE_DIR
        candidatePaths.emplace_back(std::filesystem::path{GLADIUS_SOURCE_DIR} /
                                    "resources" / "manufacturing_rules.json");
#endif
        static std::array<char const *, 4> const kRelativeCandidates = {
          "resources/manufacturing_rules.json",
          "gladius/resources/manufacturing_rules.json",
          "../resources/manufacturing_rules.json",
          "../../resources/manufacturing_rules.json"};
        for (char const * candidate : kRelativeCandidates)
        {
            candidatePaths.emplace_back(candidate);
        }

        nlohmann::json doc;
        for (auto const & candidate : candidatePaths)
        {
            if (std::filesystem::exists(candidate) && readJsonFile(candidate, doc))
            {
                break;
            }
            doc = nullptr;
        }

        m_ruleSets.clear();
        if (doc.is_object() && doc.contains("ruleSets") && doc["ruleSets"].is_array())
        {
            for (auto const & entry : doc["ruleSets"])
            {
                ManufacturingRuleSet set;
                if (set.fromJson(entry))
                {
                    m_ruleSets.push_back(std::move(set));
                }
            }
        }
        if (m_ruleSets.empty())
        {
            *this = buildBaselineRuleCatalogue();
            return false;
        }
        return true;
    }

    bool ManufacturingRuleCatalog::loadUserOverrides(std::filesystem::path const & filePath)
    {
        nlohmann::json doc;
        if (!readJsonFile(filePath, doc) || !doc.contains("ruleSets") || !doc["ruleSets"].is_array())
        {
            return false;
        }
        for (auto const & entry : doc["ruleSets"])
        {
            ManufacturingRuleSet overrideSet;
            if (!overrideSet.fromJson(entry))
            {
                continue;
            }
            auto * existing = mutableFind(overrideSet.id);
            if (existing == nullptr)
            {
                m_ruleSets.push_back(std::move(overrideSet));
                continue;
            }
            // User files only need to mention what they change: limits arrive fully expanded from
            // toJson(), while rule lists may be partial so untouched rules keep shipped defaults.
            existing->displayName = overrideSet.displayName;
            existing->family = overrideSet.family;
            existing->limits = overrideSet.limits;
            for (auto const & rule : overrideSet.rules)
            {
                if (auto * target = existing->findRule(rule.id))
                {
                    target->severity = rule.severity;
                    target->enabled = rule.enabled;
                }
                else
                {
                    existing->rules.push_back(rule);
                }
            }
        }
        return true;
    }

    bool ManufacturingRuleCatalog::saveUserOverride(std::filesystem::path const & filePath,
                                                    ManufacturingRuleSet const & ruleSet) const
    {
        nlohmann::json doc;
        if (!readJsonFile(filePath, doc))
        {
            doc = nlohmann::json::object();
        }
        nlohmann::json sets = nlohmann::json::array();
        if (doc.contains("ruleSets") && doc["ruleSets"].is_array())
        {
            sets = doc["ruleSets"];
        }
        auto replaceOrAppend = [&sets](nlohmann::json const & entry)
        {
            for (auto & existing : sets)
            {
                if (existing.is_object() && existing.value("id", std::string{}) == entry["id"].get<std::string>())
                {
                    existing = entry;
                    return;
                }
            }
            sets.push_back(entry);
        };
        replaceOrAppend(ruleSet.toJson());
        doc["ruleSets"] = sets;

        std::error_code ec;
        if (filePath.has_parent_path())
        {
            std::filesystem::create_directories(filePath.parent_path(), ec);
        }
        std::ofstream out(filePath);
        if (!out.is_open())
        {
            return false;
        }
        out << doc.dump(2);
        return out.good();
    }

    ManufacturingRuleSet const * ManufacturingRuleCatalog::find(std::string const & ruleSetId) const noexcept
    {
        auto it = std::find_if(m_ruleSets.begin(),
                               m_ruleSets.end(),
                               [&ruleSetId](ManufacturingRuleSet const & s) { return s.id == ruleSetId; });
        return it != m_ruleSets.end() ? &*it : nullptr;
    }

    void ManufacturingRuleCatalog::upsert(ManufacturingRuleSet ruleSet)
    {
        if (auto * existing = mutableFind(ruleSet.id))
        {
            *existing = std::move(ruleSet);
        }
        else
        {
            m_ruleSets.push_back(std::move(ruleSet));
        }
    }

    ManufacturingRuleSet * ManufacturingRuleCatalog::mutableFind(std::string const & ruleSetId) noexcept
    {
        auto it = std::find_if(m_ruleSets.begin(),
                               m_ruleSets.end(),
                               [&ruleSetId](ManufacturingRuleSet const & s) { return s.id == ruleSetId; });
        return it != m_ruleSets.end() ? &*it : nullptr;
    }

    std::vector<RuleFinding> evaluateRules(ManufacturingReport const & report,
                                           ManufacturingRuleSet const & ruleSet)
    {
        std::vector<RuleFinding> findings;
        findings.reserve(ruleSet.rules.size());
        bool const metricsMeasured = report.hasSdfPlaneMetrics || report.hasMeshMetrics;

        for (auto const & rule : ruleSet.rules)
        {
            if (!rule.enabled)
            {
                continue;
            }
            auto const * descriptor = descriptorFor(rule.id);
            if (descriptor == nullptr)
            {
                continue;
            }

            switch (descriptor->kind)
            {
            case RuleKind::BuildVolume:
                if (!report.hasBounds)
                {
                    findings.push_back(notMeasuredFinding(rule, descriptor->defaultName));
                }
                else
                {
                    findings.push_back(makeFinding(rule,
                                                   RuleKind::BuildVolume,
                                                   !report.withinBuildVolume,
                                                   std::max({report.dimensionsMm[0],
                                                             report.dimensionsMm[1],
                                                             report.dimensionsMm[2]}),
                                                   std::max({ruleSet.limits.maxBuildVolumeMm[0],
                                                             ruleSet.limits.maxBuildVolumeMm[1],
                                                             ruleSet.limits.maxBuildVolumeMm[2]})));
                }
                break;
            case RuleKind::WallThickness:
                // Legacy behaviour: an unmeasured (zero) thickness is skipped, not a violation.
                findings.push_back(report.minWallThicknessMm > 0.0
                                     ? makeFinding(rule,
                                                   RuleKind::WallThickness,
                                                   report.minWallThicknessMm < ruleSet.limits.minWallThicknessMm,
                                                   report.minWallThicknessMm,
                                                   ruleSet.limits.minWallThicknessMm)
                                     : notMeasuredFinding(rule, descriptor->defaultName));
                break;
            case RuleKind::OverhangRatio:
                findings.push_back(metricsMeasured
                                     ? makeFinding(rule,
                                                   RuleKind::OverhangRatio,
                                                   report.overhangRatio > ruleSet.limits.maxUnsupportedOverhangRatio,
                                                   report.overhangRatio,
                                                   ruleSet.limits.maxUnsupportedOverhangRatio)
                                     : notMeasuredFinding(rule, descriptor->defaultName));
                break;
            case RuleKind::BridgeSpan:
                findings.push_back(metricsMeasured
                                     ? makeFinding(rule,
                                                   RuleKind::BridgeSpan,
                                                   report.maxBridgeLengthMm > ruleSet.limits.maxBridgeLengthMm,
                                                   report.maxBridgeLengthMm,
                                                   ruleSet.limits.maxBridgeLengthMm)
                                     : notMeasuredFinding(rule, descriptor->defaultName));
                break;
            case RuleKind::TrappedPowder:
                findings.push_back(report.hasSdfPlaneMetrics
                                     ? makeFinding(rule,
                                                   RuleKind::TrappedPowder,
                                                   report.trappedCavityVolumeMm3 > ruleSet.limits.maxTrappedPowderVolumeMm3,
                                                   report.trappedCavityVolumeMm3,
                                                   ruleSet.limits.maxTrappedPowderVolumeMm3)
                                     : notMeasuredFinding(rule, descriptor->defaultName));
                break;
            case RuleKind::EvacuationOpening:
                findings.push_back(report.hasSdfPlaneMetrics && report.hasClosedCavities
                                     ? makeFinding(rule,
                                                   RuleKind::EvacuationOpening,
                                                   report.minEvacuationOpeningAreaMm2
                                     < ruleSet.limits.minEvacuationOpeningAreaMm2,
                                                   report.minEvacuationOpeningAreaMm2,
                                                   ruleSet.limits.minEvacuationOpeningAreaMm2)
                                     : notMeasuredFinding(rule, descriptor->defaultName));
                break;
            }
        }
        return findings;
    }

    void applyFindingsToReport(ManufacturingReport & report, std::vector<RuleFinding> const & findings)
    {
        for (auto const & finding : findings)
        {
            if (!finding.measured || finding.violated)
            {
                bool const blocks = finding.violated && finding.severity == RuleSeverity::Error;
                report.warnings.push_back((blocks ? "[blocking] " : "") + finding.message);
            }
            else
            {
                report.passedChecks.push_back(finding.message);
            }
        }
    }

    bool hasBlockingViolations(std::vector<RuleFinding> const & findings) noexcept
    {
        return std::any_of(findings.begin(), findings.end(), [](RuleFinding const & finding)
      {
          return finding.measured && finding.violated && finding.severity == RuleSeverity::Error;
      });
    }
} // namespace gladius::design

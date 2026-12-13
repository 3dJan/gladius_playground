#include "DesignPlan.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace gladius::design
{
    namespace
    {
        std::string trim(std::string const & text)
        {
            auto const first = std::find_if_not(text.begin(),
                                               text.end(),
                                               [](unsigned char c) { return std::isspace(c) != 0; });
            auto const last = std::find_if_not(text.rbegin(),
                                              text.rend(),
                                              [](unsigned char c) { return std::isspace(c) != 0; })
                                .base();
            if (first >= last)
            {
                return {};
            }
            return std::string(first, last);
        }

        std::string lower(std::string text)
        {
            std::transform(text.begin(),
                           text.end(),
                           text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        /// @brief Replaces newlines so one field stays one readable line
        std::string oneLine(std::string const & text)
        {
            std::string out = text;
            std::replace(out.begin(), out.end(), '\n', ' ');
            std::replace(out.begin(), out.end(), '\r', ' ');
            return out;
        }

        std::string clip(std::string const & text, std::size_t maxChars)
        {
            if (text.size() <= maxChars)
            {
                return text;
            }
            if (maxChars <= 3)
            {
                return text.substr(0, maxChars);
            }
            return text.substr(0, maxChars - 3) + "...";
        }

        bool containsInvariant(std::vector<std::string> const & invariants,
                               std::string const & candidate)
        {
            std::string const needle = lower(trim(candidate));
            return std::any_of(invariants.begin(),
                               invariants.end(),
                               [&needle](std::string const & existing)
                               { return lower(trim(existing)) == needle; });
        }
    } // namespace

    PlanMilestone const * DesignPlan::findMilestone(std::string const & id) const
    {
        auto const it = std::find_if(m_milestones.begin(),
                                     m_milestones.end(),
                                     [&id](PlanMilestone const & milestone)
                                     { return milestone.id == id; });
        return it == m_milestones.end() ? nullptr : &*it;
    }

    PlanMilestone const * DesignPlan::activeMilestone() const
    {
        auto const it = std::find_if(m_milestones.begin(),
                                     m_milestones.end(),
                                     [](PlanMilestone const & milestone)
                                     { return milestone.status == MilestoneStatus::Active; });
        return it == m_milestones.end() ? nullptr : &*it;
    }

    std::size_t DesignPlan::activeIndex() const
    {
        for (std::size_t i = 0; i < m_milestones.size(); ++i)
        {
            if (m_milestones[i].status == MilestoneStatus::Active)
            {
                return i + 1;
            }
        }
        return 0;
    }

    std::size_t DesignPlan::doneCount() const
    {
        return static_cast<std::size_t>(std::count_if(
          m_milestones.begin(),
          m_milestones.end(),
          [](PlanMilestone const & milestone) { return milestone.status == MilestoneStatus::Done; }));
    }

    std::string DesignPlan::validate() const
    {
        if (empty())
        {
            return "The design plan is empty. Create it with create_design_plan first.";
        }
        if (trim(m_intent).empty())
        {
            return "The design plan has no intent. State in one paragraph what is being built.";
        }
        if (m_milestones.size() > MAX_MILESTONES)
        {
            return "The design plan has " + std::to_string(m_milestones.size())
                   + " milestones; at most " + std::to_string(MAX_MILESTONES)
                   + " fit in a per-turn card. Merge or drop the rest.";
        }
        std::size_t activeCount = 0;
        std::vector<std::string> ids;
        for (auto const & milestone : m_milestones)
        {
            if (milestone.id.empty())
            {
                return "Every milestone needs an id.";
            }
            if (std::find(ids.begin(), ids.end(), milestone.id) != ids.end())
            {
                return "Duplicate milestone id '" + milestone.id + "'.";
            }
            ids.push_back(milestone.id);
            if (trim(milestone.title).empty())
            {
                return "Milestone '" + milestone.id + "' has no title.";
            }
            if (trim(milestone.doneWhen).empty())
            {
                return "Milestone '" + milestone.id
                       + "' has no done-when. State something observable that proves it is done.";
            }
            if (milestone.status == MilestoneStatus::Active)
            {
                ++activeCount;
            }
            if (milestone.status == MilestoneStatus::Done && trim(milestone.evidence).empty())
            {
                return "Milestone '" + milestone.id
                       + "' is done without evidence. Record the measurement or observation.";
            }
            if (milestone.status == MilestoneStatus::Blocked && trim(milestone.notes).empty())
            {
                return "Milestone '" + milestone.id + "' is blocked without a reason.";
            }
        }
        if (activeCount > 1)
        {
            return "More than one milestone is active. Exactly one step may be active at a time.";
        }
        for (auto const & rejected : m_rejectedApproaches)
        {
            if (trim(rejected.approach).empty() || trim(rejected.reason).empty())
            {
                return "A rejected approach needs both the approach and why it failed.";
            }
        }
        return {};
    }

    bool DesignPlan::create(std::string intent,
                            std::vector<std::string> invariants,
                            std::vector<std::string> architectureNotes,
                            std::vector<PlanMilestone> milestones,
                            std::vector<RejectedApproach> rejectedApproaches,
                            std::vector<std::string> openQuestions,
                            std::string * reason)
    {
        if (!empty())
        {
            if (reason != nullptr)
            {
                *reason = "A design plan already exists. Amend it with update_design_plan "
                          "instead of replacing it.";
            }
            return false;
        }

        DesignPlan candidate;
        candidate.m_intent = trim(intent);
        candidate.m_invariants = std::move(invariants);
        candidate.m_architectureNotes = std::move(architectureNotes);
        candidate.m_milestones = std::move(milestones);
        candidate.m_rejectedApproaches = std::move(rejectedApproaches);
        candidate.m_openQuestions = std::move(openQuestions);
        for (std::size_t i = 0; i < candidate.m_milestones.size(); ++i)
        {
            candidate.m_milestones[i].id = "m" + std::to_string(i + 1);
        }
        if (candidate.activeMilestone() == nullptr && !candidate.m_milestones.empty())
        {
            candidate.m_milestones[0].status = MilestoneStatus::Active;
        }

        std::string const error = candidate.validate();
        if (!error.empty())
        {
            if (reason != nullptr)
            {
                *reason = error;
            }
            return false;
        }

        *this = std::move(candidate);
        return true;
    }

    bool DesignPlan::activateMilestone(std::string const & id, std::string * reason)
    {
        auto const it = std::find_if(m_milestones.begin(),
                                     m_milestones.end(),
                                     [&id](PlanMilestone const & milestone)
                                     { return milestone.id == id; });
        if (it == m_milestones.end())
        {
            if (reason != nullptr)
            {
                *reason = "Unknown milestone id '" + id + "'.";
            }
            return false;
        }
        if (it->status == MilestoneStatus::Done)
        {
            if (reason != nullptr)
            {
                *reason = "Milestone '" + id + "' is already done.";
            }
            return false;
        }
        for (auto & milestone : m_milestones)
        {
            if (milestone.status == MilestoneStatus::Active && milestone.id != id)
            {
                milestone.status = MilestoneStatus::Pending;
            }
        }
        it->status = MilestoneStatus::Active;
        it->notes.clear();
        return true;
    }

    bool DesignPlan::completeMilestone(std::string const & id,
                                       std::string evidence,
                                       std::string * reason)
    {
        auto const it = std::find_if(m_milestones.begin(),
                                     m_milestones.end(),
                                     [&id](PlanMilestone const & milestone)
                                     { return milestone.id == id; });
        if (it == m_milestones.end())
        {
            if (reason != nullptr)
            {
                *reason = "Unknown milestone id '" + id + "'.";
            }
            return false;
        }
        if (it->status != MilestoneStatus::Active)
        {
            if (reason != nullptr)
            {
                *reason = "Milestone '" + id + "' is not active. Activate it before completing it.";
            }
            return false;
        }
        if (trim(evidence).empty())
        {
            if (reason != nullptr)
            {
                *reason = "Completing a milestone needs evidence: what did you measure or observe?";
            }
            return false;
        }
        it->status = MilestoneStatus::Done;
        it->evidence = trim(std::move(evidence));
        if (activeMilestone() == nullptr)
        {
            auto nextIt = std::find_if(std::next(it),
                                       m_milestones.end(),
                                       [](PlanMilestone const & milestone)
                                       { return milestone.status == MilestoneStatus::Pending; });
            if (nextIt == m_milestones.end())
            {
                nextIt = std::find_if(m_milestones.begin(),
                                      it,
                                      [](PlanMilestone const & milestone)
                                      { return milestone.status == MilestoneStatus::Pending; });
            }
            if (nextIt != it && nextIt != m_milestones.end())
            {
                nextIt->status = MilestoneStatus::Active;
            }
        }
        return true;
    }

    bool DesignPlan::blockMilestone(std::string const & id,
                                    std::string reason,
                                    std::string * errorOut)
    {
        auto const it = std::find_if(m_milestones.begin(),
                                     m_milestones.end(),
                                     [&id](PlanMilestone const & milestone)
                                     { return milestone.id == id; });
        if (it == m_milestones.end())
        {
            if (errorOut != nullptr)
            {
                *errorOut = "Unknown milestone id '" + id + "'.";
            }
            return false;
        }
        if (it->status == MilestoneStatus::Done)
        {
            if (errorOut != nullptr)
            {
                *errorOut = "Milestone '" + id + "' is already done.";
            }
            return false;
        }
        std::string const trimmed = trim(std::move(reason));
        if (trimmed.empty())
        {
            if (errorOut != nullptr)
            {
                *errorOut = "Blocking a milestone needs a reason.";
            }
            return false;
        }
        it->status = MilestoneStatus::Blocked;
        it->notes = trimmed;
        return true;
    }

    bool DesignPlan::addRejectedApproach(std::string approach,
                                         std::string reason,
                                         std::string * errorOut)
    {
        std::string const trimmedApproach = trim(std::move(approach));
        std::string const trimmedReason = trim(std::move(reason));
        if (trimmedApproach.empty() || trimmedReason.empty())
        {
            if (errorOut != nullptr)
            {
                *errorOut = "A rejected approach needs both the approach and why it failed.";
            }
            return false;
        }
        std::string const needle = lower(trimmedApproach);
        for (auto const & existing : m_rejectedApproaches)
        {
            if (lower(trim(existing.approach)) == needle)
            {
                if (errorOut != nullptr)
                {
                    *errorOut = "That approach is already recorded as rejected. Try a different "
                                "approach instead of repeating it.";
                }
                return false;
            }
        }
        m_rejectedApproaches.push_back({trimmedApproach, trimmedReason});
        return true;
    }

    bool DesignPlan::addInvariant(std::string invariant, std::string * errorOut)
    {
        std::string const trimmed = trim(std::move(invariant));
        if (trimmed.empty())
        {
            if (errorOut != nullptr)
            {
                *errorOut = "An invariant must not be empty.";
            }
            return false;
        }
        if (containsInvariant(m_invariants, trimmed))
        {
            if (errorOut != nullptr)
            {
                *errorOut = "That invariant is already recorded.";
            }
            return false;
        }
        m_invariants.push_back(trimmed);
        return true;
    }

    bool DesignPlan::recordVisualVerdict(std::string const & id,
                                         bool passes,
                                         std::vector<std::string> issues,
                                         std::string * errorOut)
    {
        auto const it = std::find_if(m_milestones.begin(),
                                     m_milestones.end(),
                                     [&id](PlanMilestone const & milestone)
                                     { return milestone.id == id; });
        if (it == m_milestones.end())
        {
            if (errorOut != nullptr)
            {
                *errorOut = "Unknown milestone id '" + id + "'.";
            }
            return false;
        }
        it->visualChecked = true;
        it->visualPasses = passes;
        it->visualIssues = std::move(issues);
        return true;
    }

    bool DesignPlan::revise(std::string reason, std::string summary, std::string * errorOut)
    {
        std::string const trimmedReason = trim(std::move(reason));
        std::string const trimmedSummary = trim(std::move(summary));
        if (trimmedReason.empty() || trimmedSummary.empty())
        {
            if (errorOut != nullptr)
            {
                *errorOut = "A revision needs both a reason and a summary of what changed.";
            }
            return false;
        }
        m_revisionLog.push_back({trimmedReason, trimmedSummary});
        return true;
    }

    std::string DesignPlan::summarizeCard(std::size_t maxChars) const
    {
        if (empty())
        {
            return {};
        }
        std::ostringstream out;
        if (activeIndex() > 0)
        {
            out << "active milestone " << activeIndex() << "/" << m_milestones.size() << " ("
                << doneCount() << " done)";
        }
        else
        {
            out << "no active milestone (" << m_milestones.size() << " milestones, " << doneCount()
                << " done)";
        }
        if (m_derivedByHarness)
        {
            out << " [derived by the harness]";
        }
        out << "\n";
        out << "  Intent: " << oneLine(m_intent) << "\n";
        if (auto const * active = activeMilestone())
        {
            out << "  Active: " << active->id << " " << oneLine(active->title) << "\n";
            out << "  Done when: " << oneLine(active->doneWhen) << "\n";
        }
        else
        {
            out << "  Active: none - activate the next milestone with update_design_plan\n";
        }
        if (!m_invariants.empty())
        {
            out << "  Invariants:";
            for (std::size_t i = 0; i < m_invariants.size() && i < 4; ++i)
            {
                out << (i == 0 ? " " : "; ") << oneLine(m_invariants[i]);
            }
            out << "\n";
        }
        if (!m_rejectedApproaches.empty())
        {
            out << "  Already rejected:";
            std::size_t shown = 0;
            for (auto const & rejected : m_rejectedApproaches)
            {
                if (shown >= 3)
                {
                    break;
                }
                out << (shown == 0 ? " " : "; ") << oneLine(rejected.approach) << " -> "
                    << oneLine(rejected.reason);
                ++shown;
            }
            out << "\n";
        }
        out << "  Update it with update_design_plan; never repeat a rejected approach.";
        return clip(out.str(), maxChars);
    }

    std::string DesignPlan::summarizeReanchor(std::size_t maxChars) const
    {
        if (empty())
        {
            return {};
        }
        std::ostringstream out;
        if (auto const * active = activeMilestone())
        {
            out << "Re-anchor: you are on milestone " << activeIndex() << "/" << m_milestones.size()
                << " (" << active->id << " " << oneLine(active->title) << ").\n";
            out << "Done when: " << oneLine(active->doneWhen) << "\n";
        }
        else
        {
            out << "Re-anchor: no milestone is active. Activate the next one first.\n";
        }
        if (!m_rejectedApproaches.empty())
        {
            out << "Already rejected (do not retry):";
            std::size_t shown = 0;
            for (auto const & rejected : m_rejectedApproaches)
            {
                if (shown >= 3)
                {
                    break;
                }
                out << (shown == 0 ? " " : "; ") << oneLine(rejected.approach) << " ("
                    << oneLine(rejected.reason) << ")";
                ++shown;
            }
            out << "\n";
        }
        out << "Choose exactly one: produce new evidence, revise the plan with a new approach "
               "(update_design_plan), or mark the milestone blocked with the reason.";
        return clip(out.str(), maxChars);
    }

    nlohmann::json DesignPlan::toJson() const
    {
        nlohmann::json milestones = nlohmann::json::array();
        for (auto const & milestone : m_milestones)
        {
            milestones.push_back({{"id", milestone.id},
                                  {"title", milestone.title},
                                  {"doneWhen", milestone.doneWhen},
                                  {"status", toString(milestone.status)},
                                  {"evidence", milestone.evidence},
                                  {"notes", milestone.notes},
                                  {"addressesRequirements", milestone.addressesRequirements},
                                  {"verification", milestone.verification},
                                  {"visualChecked", milestone.visualChecked},
                                  {"visualPasses", milestone.visualPasses},
                                  {"visualIssues", milestone.visualIssues}});
        }
        nlohmann::json rejected = nlohmann::json::array();
        for (auto const & approach : m_rejectedApproaches)
        {
            rejected.push_back({{"approach", approach.approach}, {"reason", approach.reason}});
        }
        nlohmann::json revisions = nlohmann::json::array();
        for (auto const & revision : m_revisionLog)
        {
            revisions.push_back({{"reason", revision.reason}, {"summary", revision.summary}});
        }
        return {{"intent", m_intent},
                {"invariants", m_invariants},
                {"architectureNotes", m_architectureNotes},
                {"milestones", std::move(milestones)},
                {"rejectedApproaches", std::move(rejected)},
                {"openQuestions", m_openQuestions},
                {"revisionLog", std::move(revisions)},
                {"derivedByHarness", m_derivedByHarness}};
    }

    bool DesignPlan::fromJson(nlohmann::json const & json)
    {
        if (!json.is_object())
        {
            return false;
        }
        DesignPlan candidate;
        candidate.m_intent = json.value("intent", std::string{});
        candidate.m_derivedByHarness = json.value("derivedByHarness", false);

        auto const readStrings = [&json](char const * key)
        {
            std::vector<std::string> out;
            if (json.contains(key) && json[key].is_array())
            {
                for (auto const & entry : json[key])
                {
                    if (entry.is_string())
                    {
                        out.push_back(entry.get<std::string>());
                    }
                }
            }
            return out;
        };
        candidate.m_invariants = readStrings("invariants");
        candidate.m_architectureNotes = readStrings("architectureNotes");
        candidate.m_openQuestions = readStrings("openQuestions");

        if (json.contains("milestones") && json["milestones"].is_array())
        {
            for (auto const & entry : json["milestones"])
            {
                if (!entry.is_object())
                {
                    continue;
                }
                PlanMilestone milestone;
                milestone.id = entry.value("id", std::string{});
                milestone.title = entry.value("title", std::string{});
                milestone.doneWhen = entry.value("doneWhen", std::string{});
                milestone.status =
                  milestoneStatusFromString(entry.value("status", std::string{"pending"}));
                milestone.evidence = entry.value("evidence", std::string{});
                milestone.notes = entry.value("notes", std::string{});
                auto const readArray = [&entry](char const * key)
                {
                    std::vector<std::string> out;
                    if (entry.contains(key) && entry[key].is_array())
                    {
                        for (auto const & value : entry[key])
                        {
                            if (value.is_string())
                            {
                                out.push_back(value.get<std::string>());
                            }
                        }
                    }
                    return out;
                };
                milestone.addressesRequirements = readArray("addressesRequirements");
                milestone.verification = readArray("verification");
                milestone.visualChecked = entry.value("visualChecked", false);
                milestone.visualPasses = entry.value("visualPasses", false);
                milestone.visualIssues = readArray("visualIssues");
                candidate.m_milestones.push_back(std::move(milestone));
            }
        }
        if (json.contains("rejectedApproaches") && json["rejectedApproaches"].is_array())
        {
            for (auto const & entry : json["rejectedApproaches"])
            {
                if (!entry.is_object())
                {
                    continue;
                }
                candidate.m_rejectedApproaches.push_back(
                  {entry.value("approach", std::string{}),
                   entry.value("reason", std::string{})});
            }
        }
        if (json.contains("revisionLog") && json["revisionLog"].is_array())
        {
            for (auto const & entry : json["revisionLog"])
            {
                if (!entry.is_object())
                {
                    continue;
                }
                candidate.m_revisionLog.push_back({entry.value("reason", std::string{}),
                                                   entry.value("summary", std::string{})});
            }
        }
        *this = std::move(candidate);
        return true;
    }

    void DesignPlan::clear()
    {
        *this = DesignPlan{};
    }
} // namespace gladius::design

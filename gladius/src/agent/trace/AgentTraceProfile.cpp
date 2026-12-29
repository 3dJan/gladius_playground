#include "AgentTraceProfile.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <map>
#include <numeric>
#include <set>
#include <sstream>

namespace gladius::agent::trace
{
    namespace
    {
        [[nodiscard]] std::int64_t readInt(nlohmann::json const & obj, char const * key)
        {
            auto const it = obj.find(key);
            if (it == obj.end() || !it->is_number())
            {
                return 0;
            }
            return it->get<std::int64_t>();
        }

        [[nodiscard]] std::int64_t readNestedInt(nlohmann::json const & obj,
                                                 char const * outer,
                                                 char const * key)
        {
            auto const found = obj.find(outer);
            if (found == obj.end() || !found->is_object())
            {
                return 0;
            }
            return readInt(*found, key);
        }

        [[nodiscard]] std::string readString(nlohmann::json const & obj, char const * key)
        {
            auto const it = obj.find(key);
            if (it == obj.end() || !it->is_string())
            {
                return {};
            }
            return it->get<std::string>();
        }

        /// @brief Nearest-rank percentile of a sorted sample set
        [[nodiscard]] std::int64_t percentile(std::vector<std::int64_t> const & sorted, double q)
        {
            if (sorted.empty())
            {
                return 0;
            }
            auto const rank = std::ceil(q * static_cast<double>(sorted.size())) - 1.0;
            auto const idx = static_cast<std::size_t>(
              std::clamp<std::int64_t>(static_cast<std::int64_t>(rank), 0,
                                       static_cast<std::int64_t>(sorted.size()) - 1));
            return sorted[idx];
        }

        /// @brief Rate per second from a token count and a duration, 0 when not measurable
        [[nodiscard]] double tokensPerSecond(std::int64_t tokens, std::int64_t ms)
        {
            if (tokens <= 0 || ms <= 0)
            {
                return 0.0;
            }
            return static_cast<double>(tokens) / (static_cast<double>(ms) / 1000.0);
        }
    } // namespace

    nlohmann::json ToolProfileEntry::toJson() const
    {
        return {{"name", name},
                {"calls", calls},
                {"failures", failures},
                {"totalMs", totalMs},
                {"maxMs", maxMs},
                {"avgMs", calls > 0 ? totalMs / static_cast<std::int64_t>(calls) : 0},
                {"totalResultBytes", totalResultBytes}};
    }

    ToolProfileEntry ToolProfileEntry::fromJson(nlohmann::json const & j)
    {
        ToolProfileEntry e;
        e.name = j.value("name", "");
        e.calls = j.value("calls", std::size_t{0});
        e.failures = j.value("failures", std::size_t{0});
        e.totalMs = j.value("totalMs", std::int64_t{0});
        e.maxMs = j.value("maxMs", std::int64_t{0});
        e.totalResultBytes = j.value("totalResultBytes", std::int64_t{0});
        return e;
    }

    nlohmann::json TurnProfilePoint::toJson() const
    {
        return {{"turnIndex", turnIndex},
                {"durationMs", durationMs},
                {"ttftMs", ttftMs},
                {"inputTokens", inputTokens},
                {"cacheReadTokens", cacheReadTokens},
                {"cacheWriteTokens", cacheWriteTokens},
                {"outputTokens", outputTokens},
                {"totalPromptTokens", totalPromptTokens},
                {"cacheHitRate", cacheHitRate},
                {"model", model},
                {"provider", provider},
                {"taskId", taskId},
                {"phase", phase},
                {"role", role},
                {"escalated", escalated},
                {"cacheRewind", cacheRewind}};
    }

    TurnProfilePoint TurnProfilePoint::fromJson(nlohmann::json const & j)
    {
        TurnProfilePoint p;
        p.turnIndex = j.value("turnIndex", std::size_t{0});
        p.durationMs = j.value("durationMs", std::int64_t{0});
        p.ttftMs = j.value("ttftMs", std::int64_t{0});
        p.inputTokens = j.value("inputTokens", std::int64_t{0});
        p.cacheReadTokens = j.value("cacheReadTokens", std::int64_t{0});
        p.cacheWriteTokens = j.value("cacheWriteTokens", std::int64_t{0});
        p.outputTokens = j.value("outputTokens", std::int64_t{0});
        p.totalPromptTokens = j.value("totalPromptTokens", std::int64_t{0});
        p.cacheHitRate = j.value("cacheHitRate", 0.0);
        p.model = j.value("model", "");
        p.provider = j.value("provider", "");
        p.taskId = j.value("taskId", "");
        p.phase = j.value("phase", "");
        p.role = j.value("role", "");
        p.escalated = j.value("escalated", false);
        p.cacheRewind = j.value("cacheRewind", false);
        return p;
    }

    nlohmann::json TaskProfileEntry::toJson() const
    {
        return {{"taskId", taskId},
                {"phase", phase},
                {"role", role},
                {"turns", turns},
                {"toolCalls", toolCalls},
                {"failedToolCalls", failedToolCalls},
                {"totalMs", totalMs},
                {"modelMs", modelMs},
                {"toolMs", toolMs},
                {"inputTokens", inputTokens},
                {"cacheReadTokens", cacheReadTokens},
                {"cacheWriteTokens", cacheWriteTokens},
                {"outputTokens", outputTokens},
                {"totalPromptTokens", totalPromptTokens},
                {"cacheHitRate", cacheHitRate}};
    }

    TaskProfileEntry TaskProfileEntry::fromJson(nlohmann::json const & j)
    {
        TaskProfileEntry t;
        t.taskId = j.value("taskId", "");
        t.phase = j.value("phase", "");
        t.role = j.value("role", "");
        t.turns = j.value("turns", std::size_t{0});
        t.toolCalls = j.value("toolCalls", std::size_t{0});
        t.failedToolCalls = j.value("failedToolCalls", std::size_t{0});
        t.totalMs = j.value("totalMs", std::int64_t{0});
        t.modelMs = j.value("modelMs", std::int64_t{0});
        t.toolMs = j.value("toolMs", std::int64_t{0});
        t.inputTokens = j.value("inputTokens", std::int64_t{0});
        t.cacheReadTokens = j.value("cacheReadTokens", std::int64_t{0});
        t.cacheWriteTokens = j.value("cacheWriteTokens", std::int64_t{0});
        t.outputTokens = j.value("outputTokens", std::int64_t{0});
        t.totalPromptTokens = j.value("totalPromptTokens", std::int64_t{0});
        t.cacheHitRate = j.value("cacheHitRate", 0.0);
        return t;
    }

    nlohmann::json ModelCacheProfileEntry::toJson() const
    {
        return {{"model", model},
                {"provider", provider},
                {"turns", turns},
                {"escalatedTurns", escalatedTurns},
                {"totalMs", totalMs},
                {"prefillMs", prefillMs},
                {"generateMs", generateMs},
                {"inputTokens", inputTokens},
                {"cacheReadTokens", cacheReadTokens},
                {"cacheWriteTokens", cacheWriteTokens},
                {"outputTokens", outputTokens},
                {"totalPromptTokens", totalPromptTokens},
                {"cacheHitRate", cacheHitRate},
                {"cacheMissTurns", cacheMissTurns},
                {"cacheRewindTurns", cacheRewindTurns},
                {"meanDecodeTokensPerSec", meanDecodeTokensPerSec}};
    }

    ModelCacheProfileEntry ModelCacheProfileEntry::fromJson(nlohmann::json const & j)
    {
        ModelCacheProfileEntry m;
        m.model = j.value("model", "");
        m.provider = j.value("provider", "");
        m.turns = j.value("turns", std::size_t{0});
        m.escalatedTurns = j.value("escalatedTurns", std::size_t{0});
        m.totalMs = j.value("totalMs", std::int64_t{0});
        m.prefillMs = j.value("prefillMs", std::int64_t{0});
        m.generateMs = j.value("generateMs", std::int64_t{0});
        m.inputTokens = j.value("inputTokens", std::int64_t{0});
        m.cacheReadTokens = j.value("cacheReadTokens", std::int64_t{0});
        m.cacheWriteTokens = j.value("cacheWriteTokens", std::int64_t{0});
        m.outputTokens = j.value("outputTokens", std::int64_t{0});
        m.totalPromptTokens = j.value("totalPromptTokens", std::int64_t{0});
        m.cacheHitRate = j.value("cacheHitRate", 0.0);
        m.cacheMissTurns = j.value("cacheMissTurns", std::size_t{0});
        m.cacheRewindTurns = j.value("cacheRewindTurns", std::size_t{0});
        m.meanDecodeTokensPerSec = j.value("meanDecodeTokensPerSec", 0.0);
        return m;
    }

    nlohmann::json AgentTraceProfile::toJson() const
    {
        nlohmann::json tools = nlohmann::json::array();
        for (auto const & tool : this->tools)
        {
            tools.push_back(tool.toJson());
        }
        nlohmann::json timelineJson = nlohmann::json::array();
        for (auto const & pt : turnTimeline)
        {
            timelineJson.push_back(pt.toJson());
        }
        nlohmann::json tasksJson = nlohmann::json::array();
        for (auto const & t : tasks)
        {
            tasksJson.push_back(t.toJson());
        }
        nlohmann::json modelsJson = nlohmann::json::array();
        for (auto const & m : models)
        {
            modelsJson.push_back(m.toJson());
        }
        auto const pct = [wall = wallMs](std::int64_t value)
        {
            return wall > 0 ? static_cast<double>(value) * 100.0
                 / static_cast<double>(wall) : 0.0;
        };
        return {{"wallMs", wallMs},
                {"turns", turns},
                {"toolCalls", toolCalls},
                {"timeSplit",
                 {{"contextBuildMs", contextBuildMs},
                  {"modelMs", modelMs},
                  {"modelPrefillMs", modelPrefillMs},
                  {"modelThinkingMs", modelThinkingMs},
                  {"modelGenerateMs", modelGenerateMs},
                  {"toolMs", toolMs},
                  {"harnessMs", harnessMs},
                  {"unaccountedMs", unaccountedMs},
                  {"modelPercent", std::round(pct(modelMs) * 10.0) / 10.0},
                  {"prefillPercent", std::round(pct(modelPrefillMs) * 10.0) / 10.0},
                  {"thinkingPercent", std::round(pct(modelThinkingMs) * 10.0) / 10.0},
                  {"generatePercent", std::round(pct(modelGenerateMs) * 10.0) / 10.0},
                  {"toolPercent", std::round(pct(toolMs) * 10.0) / 10.0},
                  {"harnessPercent", std::round(pct(harnessMs) * 10.0) / 10.0},
                  {"unaccountedPercent", std::round(pct(unaccountedMs) * 10.0) / 10.0}}},
                {"turnTimings",
                 {{"durationP50Ms", turnDurationP50Ms},
                  {"durationP95Ms", turnDurationP95Ms},
                  {"durationMaxMs", turnDurationMaxMs},
                  {"ttftP50Ms", ttftP50Ms},
                  {"ttftP95Ms", ttftP95Ms},
                  {"meanDecodeTokensPerSec", std::round(meanDecodeTokensPerSec * 100.0) / 100.0},
                  {"meanPrefillTokensPerSec", std::round(meanPrefillTokensPerSec * 100.0) / 100.0},
                  {"thinkingChars", thinkingChars},
                  {"textChars", textChars},
                  {"toolJsonChars", toolJsonChars}}},
                {"context",
                 {{"firstTurnPromptTokens", firstTurnPromptTokens},
                  {"lastTurnPromptTokens", lastTurnPromptTokens},
                  {"peakTurnPromptTokens", peakTurnPromptTokens},
                  {"totalPromptTokens", totalPromptTokens},
                  {"totalInputTokens", totalInputTokens},
                  {"totalOutputTokens", totalOutputTokens},
                  {"totalCacheReadTokens", totalCacheReadTokens},
                  {"totalCacheWriteTokens", totalCacheWriteTokens},
                  {"contextTax", std::round(contextTax * 100.0) / 100.0},
                  {"promptCacheHitRate", std::round(promptCacheHitRate * 1000.0) / 1000.0},
                  {"systemPromptMutations", systemPromptMutations},
                  {"cacheMissTurns", cacheMissTurns},
                  {"cacheRewindTurns", cacheRewindTurns},
                  {"modelSwitches", modelSwitches},
                  {"escalatedTurns", escalatedTurns},
                  {"imagesInHistoryLastTurn", imagesInHistoryLastTurn},
                  {"imagesKept", imagesKept},
                  {"prunedMessages", prunedMessages},
                  {"historyPrunes", historyPrunes},
                  {"compactions", compactions},
                  {"compactionMessages", compactionMessages},
                  {"compactionTokens", compactionTokens},
                  {"compactionFailures", compactionFailures},
                  {"promptBytesByComponent", promptBytesByComponent},
                  {"largestToolResultBytes", largestToolResultBytes},
                  {"largestToolResultTurn", largestToolResultTurn}}},
                {"tokenCost",
                 {{"newInputTokens", totalInputTokens},
                  {"cachedInputTokens", totalCacheReadTokens},
                  {"cacheWriteTokens", totalCacheWriteTokens},
                  {"outputTokens", totalOutputTokens},
                  {"totalPromptTokens", totalPromptTokens},
                  {"totalTokens", totalPromptTokens + totalOutputTokens}}},
                {"tools", std::move(tools)},
                {"turnTimeline", std::move(timelineJson)},
                {"tasks", std::move(tasksJson)},
                {"models", std::move(modelsJson)},
                {"waste",
                 {{"truncatedTurns", truncatedTurns},
                  {"failedToolCalls", failedToolCalls},
                  {"deniedToolCalls", deniedToolCalls},
                  {"turnsAfterFailure", turnsAfterFailure},
                  {"turnsAfterFailureMs", turnsAfterFailureMs},
                  {"turnsAfterFailurePromptTokens", turnsAfterFailurePromptTokens},
                  {"turnsWithoutToolCalls", turnsWithoutToolCalls},
                  {"readOnlyTurnsMs", readOnlyTurnsMs},
                  {"judgeMs", judgeMs},
                  {"mutatingToolCalls", mutatingToolCalls},
                  {"autonomousNudges", autonomousNudges},
                  {"truncationNudges", truncationNudges}}}};
    }

    AgentTraceProfile analyzeTrace(std::vector<nlohmann::json> const & records,
                                   std::int64_t wallMs)
    {
        AgentTraceProfile profile;

        // Pass 1: notes carry the attribution (which turn was a retry, which one was nudged).
        std::set<std::int64_t> retryTurns;
        for (auto const & record : records)
        {
            if (record.value("type", std::string{}) != "note")
            {
                continue;
            }
            std::string const kind = readString(record, "kind");
            std::int64_t const turnIndex = readInt(record, "turnIndex");
            if (kind == "retry_after_failure")
            {
                retryTurns.insert(turnIndex);
                ++profile.turnsAfterFailure;
            }
            else if (kind == "autonomous_nudge")
            {
                ++profile.autonomousNudges;
            }
            else if (kind == "truncation_nudge")
            {
                ++profile.truncationNudges;
            }
            else if (kind == "history_compaction")
            {
                ++profile.compactions;
                profile.compactionMessages += static_cast<std::size_t>(readInt(record, "messages"));
                profile.compactionTokens
                  += readInt(record, "inputTokens") + readInt(record, "outputTokens");
            }
            else if (kind == "history_compaction_failed")
            {
                ++profile.compactionFailures;
            }
        }

        bool havePreviousHash = false;
        std::int64_t previousPromptHash = 0;
        std::vector<std::int64_t> turnDurations;
        std::vector<std::int64_t> ttftSamples;
        std::vector<std::int64_t> toolDurations;
        std::map<std::string, ToolProfileEntry> toolEntries;
        std::map<std::string, TaskProfileEntry> taskEntries;
        std::map<std::string, ModelCacheProfileEntry> modelEntries;
        std::map<std::string, std::size_t> modelDecodeCount;
        std::map<std::string, std::int64_t> previousCacheReadByModel;
        std::string previousModelKey;
        std::int64_t cacheReadTokens = 0;
        std::int64_t previousCacheReadTokens = 0;
        std::size_t decodableTurns = 0;

        for (auto const & record : records)
        {
            std::string const type = record.value("type", std::string{});
            if (type == "turn")
            {
                ++profile.turns;
                std::int64_t const durationMs = readInt(record, "durationMs");
                std::int64_t const buildMs = readInt(record, "buildMs");
                std::int64_t const completionMs = readInt(record, "completionMs");
                std::int64_t const ttftMs = readInt(record, "ttftMs");
                std::int64_t const firstTokenMs = readInt(record, "firstTokenMs");
                std::int64_t const firstContentMs = readInt(record, "firstContentMs");
                // A server may send its opening SSE event before it has prefilled the prompt, so the
                // prefill phase only really ends when the first output token arrives. Reasoning counts
                // as generation: on a reasoning model the first *visible* output can be minutes later.
                std::int64_t const prefillMs = std::max(ttftMs, firstTokenMs > 0 ? firstTokenMs
                                                                                : firstContentMs);
                std::int64_t const visibleOutputMs = std::max(prefillMs, firstContentMs);
                std::int64_t const turnIndex = readInt(record, "turnIndex");

                turnDurations.push_back(durationMs);
                profile.contextBuildMs += buildMs;
                profile.modelMs += completionMs > 0 ? completionMs : durationMs - buildMs;
                if (prefillMs > 0)
                {
                    ttftSamples.push_back(prefillMs);
                }
                // Splitting model time this way is what tells you whether to shrink the prompt or
                // speed up generation; the two need completely different fixes.
                profile.modelPrefillMs += std::min(prefillMs, completionMs);
                // Time spent reasoning before anything a caller can see: cutting it needs a thinking
                // budget, cutting prefill needs a smaller prompt.
                profile.modelThinkingMs +=
                  std::min(visibleOutputMs, completionMs) - std::min(prefillMs, completionMs);
                profile.modelGenerateMs += completionMs > visibleOutputMs ? completionMs - visibleOutputMs
                                                                        : 0;

                std::int64_t promptTokens = readNestedInt(record, "usage", "totalPromptTokens");
                std::int64_t inputTokens = readNestedInt(record, "usage", "inputTokens");
                std::int64_t cacheReadForTurn = readNestedInt(record, "usage", "cacheReadTokens");
                std::int64_t cacheWriteForTurn = readNestedInt(record, "usage", "cacheWriteTokens");
                std::int64_t outputTokens = readNestedInt(record, "usage", "outputTokens");
                if (record.contains("tokenCost") && record["tokenCost"].is_object())
                {
                    auto const & tc = record["tokenCost"];
                    promptTokens = tc.value("totalPromptTokens", promptTokens);
                    inputTokens = tc.value("newInputTokens", inputTokens);
                    cacheReadForTurn = tc.value("cachedInputTokens", cacheReadForTurn);
                    cacheWriteForTurn = tc.value("cacheWriteTokens", cacheWriteForTurn);
                    outputTokens = tc.value("outputTokens", outputTokens);
                }
                if (cacheReadForTurn <= 0)
                {
                    ++profile.cacheMissTurns;
                }
                // The cached prefix can only get shorter if bytes that were sent before changed. On a
                // growing conversation that is the signature of history being rewritten in place, and
                // it costs a full re-prefill on every one of those turns.
                bool const isCacheRewind = profile.turns > 1 && cacheReadForTurn < previousCacheReadTokens;
                if (isCacheRewind)
                {
                    ++profile.cacheRewindTurns;
                }
                previousCacheReadTokens = cacheReadForTurn;
                // A changed system prompt invalidates the whole cached prefix, so every such turn is
                // a full re-prefill: the single most expensive mistake a harness can make.
                std::int64_t const promptHash = readInt(record, "systemPromptHash");
                if (havePreviousHash && promptHash != previousPromptHash)
                {
                    ++profile.systemPromptMutations;
                }
                havePreviousHash = true;
                previousPromptHash = promptHash;
                profile.imagesKept += static_cast<std::size_t>(readNestedInt(record, "context", "imagesKept"));
                profile.prunedMessages +=
                  static_cast<std::size_t>(readNestedInt(record, "context", "messagesPruned"));
                if (readNestedInt(record, "context", "messagesPruned") > 0)
                {
                    ++profile.historyPrunes;
                }
                profile.totalPromptTokens += promptTokens;
                profile.totalInputTokens += inputTokens;
                profile.totalOutputTokens += outputTokens;
                profile.totalCacheReadTokens += cacheReadForTurn;
                profile.totalCacheWriteTokens += cacheWriteForTurn;
                cacheReadTokens += cacheReadForTurn;
                if (turnIndex == 1)
                {
                    profile.firstTurnPromptTokens = promptTokens;
                }
                profile.lastTurnPromptTokens = promptTokens;
                profile.peakTurnPromptTokens = std::max(profile.peakTurnPromptTokens, promptTokens);

                double const prefill = tokensPerSecond(promptTokens, prefillMs);
                // Output tokens include reasoning, so decode rate is measured over all of generation.
                std::int64_t const generationMs = completionMs > prefillMs ? completionMs - prefillMs : 0;
                double const decode = tokensPerSecond(outputTokens, static_cast<std::int64_t>(generationMs));
                if (prefill > 0.0)
                {
                    profile.meanPrefillTokensPerSec += prefill;
                }
                if (decode > 0.0)
                {
                    profile.meanDecodeTokensPerSec += decode;
                    ++decodableTurns;
                }

                std::string const modelName = readString(record, "model");
                std::string const providerName = readString(record, "provider");
                std::string const roleName = readString(record, "role");
                std::string const phaseName = readString(record, "phase");
                std::string taskId = readString(record, "taskId");
                if (taskId.empty())
                {
                    taskId = !phaseName.empty() ? phaseName : (!roleName.empty() ? roleName : "default");
                }
                bool const escalated = record.value("escalated", false);
                if (escalated)
                {
                    ++profile.escalatedTurns;
                }
                std::string const modelKey = modelName.empty() ? providerName : modelName;
                if (!previousModelKey.empty() && !modelKey.empty() && modelKey != previousModelKey)
                {
                    ++profile.modelSwitches;
                }
                if (!modelKey.empty())
                {
                    previousModelKey = modelKey;
                }

                TurnProfilePoint pt;
                pt.turnIndex = static_cast<std::size_t>(turnIndex);
                pt.durationMs = durationMs;
                pt.ttftMs = prefillMs;
                pt.inputTokens = inputTokens;
                pt.cacheReadTokens = cacheReadForTurn;
                pt.cacheWriteTokens = cacheWriteForTurn;
                pt.outputTokens = outputTokens;
                pt.totalPromptTokens = promptTokens;
                pt.cacheHitRate = promptTokens > 0
                                    ? static_cast<double>(cacheReadForTurn) / static_cast<double>(promptTokens)
                                    : 0.0;
                pt.model = modelName;
                pt.provider = providerName;
                pt.taskId = taskId;
                pt.phase = phaseName;
                pt.role = roleName;
                pt.escalated = escalated;
                pt.cacheRewind = isCacheRewind;
                profile.turnTimeline.push_back(std::move(pt));

                auto & taskEntry = taskEntries[taskId];
                taskEntry.taskId = taskId;
                if (taskEntry.phase.empty())
                {
                    taskEntry.phase = phaseName;
                }
                if (taskEntry.role.empty())
                {
                    taskEntry.role = roleName;
                }
                ++taskEntry.turns;
                taskEntry.totalMs += durationMs;
                taskEntry.modelMs += completionMs > 0 ? completionMs : durationMs - buildMs;
                taskEntry.inputTokens += inputTokens;
                taskEntry.cacheReadTokens += cacheReadForTurn;
                taskEntry.cacheWriteTokens += cacheWriteForTurn;
                taskEntry.outputTokens += outputTokens;
                taskEntry.totalPromptTokens += promptTokens;

                std::string const effectiveModel = modelKey.empty() ? "unknown" : modelKey;
                auto & modelEntry = modelEntries[effectiveModel];
                modelEntry.model = effectiveModel;
                if (modelEntry.provider.empty())
                {
                    modelEntry.provider = providerName;
                }
                ++modelEntry.turns;
                if (escalated)
                {
                    ++modelEntry.escalatedTurns;
                }
                modelEntry.totalMs += completionMs > 0 ? completionMs : durationMs;
                modelEntry.prefillMs += std::min(prefillMs, completionMs);
                modelEntry.generateMs += completionMs > prefillMs ? completionMs - prefillMs : 0;
                modelEntry.inputTokens += inputTokens;
                modelEntry.cacheReadTokens += cacheReadForTurn;
                modelEntry.cacheWriteTokens += cacheWriteForTurn;
                modelEntry.outputTokens += outputTokens;
                modelEntry.totalPromptTokens += promptTokens;
                if (cacheReadForTurn <= 0)
                {
                    ++modelEntry.cacheMissTurns;
                }
                auto prevIt = previousCacheReadByModel.find(effectiveModel);
                if (prevIt != previousCacheReadByModel.end() && cacheReadForTurn < prevIt->second)
                {
                    ++modelEntry.cacheRewindTurns;
                }
                previousCacheReadByModel[effectiveModel] = cacheReadForTurn;
                if (decode > 0.0)
                {
                    modelEntry.meanDecodeTokensPerSec += decode;
                    ++modelDecodeCount[effectiveModel];
                }

                profile.thinkingChars += static_cast<std::size_t>(readInt(record, "thinkingChars"));
                profile.textChars += static_cast<std::size_t>(readInt(record, "textChars"));
                profile.toolJsonChars += static_cast<std::size_t>(readInt(record, "toolJsonChars"));
                if (readString(record, "stopReason") == "max_tokens"
                    || readString(record, "stopReason") == "length")
                {
                    ++profile.truncatedTurns;
                }
                if (retryTurns.contains(turnIndex))
                {
                    profile.turnsAfterFailureMs += durationMs;
                    profile.turnsAfterFailurePromptTokens += promptTokens;
                }
                if (readInt(record, "toolCallsIssued") == 0)
                {
                    ++profile.turnsWithoutToolCalls;
                    profile.readOnlyTurnsMs += durationMs;
                }
                if (record.contains("promptBytes") && record["promptBytes"].is_object())
                {
                    profile.imagesInHistoryLastTurn = record["promptBytes"].value("images", std::size_t{0});
                }

                if (record.contains("promptBytes") && record["promptBytes"].is_object())
                {
                    // Only the per-component fields are summed; `totalBytes` is their sum already.
                    for (auto const & [key, value] : record["promptBytes"].items())
                    {
                        bool const component = key.size() > 5
                                            && key.compare(key.size() - 5, 5, "Bytes") == 0
                                            && key != "totalBytes";
                        if (component && value.is_number())
                        {
                            profile.promptBytesByComponent[key] =
                              profile.promptBytesByComponent.value(key, 0LL) + value.get<std::int64_t>();
                        }
                    }
                }
            }
            else if (type == "tool_call")
            {
                ++profile.toolCalls;
                std::string name = readString(record, "name");
                if (name.empty())
                {
                    name = "?";
                }
                std::int64_t const durationMs = readInt(record, "durationMs");
                std::int64_t const resultBytes = readInt(record, "resultBytes");
                bool const success = record.value("success", true);

                auto & entry = toolEntries[name];
                entry.name = name;
                ++entry.calls;
                entry.totalMs += durationMs;
                entry.maxMs = std::max(entry.maxMs, durationMs);
                entry.totalResultBytes += resultBytes;
                if (!success)
                {
                    ++entry.failures;
                    ++profile.failedToolCalls;
                }
                if (record.value("denied", false))
                {
                    ++profile.deniedToolCalls;
                }
                // Progress in this harness means the model changed its design, so a turn that only
                // reads is where an optimization has to look for lost iterations.
                std::string const policy = readString(record, "policy");
                if (policy == "design_graph_modification" || policy == "model_modification")
                {
                    ++profile.mutatingToolCalls;
                }
                toolDurations.push_back(durationMs);
                if (resultBytes > profile.largestToolResultBytes)
                {
                    profile.largestToolResultBytes = resultBytes;
                    profile.largestToolResultTurn = static_cast<std::size_t>(readInt(record, "turnIndex"));
                }
                std::string const toolPhase = readString(record, "phase");
                std::string const toolRole = readString(record, "role");
                std::string toolTaskId = readString(record, "taskId");
                if (toolTaskId.empty())
                {
                    toolTaskId = !toolPhase.empty() ? toolPhase : (!toolRole.empty() ? toolRole : "default");
                }
                auto & taskEntry = taskEntries[toolTaskId];
                taskEntry.taskId = toolTaskId;
                ++taskEntry.toolCalls;
                if (!success)
                {
                    ++taskEntry.failedToolCalls;
                }
                taskEntry.toolMs += durationMs;
            }
            else if (type == "phase")
            {
                std::int64_t const durationMs = readInt(record, "durationMs");
                profile.harnessMs += durationMs;
                // Judging happens after the design is frozen: benchmark cost, not design cost.
                if (readString(record, "name") == "judge")
                {
                    profile.judgeMs += durationMs;
                }
            }
        }

        std::sort(turnDurations.begin(), turnDurations.end());
        std::sort(ttftSamples.begin(), ttftSamples.end());
        profile.turnDurationP50Ms = percentile(turnDurations, 0.5);
        profile.turnDurationP95Ms = percentile(turnDurations, 0.95);
        profile.turnDurationMaxMs = turnDurations.empty() ? 0 : turnDurations.back();
        profile.ttftP50Ms = percentile(ttftSamples, 0.5);
        profile.ttftP95Ms = percentile(ttftSamples, 0.95);

        if (profile.meanPrefillTokensPerSec > 0.0 && !ttftSamples.empty())
        {
            profile.meanPrefillTokensPerSec /= static_cast<double>(ttftSamples.size());
        }
        if (profile.meanDecodeTokensPerSec > 0.0 && decodableTurns > 0)
        {
            profile.meanDecodeTokensPerSec /= static_cast<double>(decodableTurns);
        }
        if (profile.totalPromptTokens > 0 && cacheReadTokens > 0)
        {
            // cacheRead is a subset of the billed prompt total in both supported wire formats.
            profile.promptCacheHitRate =
              static_cast<double>(cacheReadTokens) / static_cast<double>(profile.totalPromptTokens);
        }

        for (auto & [name, entry] : toolEntries)
        {
            (void)name;
            profile.tools.push_back(std::move(entry));
        }
        std::sort(profile.tools.begin(),
                  profile.tools.end(),
                  [](ToolProfileEntry const & a, ToolProfileEntry const & b)
                  {
                      if (a.totalMs != b.totalMs)
                      {
                          return a.totalMs > b.totalMs;
                      }
                      return a.name < b.name;
                  });

        for (auto & [id, entry] : taskEntries)
        {
            (void) id;
            if (entry.totalPromptTokens > 0)
            {
                entry.cacheHitRate = static_cast<double>(entry.cacheReadTokens)
                                     / static_cast<double>(entry.totalPromptTokens);
            }
            profile.tasks.push_back(std::move(entry));
        }
        std::sort(profile.tasks.begin(),
                  profile.tasks.end(),
                  [](TaskProfileEntry const & a, TaskProfileEntry const & b)
                  {
                      if (a.totalMs != b.totalMs)
                      {
                          return a.totalMs > b.totalMs;
                      }
                      return a.taskId < b.taskId;
                  });

        for (auto & [key, entry] : modelEntries)
        {
            if (entry.totalPromptTokens > 0)
            {
                entry.cacheHitRate = static_cast<double>(entry.cacheReadTokens)
                                     / static_cast<double>(entry.totalPromptTokens);
            }
            if (auto cntIt = modelDecodeCount.find(key);
                cntIt != modelDecodeCount.end() && cntIt->second > 0)
            {
                entry.meanDecodeTokensPerSec /= static_cast<double>(cntIt->second);
            }
            profile.models.push_back(std::move(entry));
        }
        std::sort(profile.models.begin(),
                  profile.models.end(),
                  [](ModelCacheProfileEntry const & a, ModelCacheProfileEntry const & b)
                  {
                      if (a.turns != b.turns)
                      {
                          return a.turns > b.turns;
                      }
                      return a.model < b.model;
                  });

        if (profile.totalPromptTokens > 0 && profile.lastTurnPromptTokens > 0)
        {
            profile.contextTax =
              static_cast<double>(profile.totalPromptTokens)
              / static_cast<double>(profile.lastTurnPromptTokens);
        }

        profile.toolMs = std::accumulate(toolDurations.begin(), toolDurations.end(), std::int64_t{0});
        profile.wallMs = wallMs;
        if (profile.wallMs <= 0)
        {
            std::int64_t lastMark = 0;
            for (auto const & record : records)
            {
                lastMark = std::max(lastMark, readInt(record, "tMs"));
            }
            profile.wallMs = lastMark;
        }
        auto const spent = profile.contextBuildMs + profile.modelMs + profile.toolMs
                         + profile.harnessMs;
        profile.unaccountedMs = profile.wallMs > spent ? profile.wallMs - spent : 0;
        return profile;
    }

    std::string formatProfileSummary(AgentTraceProfile const & profile)
    {
        std::ostringstream out;
        out << std::fixed << std::setprecision(1);

        auto const share = [wall = profile.wallMs](std::int64_t ms)
        {
            if (wall <= 0)
            {
                return 0.0;
            }
            return static_cast<double>(ms) * 100.0 / static_cast<double>(wall);
        };

        out << "profile: wall=" << profile.wallMs << "ms turns=" << profile.turns
            << " toolCalls=" << profile.toolCalls << "\n";
        out << "  time split: model=" << profile.modelMs << "ms (" << share(profile.modelMs)
            << "%, prefill " << profile.modelPrefillMs << "ms / thinking "
            << profile.modelThinkingMs << "ms / generate "
            << profile.modelGenerateMs << "ms) tools=" << profile.toolMs << "ms ("
            << share(profile.toolMs) << "%) harness=" << profile.harnessMs << "ms ("
            << share(profile.harnessMs) << "%, judge " << profile.judgeMs
            << "ms) contextBuild=" << profile.contextBuildMs << "ms unaccounted="
            << profile.unaccountedMs << "ms\n";
        out << "  turns: p50=" << profile.turnDurationP50Ms << "ms p95="
            << profile.turnDurationP95Ms << "ms max=" << profile.turnDurationMaxMs
            << "ms | ttft p50=" << profile.ttftP50Ms << "ms p95=" << profile.ttftP95Ms
            << "ms | decode=" << profile.meanDecodeTokensPerSec << " tok/s prefill="
            << profile.meanPrefillTokensPerSec << " tok/s\n";
        out << "  context: promptTokens first=" << profile.firstTurnPromptTokens << " last="
            << profile.lastTurnPromptTokens << " total=" << profile.totalPromptTokens
            << " tax=" << profile.contextTax << "x cacheHit="
            << (profile.promptCacheHitRate * 100.0) << "%\n";
        out << "  token cost: new=" << profile.totalInputTokens
            << " cached=" << profile.totalCacheReadTokens
            << " cacheWrite=" << profile.totalCacheWriteTokens
            << " output=" << profile.totalOutputTokens
            << " total=" << (profile.totalPromptTokens + profile.totalOutputTokens) << "\n";
        out << "  prompt cache: misses=" << profile.cacheMissTurns << "/" << profile.turns
            << " systemPromptMutations=" << profile.systemPromptMutations
            << " cacheRewinds=" << profile.cacheRewindTurns
            << " | images kept=" << profile.imagesKept
            << " inLastTurn=" << profile.imagesInHistoryLastTurn
            << " | historyPrunes=" << profile.historyPrunes
            << " prunedMessages=" << profile.prunedMessages << " compactions="
            << profile.compactions << " (" << profile.compactionMessages
            << " messages, " << profile.compactionTokens << " tokens) compactionFailures="
            << profile.compactionFailures << "\n";
        out << "  waste: failedToolCalls=" << profile.failedToolCalls << " denied="
            << profile.deniedToolCalls << " turnsAfterFailure=" << profile.turnsAfterFailure
            << " (" << profile.turnsAfterFailureMs << "ms, "
            << profile.turnsAfterFailurePromptTokens << " prompt tokens) truncatedTurns="
            << profile.truncatedTurns << " nudges=" << profile.autonomousNudges
            << "/" << profile.truncationNudges
            << " readOnlyTurns=" << profile.turnsWithoutToolCalls << " ("
            << profile.readOnlyTurnsMs << "ms) mutatingToolCalls="
            << profile.mutatingToolCalls << "\n";
        out << "  slowest tools:";
        std::size_t shown = 0;
        for (auto const & tool : profile.tools)
        {
            if (shown++ == 5)
            {
                break;
            }
            out << "\n    " << tool.name << ": " << tool.totalMs << "ms total, " << tool.calls
                << " calls, avg " << (tool.calls > 0 ? tool.totalMs / static_cast<std::int64_t>(tool.calls) : 0)
                << "ms, max " << tool.maxMs << "ms, failures " << tool.failures;
        }
        return out.str();
    }

    AgentTraceProfile AgentTraceProfile::fromJson(nlohmann::json const & j)
    {
        AgentTraceProfile p;
        if (!j.is_object())
        {
            return p;
        }
        p.wallMs = j.value("wallMs", std::int64_t{0});
        p.turns = j.value("turns", std::size_t{0});
        p.toolCalls = j.value("toolCalls", std::size_t{0});

        if (j.contains("timeSplit") && j["timeSplit"].is_object())
        {
            auto const & ts = j["timeSplit"];
            p.contextBuildMs = ts.value("contextBuildMs", std::int64_t{0});
            p.modelMs = ts.value("modelMs", std::int64_t{0});
            p.modelPrefillMs = ts.value("modelPrefillMs", std::int64_t{0});
            p.modelThinkingMs = ts.value("modelThinkingMs", std::int64_t{0});
            p.modelGenerateMs = ts.value("modelGenerateMs", std::int64_t{0});
            p.toolMs = ts.value("toolMs", std::int64_t{0});
            p.harnessMs = ts.value("harnessMs", std::int64_t{0});
            p.unaccountedMs = ts.value("unaccountedMs", std::int64_t{0});
        }
        if (j.contains("turnTimings") && j["turnTimings"].is_object())
        {
            auto const & tt = j["turnTimings"];
            p.turnDurationP50Ms = tt.value("durationP50Ms", std::int64_t{0});
            p.turnDurationP95Ms = tt.value("durationP95Ms", std::int64_t{0});
            p.turnDurationMaxMs = tt.value("durationMaxMs", std::int64_t{0});
            p.ttftP50Ms = tt.value("ttftP50Ms", std::int64_t{0});
            p.ttftP95Ms = tt.value("ttftP95Ms", std::int64_t{0});
            p.meanDecodeTokensPerSec = tt.value("meanDecodeTokensPerSec", 0.0);
            p.meanPrefillTokensPerSec = tt.value("meanPrefillTokensPerSec", 0.0);
            p.thinkingChars = tt.value("thinkingChars", std::size_t{0});
            p.textChars = tt.value("textChars", std::size_t{0});
            p.toolJsonChars = tt.value("toolJsonChars", std::size_t{0});
        }
        if (j.contains("context") && j["context"].is_object())
        {
            auto const & ctx = j["context"];
            p.firstTurnPromptTokens = ctx.value("firstTurnPromptTokens", std::int64_t{0});
            p.lastTurnPromptTokens = ctx.value("lastTurnPromptTokens", std::int64_t{0});
            p.peakTurnPromptTokens = ctx.value("peakTurnPromptTokens", std::int64_t{0});
            p.totalPromptTokens = ctx.value("totalPromptTokens", std::int64_t{0});
            p.totalInputTokens = ctx.value("totalInputTokens", std::int64_t{0});
            p.totalOutputTokens = ctx.value("totalOutputTokens", std::int64_t{0});
            p.totalCacheReadTokens = ctx.value("totalCacheReadTokens", std::int64_t{0});
            p.totalCacheWriteTokens = ctx.value("totalCacheWriteTokens", std::int64_t{0});
            p.contextTax = ctx.value("contextTax", 0.0);
            p.promptCacheHitRate = ctx.value("promptCacheHitRate", 0.0);
            p.systemPromptMutations = ctx.value("systemPromptMutations", std::size_t{0});
            p.cacheMissTurns = ctx.value("cacheMissTurns", std::size_t{0});
            p.cacheRewindTurns = ctx.value("cacheRewindTurns", std::size_t{0});
            p.modelSwitches = ctx.value("modelSwitches", std::size_t{0});
            p.escalatedTurns = ctx.value("escalatedTurns", std::size_t{0});
            p.imagesInHistoryLastTurn = ctx.value("imagesInHistoryLastTurn", std::size_t{0});
            p.imagesKept = ctx.value("imagesKept", std::size_t{0});
            p.prunedMessages = ctx.value("prunedMessages", std::size_t{0});
            p.historyPrunes = ctx.value("historyPrunes", std::size_t{0});
            p.compactions = ctx.value("compactions", std::size_t{0});
            p.compactionMessages = ctx.value("compactionMessages", std::size_t{0});
            p.compactionTokens = ctx.value("compactionTokens", std::int64_t{0});
            p.compactionFailures = ctx.value("compactionFailures", std::size_t{0});
            if (ctx.contains("promptBytesByComponent") && ctx["promptBytesByComponent"].is_object())
            {
                p.promptBytesByComponent = ctx["promptBytesByComponent"];
            }
            p.largestToolResultBytes = ctx.value("largestToolResultBytes", std::int64_t{0});
            p.largestToolResultTurn = ctx.value("largestToolResultTurn", std::size_t{0});
        }
        if (j.contains("tokenCost") && j["tokenCost"].is_object())
        {
            auto const & tc = j["tokenCost"];
            p.totalInputTokens = tc.value("newInputTokens", p.totalInputTokens);
            p.totalCacheReadTokens = tc.value("cachedInputTokens", p.totalCacheReadTokens);
            p.totalCacheWriteTokens = tc.value("cacheWriteTokens", p.totalCacheWriteTokens);
            p.totalOutputTokens = tc.value("outputTokens", p.totalOutputTokens);
            p.totalPromptTokens = tc.value("totalPromptTokens", p.totalPromptTokens);
        }
        if (j.contains("tools") && j["tools"].is_array())
        {
            for (auto const & item : j["tools"])
            {
                p.tools.push_back(ToolProfileEntry::fromJson(item));
            }
        }
        if (j.contains("turnTimeline") && j["turnTimeline"].is_array())
        {
            for (auto const & item : j["turnTimeline"])
            {
                p.turnTimeline.push_back(TurnProfilePoint::fromJson(item));
            }
        }
        if (j.contains("tasks") && j["tasks"].is_array())
        {
            for (auto const & item : j["tasks"])
            {
                p.tasks.push_back(TaskProfileEntry::fromJson(item));
            }
        }
        if (j.contains("models") && j["models"].is_array())
        {
            for (auto const & item : j["models"])
            {
                p.models.push_back(ModelCacheProfileEntry::fromJson(item));
            }
        }
        if (j.contains("waste") && j["waste"].is_object())
        {
            auto const & w = j["waste"];
            p.truncatedTurns = w.value("truncatedTurns", std::size_t{0});
            p.failedToolCalls = w.value("failedToolCalls", std::size_t{0});
            p.deniedToolCalls = w.value("deniedToolCalls", std::size_t{0});
            p.turnsAfterFailure = w.value("turnsAfterFailure", std::size_t{0});
            p.turnsAfterFailureMs = w.value("turnsAfterFailureMs", std::int64_t{0});
            p.turnsAfterFailurePromptTokens = w.value("turnsAfterFailurePromptTokens", std::int64_t{0});
            p.turnsWithoutToolCalls = w.value("turnsWithoutToolCalls", std::size_t{0});
            p.readOnlyTurnsMs = w.value("readOnlyTurnsMs", std::int64_t{0});
            p.judgeMs = w.value("judgeMs", std::int64_t{0});
            p.mutatingToolCalls = w.value("mutatingToolCalls", std::size_t{0});
            p.autonomousNudges = w.value("autonomousNudges", std::size_t{0});
            p.truncationNudges = w.value("truncationNudges", std::size_t{0});
        }
        return p;
    }

    nlohmann::json SessionRunRecord::toJson() const
    {
        return {{"runId", runId},
                {"label", label},
                {"timestampMs", timestampMs},
                {"profile", profile.toJson()}};
    }

    SessionRunRecord SessionRunRecord::fromJson(nlohmann::json const & j)
    {
        SessionRunRecord r;
        r.runId = j.value("runId", "");
        r.label = j.value("label", "");
        r.timestampMs = j.value("timestampMs", std::int64_t{0});
        if (j.contains("profile"))
        {
            r.profile = AgentTraceProfile::fromJson(j["profile"]);
        }
        return r;
    }

    void SessionTraceHistory::clear()
    {
        m_runs.clear();
    }

    void SessionTraceHistory::addRun(SessionRunRecord run)
    {
        m_runs.push_back(std::move(run));
    }

    AgentTraceProfile SessionTraceHistory::aggregate() const
    {
        AgentTraceProfile agg;
        std::map<std::string, ToolProfileEntry> toolMap;
        std::map<std::string, TaskProfileEntry> taskMap;
        std::map<std::string, ModelCacheProfileEntry> modelMap;
        std::size_t turnOffset = 0;

        for (auto const & run : m_runs)
        {
            auto const & p = run.profile;
            agg.wallMs += p.wallMs;
            agg.turns += p.turns;
            agg.toolCalls += p.toolCalls;
            agg.contextBuildMs += p.contextBuildMs;
            agg.modelMs += p.modelMs;
            agg.modelPrefillMs += p.modelPrefillMs;
            agg.modelThinkingMs += p.modelThinkingMs;
            agg.modelGenerateMs += p.modelGenerateMs;
            agg.toolMs += p.toolMs;
            agg.harnessMs += p.harnessMs;
            agg.unaccountedMs += p.unaccountedMs;

            agg.turnDurationMaxMs = std::max(agg.turnDurationMaxMs, p.turnDurationMaxMs);
            if (agg.firstTurnPromptTokens == 0)
            {
                agg.firstTurnPromptTokens = p.firstTurnPromptTokens;
            }
            if (p.lastTurnPromptTokens > 0)
            {
                agg.lastTurnPromptTokens = p.lastTurnPromptTokens;
            }
            agg.peakTurnPromptTokens = std::max(agg.peakTurnPromptTokens, p.peakTurnPromptTokens);
            agg.totalPromptTokens += p.totalPromptTokens;
            agg.totalInputTokens += p.totalInputTokens;
            agg.totalOutputTokens += p.totalOutputTokens;
            agg.totalCacheReadTokens += p.totalCacheReadTokens;
            agg.totalCacheWriteTokens += p.totalCacheWriteTokens;
            agg.systemPromptMutations += p.systemPromptMutations;
            agg.cacheMissTurns += p.cacheMissTurns;
            agg.cacheRewindTurns += p.cacheRewindTurns;
            agg.modelSwitches += p.modelSwitches;
            agg.escalatedTurns += p.escalatedTurns;
            agg.imagesKept += p.imagesKept;
            agg.prunedMessages += p.prunedMessages;
            agg.historyPrunes += p.historyPrunes;
            agg.compactions += p.compactions;
            agg.compactionMessages += p.compactionMessages;
            agg.compactionTokens += p.compactionTokens;
            agg.compactionFailures += p.compactionFailures;
            agg.truncatedTurns += p.truncatedTurns;
            agg.failedToolCalls += p.failedToolCalls;
            agg.deniedToolCalls += p.deniedToolCalls;
            agg.turnsAfterFailure += p.turnsAfterFailure;
            agg.turnsAfterFailureMs += p.turnsAfterFailureMs;
            agg.turnsAfterFailurePromptTokens += p.turnsAfterFailurePromptTokens;
            agg.readOnlyTurnsMs += p.readOnlyTurnsMs;
            agg.judgeMs += p.judgeMs;
            agg.turnsWithoutToolCalls += p.turnsWithoutToolCalls;
            agg.mutatingToolCalls += p.mutatingToolCalls;
            agg.autonomousNudges += p.autonomousNudges;
            agg.truncationNudges += p.truncationNudges;

            for (auto pt : p.turnTimeline)
            {
                pt.turnIndex += turnOffset;
                agg.turnTimeline.push_back(std::move(pt));
            }
            turnOffset += p.turns;

            for (auto const & tool : p.tools)
            {
                auto & dst = toolMap[tool.name];
                dst.name = tool.name;
                dst.calls += tool.calls;
                dst.failures += tool.failures;
                dst.totalMs += tool.totalMs;
                dst.maxMs = std::max(dst.maxMs, tool.maxMs);
                dst.totalResultBytes += tool.totalResultBytes;
            }
            for (auto const & task : p.tasks)
            {
                auto & dst = taskMap[task.taskId];
                dst.taskId = task.taskId;
                if (dst.phase.empty())
                {
                    dst.phase = task.phase;
                }
                if (dst.role.empty())
                {
                    dst.role = task.role;
                }
                dst.turns += task.turns;
                dst.toolCalls += task.toolCalls;
                dst.failedToolCalls += task.failedToolCalls;
                dst.totalMs += task.totalMs;
                dst.modelMs += task.modelMs;
                dst.toolMs += task.toolMs;
                dst.inputTokens += task.inputTokens;
                dst.cacheReadTokens += task.cacheReadTokens;
                dst.cacheWriteTokens += task.cacheWriteTokens;
                dst.outputTokens += task.outputTokens;
                dst.totalPromptTokens += task.totalPromptTokens;
            }
            for (auto const & mdl : p.models)
            {
                auto & dst = modelMap[mdl.model];
                dst.model = mdl.model;
                if (dst.provider.empty())
                {
                    dst.provider = mdl.provider;
                }
                dst.turns += mdl.turns;
                dst.escalatedTurns += mdl.escalatedTurns;
                dst.totalMs += mdl.totalMs;
                dst.prefillMs += mdl.prefillMs;
                dst.generateMs += mdl.generateMs;
                dst.inputTokens += mdl.inputTokens;
                dst.cacheReadTokens += mdl.cacheReadTokens;
                dst.cacheWriteTokens += mdl.cacheWriteTokens;
                dst.outputTokens += mdl.outputTokens;
                dst.totalPromptTokens += mdl.totalPromptTokens;
                dst.cacheMissTurns += mdl.cacheMissTurns;
                dst.cacheRewindTurns += mdl.cacheRewindTurns;
            }
        }

        if (agg.totalPromptTokens > 0)
        {
            agg.promptCacheHitRate =
              static_cast<double>(agg.totalCacheReadTokens) / static_cast<double>(agg.totalPromptTokens);
        }
        if (agg.lastTurnPromptTokens > 0 && agg.totalPromptTokens > 0)
        {
            agg.contextTax =
              static_cast<double>(agg.totalPromptTokens) / static_cast<double>(agg.lastTurnPromptTokens);
        }

        for (auto & [k, v] : toolMap)
        {
            (void) k;
            agg.tools.push_back(std::move(v));
        }
        std::sort(agg.tools.begin(),
                  agg.tools.end(),
                  [](ToolProfileEntry const & a, ToolProfileEntry const & b)
                  { return a.totalMs > b.totalMs; });

        for (auto & [k, v] : taskMap)
        {
            (void) k;
            if (v.totalPromptTokens > 0)
            {
                v.cacheHitRate = static_cast<double>(v.cacheReadTokens)
                                 / static_cast<double>(v.totalPromptTokens);
            }
            agg.tasks.push_back(std::move(v));
        }
        std::sort(agg.tasks.begin(),
                  agg.tasks.end(),
                  [](TaskProfileEntry const & a, TaskProfileEntry const & b)
                  { return a.totalMs > b.totalMs; });

        for (auto & [k, v] : modelMap)
        {
            (void) k;
            if (v.totalPromptTokens > 0)
            {
                v.cacheHitRate = static_cast<double>(v.cacheReadTokens)
                                 / static_cast<double>(v.totalPromptTokens);
            }
            agg.models.push_back(std::move(v));
        }
        std::sort(agg.models.begin(),
                  agg.models.end(),
                  [](ModelCacheProfileEntry const & a, ModelCacheProfileEntry const & b)
                  { return a.turns > b.turns; });

        return agg;
    }

    nlohmann::json SessionTraceHistory::toJson() const
    {
        nlohmann::json arr = nlohmann::json::array();
        for (auto const & run : m_runs)
        {
            arr.push_back(run.toJson());
        }
        return arr;
    }

    void SessionTraceHistory::fromJson(nlohmann::json const & j)
    {
        m_runs.clear();
        if (!j.is_array())
        {
            return;
        }
        for (auto const & item : j)
        {
            m_runs.push_back(SessionRunRecord::fromJson(item));
        }
    }
} // namespace gladius::agent::trace

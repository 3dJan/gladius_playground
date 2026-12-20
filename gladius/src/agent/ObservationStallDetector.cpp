#include "ObservationStallDetector.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace gladius::agent
{
    namespace
    {
        /// @brief Bytes of one observation that take part in the hash
        constexpr std::size_t kHashPrefixBytes = 2048;
        /// @brief Identical lines inside one text block that count as an intra-text loop
        constexpr std::size_t kIntraTextRepeatThreshold = 4;
        /// @brief Shortest line that is compared for intra-text repetition
        constexpr std::size_t kMinRepeatedParagraphChars = 40;

        /// @brief Bytes of one text block that take part in near-duplicate comparison
        constexpr std::size_t kMaxTextBytes = 8192;
        /// @brief Words per shingle
        constexpr std::size_t kShingleWords = 3;
        /// @brief Shingles kept per text block after sampling
        constexpr std::size_t kMaxShingles = 512;
        /// @brief Text blocks remembered for near-duplicate and cycle comparison
        constexpr std::size_t kTextHistorySize = 8;
        /// @brief Blocks shorter than this are never compared for near duplicates
        constexpr std::size_t kMinNearDuplicateChars = 80;
        /// @brief Jaccard similarity that counts two blocks as the same reasoning
        constexpr double kNearDuplicateSimilarity = 0.8;
        /// @brief Consecutive similar blocks that prove a paraphrase loop
        constexpr std::size_t kNearDuplicateStreak = 3;
        /// @brief Longest paraphrased cycle that is recognised
        constexpr std::size_t kMaxCyclePeriod = 4;
        /// @brief Repeats of a paraphrased cycle that prove a loop
        constexpr std::size_t kNearCycleRepeats = 3;

        /// @brief Tool calls since the last mutation before the no-progress check fires
        constexpr std::size_t kNoProgressMinCalls = 12;
        /// @brief Tool-call/result fingerprints kept for the no-progress window
        constexpr std::size_t kProgressWindowSize = 16;
        /// @brief Distinct call signatures that still count as churn
        constexpr std::size_t kNoProgressMaxDistinctCalls = 4;
        /// @brief Distinct results that still count as no new information
        constexpr std::size_t kNoProgressMaxDistinctResults = 2;

        /// @brief Number of distinct values inside a bounded window
        std::size_t distinctCount(std::deque<std::size_t> const & window)
        {
            std::vector<std::size_t> values(window.begin(), window.end());
            std::sort(values.begin(), values.end());
            return static_cast<std::size_t>(std::unique(values.begin(), values.end())
                                           - values.begin());
        }
    } // namespace

    std::size_t ObservationStallDetector::hashObservation(std::string const & text) noexcept
    {
        std::string normalized;
        normalized.reserve(std::min(text.size(), kHashPrefixBytes));
        bool lastWasSpace = true;
        for (std::size_t i = 0; i < std::min(text.size(), kHashPrefixBytes); ++i)
        {
            auto const c = static_cast<unsigned char>(text[i]);
            if (std::isspace(c) != 0)
            {
                if (!lastWasSpace)
                {
                    normalized.push_back(' ');
                }
                lastWasSpace = true;
            }
            else
            {
                normalized.push_back(static_cast<char>(std::tolower(c)));
                lastWasSpace = false;
            }
        }
        return std::hash<std::string>{}(normalized);
    }

    void ObservationStallDetector::observeToolCall(std::string const & toolName,
                                                   nlohmann::json const & arguments)
    {
        if (m_repeatThreshold == 0)
        {
            return;
        }
        // Arguments are serialized with sorted keys so equal calls hash equal even when the
        // model reorders keys between repeats.
        std::string signature = toolName;
        signature.push_back('\0');
        signature += arguments.dump();
        std::size_t const fingerprint = std::hash<std::string>{}(signature);
        std::size_t const repeats = ++m_toolRepeatCounts[fingerprint];
        m_worstToolRepeatCount = std::max(m_worstToolRepeatCount, repeats);

        ++m_toolCallsSinceMutation;
        m_toolWindow.push_back(fingerprint);
        if (m_toolWindow.size() > kProgressWindowSize)
        {
            m_toolWindow.pop_front();
        }
    }

    void ObservationStallDetector::observeToolResult(std::string const & toolName,
                                                     nlohmann::json const & result)
    {
        if (m_repeatThreshold == 0)
        {
            return;
        }
        std::string signature = toolName;
        signature.push_back('\0');
        signature += result.dump();

        ++m_resultsSinceMutation;
        m_resultWindow.push_back(std::hash<std::string>{}(signature));
        if (m_resultWindow.size() > kProgressWindowSize)
        {
            m_resultWindow.pop_front();
        }
    }

    void ObservationStallDetector::observeText(std::string const & text)
    {
        if (m_repeatThreshold == 0 || text.empty())
        {
            return;
        }
        std::size_t const textRepeats = ++m_textRepeatCounts[hashObservation(text)];
        m_worstTextRepeatCount = std::max(m_worstTextRepeatCount, textRepeats);

        // A model that re-derives the same paragraph verbatim inside one block is looping even
        // when every whole-block observation is unique, so count long repeated lines too.
        // Keys are views into `text`, which outlives the map: no line is copied.
        std::map<std::string_view, std::size_t> paragraphCounts;
        std::size_t lineStart = 0;
        while (lineStart <= text.size())
        {
            std::size_t const lineEnd = std::min(text.find('\n', lineStart), text.size());
            std::string_view const line(text.data() + lineStart, lineEnd - lineStart);
            auto const first = line.find_first_not_of(" \t\r");
            if (first != std::string_view::npos)
            {
                auto const last = line.find_last_not_of(" \t\r");
                std::string_view const trimmed = line.substr(first, last - first + 1);
                if (trimmed.size() >= kMinRepeatedParagraphChars)
                {
                    ++paragraphCounts[trimmed];
                }
            }
            if (lineEnd >= text.size())
            {
                break;
            }
            lineStart = lineEnd + 1;
        }
        for (auto const & [paragraph, count] : paragraphCounts)
        {
            m_worstIntraTextRepeat = std::max(m_worstIntraTextRepeat, count);
        }

        if (text.size() < kMinNearDuplicateChars)
        {
            return;
        }
        Fingerprint const fingerprint = makeShingles(text);
        if (fingerprint.empty())
        {
            return;
        }
        if (!m_textHistory.empty()
            && similarity(fingerprint, m_textHistory.back()) >= kNearDuplicateSimilarity)
        {
            ++m_nearDuplicateStreak;
        }
        else
        {
            m_nearDuplicateStreak = 0;
        }
        // A paraphrased cycle alternates similar blocks, so the consecutive streak stays low:
        // compare against the block one and two periods back instead. Period 1 is the
        // consecutive streak above, not a cycle.
        for (std::size_t period = 2; period <= kMaxCyclePeriod; ++period)
        {
            if (m_textHistory.size() < 2 * period)
            {
                break;
            }
            if (similarity(fingerprint, m_textHistory[m_textHistory.size() - period])
                  >= kNearDuplicateSimilarity
                && similarity(fingerprint, m_textHistory[m_textHistory.size() - 2 * period])
                     >= kNearDuplicateSimilarity)
            {
                m_worstNearCycle = std::max(m_worstNearCycle, kNearCycleRepeats);
            }
        }
        m_textHistory.push_back(fingerprint);
        if (m_textHistory.size() > kTextHistorySize)
        {
            m_textHistory.pop_front();
        }
    }

    void ObservationStallDetector::noteMutation()
    {
        clearStreaks();
    }

    ObservationStallDetector::Verdict ObservationStallDetector::check() const noexcept
    {
        return evaluate() == Reason::None ? Verdict::None : Verdict::Escalate;
    }

    ObservationStallDetector::Reason ObservationStallDetector::reason() const noexcept
    {
        return evaluate();
    }

    ObservationStallDetector::Reason ObservationStallDetector::evaluate() const noexcept
    {
        if (m_repeatThreshold == 0)
        {
            return Reason::None;
        }
        if (m_worstToolRepeatCount >= m_repeatThreshold)
        {
            return Reason::RepeatedCall;
        }
        if (m_worstTextRepeatCount >= m_repeatThreshold)
        {
            return Reason::RepeatedText;
        }
        if (m_worstIntraTextRepeat >= kIntraTextRepeatThreshold)
        {
            return Reason::IntraTextRepeat;
        }
        if (m_nearDuplicateStreak >= kNearDuplicateStreak)
        {
            return Reason::NearDuplicateText;
        }
        if (m_worstNearCycle >= kNearCycleRepeats)
        {
            return Reason::NearDuplicateCycle;
        }
        if (m_toolCallsSinceMutation >= kNoProgressMinCalls
            && distinctCount(m_toolWindow) <= kNoProgressMaxDistinctCalls)
        {
            return Reason::NoProgress;
        }
        if (m_resultsSinceMutation >= kNoProgressMinCalls
            && distinctCount(m_resultWindow) <= kNoProgressMaxDistinctResults)
        {
            return Reason::NoProgress;
        }
        return Reason::None;
    }

    char const * ObservationStallDetector::toString(Reason reason) noexcept
    {
        switch (reason)
        {
        case Reason::None:
            return "none";
        case Reason::RepeatedCall:
            return "repeated_call";
        case Reason::RepeatedText:
            return "repeated_text";
        case Reason::IntraTextRepeat:
            return "intra_text_repeat";
        case Reason::NearDuplicateText:
            return "near_duplicate_text";
        case Reason::NearDuplicateCycle:
            return "near_duplicate_cycle";
        case Reason::NoProgress:
            return "no_progress";
        }
        return "none";
    }

    std::size_t ObservationStallDetector::worstRepeatCount() const noexcept
    {
        return std::max({m_worstToolRepeatCount,
                         m_worstTextRepeatCount,
                         m_worstIntraTextRepeat});
    }

    void ObservationStallDetector::noteEscalation() noexcept
    {
        m_everEscalated = true;
        clearStreaks();
    }

    void ObservationStallDetector::clearStreaks() noexcept
    {
        m_toolRepeatCounts.clear();
        m_textRepeatCounts.clear();
        m_worstToolRepeatCount = 0;
        m_worstTextRepeatCount = 0;
        m_worstIntraTextRepeat = 0;
        m_textHistory.clear();
        m_nearDuplicateStreak = 0;
        m_worstNearCycle = 0;
        m_toolWindow.clear();
        m_resultWindow.clear();
        m_toolCallsSinceMutation = 0;
        m_resultsSinceMutation = 0;
    }

    ObservationStallDetector::Fingerprint
    ObservationStallDetector::makeShingles(std::string const & text)
    {
        std::string normalized;
        normalized.reserve(std::min(text.size(), kMaxTextBytes));
        bool lastWasSpace = true;
        for (std::size_t i = 0; i < std::min(text.size(), kMaxTextBytes); ++i)
        {
            auto const c = static_cast<unsigned char>(text[i]);
            if (std::isalnum(c) != 0)
            {
                normalized.push_back(static_cast<char>(std::tolower(c)));
                lastWasSpace = false;
            }
            else if (!lastWasSpace)
            {
                normalized.push_back(' ');
                lastWasSpace = true;
            }
        }

        // Views into `normalized`: tokenizing without allocating one string per word.
        std::vector<std::string_view> words;
        words.reserve(normalized.size() / 4 + 1);
        std::size_t wordStart = 0;
        while (wordStart < normalized.size())
        {
            wordStart = normalized.find_first_not_of(' ', wordStart);
            if (wordStart == std::string::npos)
            {
                break;
            }
            std::size_t const wordEnd = std::min(normalized.find(' ', wordStart), normalized.size());
            words.emplace_back(normalized.data() + wordStart, wordEnd - wordStart);
            wordStart = wordEnd;
        }

        Fingerprint shingles;
        if (words.size() >= kShingleWords)
        {
            shingles.reserve(words.size() - kShingleWords + 1);
        }
        for (std::size_t i = 0; i + kShingleWords <= words.size(); ++i)
        {
            std::uint64_t hash = 1469598103934665603ULL;
            for (std::size_t word = 0; word < kShingleWords; ++word)
            {
                for (char const c : words[i + word])
                {
                    hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(c));
                    hash *= 1099511628211ULL;
                }
                hash ^= 0xFFULL;
                hash *= 1099511628211ULL;
            }
            shingles.push_back(hash);
        }
        std::sort(shingles.begin(), shingles.end());
        shingles.erase(std::unique(shingles.begin(), shingles.end()), shingles.end());
        if (shingles.size() > kMaxShingles)
        {
            std::size_t const stride = (shingles.size() + kMaxShingles - 1) / kMaxShingles;
            Fingerprint sampled;
            sampled.reserve(kMaxShingles);
            for (std::size_t i = 0; i < shingles.size(); i += stride)
            {
                sampled.push_back(shingles[i]);
            }
            shingles = std::move(sampled);
        }
        return shingles;
    }

    double ObservationStallDetector::similarity(Fingerprint const & lhs,
                                                Fingerprint const & rhs) noexcept
    {
        if (lhs.empty() || rhs.empty())
        {
            return 0.0;
        }
        std::size_t intersection = 0;
        std::size_t i = 0;
        std::size_t j = 0;
        while (i < lhs.size() && j < rhs.size())
        {
            if (lhs[i] < rhs[j])
            {
                ++i;
            }
            else if (rhs[j] < lhs[i])
            {
                ++j;
            }
            else
            {
                ++intersection;
                ++i;
                ++j;
            }
        }
        std::size_t const unionSize = lhs.size() + rhs.size() - intersection;
        return unionSize == 0 ? 0.0
                              : static_cast<double>(intersection) / static_cast<double>(unionSize);
    }
} // namespace gladius::agent
#include "ObservationStallDetector.h"

#include <algorithm>
#include <cctype>
#include <functional>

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
        ++m_toolRepeatCounts[hashObservation(signature)];
    }

    void ObservationStallDetector::observeText(std::string const & text)
    {
        if (m_repeatThreshold == 0 || text.empty())
        {
            return;
        }
        ++m_textRepeatCounts[hashObservation(text)];

        // A model that re-derives the same paragraph verbatim inside one block is looping even
        // when every whole-block observation is unique, so count long repeated lines too.
        std::map<std::string, std::size_t> paragraphCounts;
        std::istringstream lines{text};
        std::string line;
        while (std::getline(lines, line))
        {
            auto const first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos)
            {
                continue;
            }
            auto const last = line.find_last_not_of(" \t\r");
            std::string const trimmed = line.substr(first, last - first + 1);
            if (trimmed.size() >= kMinRepeatedParagraphChars)
            {
                ++paragraphCounts[trimmed];
            }
        }
        for (auto const & [paragraph, count] : paragraphCounts)
        {
            m_worstIntraTextRepeat = std::max(m_worstIntraTextRepeat, count);
        }
    }

    void ObservationStallDetector::noteMutation()
    {
        m_toolRepeatCounts.clear();
        m_textRepeatCounts.clear();
        m_worstIntraTextRepeat = 0;
    }

    ObservationStallDetector::Verdict ObservationStallDetector::check() const noexcept
    {
        if (m_repeatThreshold == 0)
        {
            return Verdict::None;
        }
        return worstRepeatCount() >= m_repeatThreshold
                   || m_worstIntraTextRepeat >= kIntraTextRepeatThreshold
                 ? Verdict::Escalate
                 : Verdict::None;
    }

    std::size_t ObservationStallDetector::worstRepeatCount() const noexcept
    {
        auto const worst = [](std::map<std::size_t, std::size_t> const & counts) noexcept
        {
            return counts.empty()
                     ? std::size_t{0}
                     : std::max_element(counts.begin(),
                                        counts.end(),
                                        [](auto const & a, auto const & b) noexcept
                                        { return a.second < b.second; })
                         ->second;
        };
        return std::max({worst(m_toolRepeatCounts), worst(m_textRepeatCounts), m_worstIntraTextRepeat});
    }

    void ObservationStallDetector::noteEscalation() noexcept
    {
        m_everEscalated = true;
        m_toolRepeatCounts.clear();
        m_textRepeatCounts.clear();
        m_worstIntraTextRepeat = 0;
    }
} // namespace gladius::agent
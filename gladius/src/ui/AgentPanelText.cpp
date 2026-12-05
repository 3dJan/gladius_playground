#include "AgentPanelText.h"

#include <cctype>
#include <cstddef>
#include <string>

namespace gladius::ui::agentText
{
    std::string humaniseName(std::string const & toolName)
    {
        std::string out;
        bool atWordStart = true;
        for (char c : toolName)
        {
            if (c == '_')
            {
                atWordStart = true;
                out += ' ';
                continue;
            }
            out += atWordStart ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
            atWordStart = false;
        }
        return out;
    }

    std::string historyLabel(std::string const & prompt, std::size_t maxChars)
    {
        std::string singleLine;
        bool pendingSpace = false;
        for (char const c : prompt)
        {
            if (std::isspace(static_cast<unsigned char>(c)) != 0)
            {
                pendingSpace = !singleLine.empty();
                continue;
            }
            if (pendingSpace)
            {
                singleLine += ' ';
                pendingSpace = false;
            }
            singleLine += c;
        }

        std::size_t codePoints = 0;
        std::size_t byteLimit = singleLine.size();
        for (std::size_t i = 0; i < singleLine.size(); ++i)
        {
            auto const byte = static_cast<unsigned char>(singleLine[i]);
            if ((byte & 0xC0u) == 0x80u)
            {
                continue;
            }
            if (codePoints == maxChars)
            {
                byteLimit = i;
                break;
            }
            ++codePoints;
        }
        if (byteLimit == singleLine.size())
        {
            return singleLine;
        }
        return singleLine.substr(0, byteLimit) + "...";
    }
} // namespace gladius::ui::agentText

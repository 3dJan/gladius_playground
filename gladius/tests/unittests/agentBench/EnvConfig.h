#pragma once

#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

namespace gladius::agent::bench
{
    /// @brief Reads an environment override, falling back when unset or empty
    [[nodiscard]] inline std::string envOr(char const * name, std::string const & fallback)
    {
        char const * const value = std::getenv(name);
        return (value != nullptr && *value != '\0') ? std::string{value} : fallback;
    }

    /// @brief Reads an integer override, falling back on a non-numeric value
    [[nodiscard]] inline int envInt(char const * name, int fallback)
    {
        std::string const raw = envOr(name, "");
        if (raw.empty())
        {
            return fallback;
        }
        try
        {
            return std::stoi(raw);
        }
        catch (std::exception const &)
        {
            return fallback;
        }
    }

    /// @brief Splits a `;`-separated environment list into entries
    [[nodiscard]] inline std::vector<std::string> envList(char const * name)
    {
        std::vector<std::string> out;
        std::string const raw = envOr(name, "");
        std::size_t start = 0;
        while (start <= raw.size())
        {
            auto const end = raw.find(';', start);
            auto const piece =
                raw.substr(start, end == std::string::npos ? std::string::npos : end - start);
            if (!piece.empty())
            {
                out.push_back(piece);
            }
            if (end == std::string::npos)
            {
                break;
            }
            start = end + 1;
        }
        return out;
    }

    /// @brief Splits an environment list of ids on both `;` and `,`, trimming whitespace
    /// @details Shell invocations quote a `;`-separated list awkwardly, so id lists accept `,` too.
    [[nodiscard]] inline std::vector<std::string> envIdList(char const * name)
    {
        std::vector<std::string> out;
        for (auto const & entry : envList(name))
        {
            std::size_t start = 0;
            while (start <= entry.size())
            {
                auto const end = entry.find(',', start);
                auto const piece =
                    entry.substr(start, end == std::string::npos ? std::string::npos : end - start);
                auto const first = piece.find_first_not_of(" \t");
                auto const last = piece.find_last_not_of(" \t");
                if (first != std::string::npos)
                {
                    out.push_back(piece.substr(first, last - first + 1));
                }
                if (end == std::string::npos)
                {
                    break;
                }
                start = end + 1;
            }
        }
        return out;
    }
} // namespace gladius::agent::bench

#pragma once

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <optional>
#include <string>

namespace gladius::agent
{
    /// @brief Model id without vendor prefix, context suffix or variant suffix, lower-cased
    /// @details Discovery merges listings from different protocols that spell the same model as
    ///          `subq-savant-1.5`, `subquadratic/subq-savant-1.5` or `anthropic/subq-savant-1.5[1m]`.
    [[nodiscard]] inline std::string canonicalModelName(std::string const & modelId)
    {
        std::string name = modelId;
        if (auto const slash = name.rfind('/'); slash != std::string::npos)
        {
            name.erase(0, slash + 1);
        }
        if (auto const bracket = name.find('['); bracket != std::string::npos)
        {
            name.erase(bracket);
        }
        if (auto const colon = name.find(':'); colon != std::string::npos)
        {
            name.erase(colon);
        }
        std::transform(name.begin(),
                       name.end(),
                       name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return name;
    }

    /// @brief True when the endpoint is SubQ's hosted API
    [[nodiscard]] inline bool isSubQEndpoint(std::string const & endpoint)
    {
        return endpoint.find("api.subq.ai") != std::string::npos;
    }

    /// @brief True when the model id names a SubQ model
    /// @details SubQ's Models API only returns ids, names and ownership; model families are the
    ///          only stable thing in the listing.
    [[nodiscard]] inline bool isSubQModel(std::string const & modelId)
    {
        std::string const name = canonicalModelName(modelId);
        for (char const * prefix : {"subq-savant", "subq-snap", "subq-preview", "subq-1p2-medium"})
        {
            if (name.rfind(prefix, 0) == 0)
            {
                return true;
            }
        }
        return false;
    }

    /// @brief Vision capability published by the vendor for models whose API omits modalities
    /// @return Empty when nothing is known; callers must then fail closed or use an override
    /// @details Both SubQ Savant and SubQ Snap accept image input, but `GET /v1/models` reports no
    ///          architecture or modality fields.
    [[nodiscard]] inline std::optional<bool> knownVisionCapability(std::string const & endpoint,
                                                                   std::string const & modelId)
    {
        if (isSubQEndpoint(endpoint) || isSubQModel(modelId))
        {
            return true;
        }
        return std::nullopt;
    }

    /// @brief Sampling temperature the vendor fixes for this model, if any
    /// @return Empty when the configured temperature may be sent unchanged
    /// @details SubQ Chat Completions returns `400 unsupported_value` for any temperature other
    ///          than `1`; the value must therefore be clamped regardless of the generic default.
    [[nodiscard]] inline std::optional<double> fixedTemperature(std::string const & endpoint,
                                                                std::string const & modelId)
    {
        if (isSubQEndpoint(endpoint) || isSubQModel(modelId))
        {
            return 1.0;
        }
        return std::nullopt;
    }
} // namespace gladius::agent

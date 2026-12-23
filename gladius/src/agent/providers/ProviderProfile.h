#pragma once

#include "ReasoningEffort.h"

#include <algorithm>
#include <cstdio>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace gladius::agent
{
    /// @brief Wire protocol / API type (distinct from the provider name or host)
    enum class ApiType
    {
        OpenAiCompatible = 0,
        Anthropic = 1
    };

    [[nodiscard]] inline char const * toString(ApiType type) noexcept
    {
        switch (type)
        {
        case ApiType::OpenAiCompatible:
            return "openai";
        case ApiType::Anthropic:
            return "anthropic";
        }
        return "openai";
    }

    [[nodiscard]] inline ApiType apiTypeFromString(std::string const & s) noexcept
    {
        if (s == "anthropic")
        {
            return ApiType::Anthropic;
        }
        return ApiType::OpenAiCompatible;
    }

    [[nodiscard]] inline bool isLocalEndpoint(std::string const & endpoint)
    {
        return endpoint.find("localhost") != std::string::npos
               || endpoint.find("127.0.0.1") != std::string::npos
               || endpoint.find("0.0.0.0") != std::string::npos
               || endpoint.find("[::1]") != std::string::npos
               || endpoint.find(":11434") != std::string::npos
               || endpoint.find(":1234") != std::string::npos
               || endpoint.find(":8080") != std::string::npos;
    }

    [[nodiscard]] inline bool isOpenRouterEndpoint(std::string const & endpoint)
    {
        return endpoint.find("openrouter.ai") != std::string::npos;
    }

    /**
     * @brief Credential account name for a provider profile
     *
     * Derived only from the stable profile id, so it stays the same across sessions,
     * renames and versions, and never contains anything secret. It is what the user
     * sees in the browser password manager (e.g. "gladius-openai").
     */
    [[nodiscard]] inline std::string credentialUsername(std::string const & profileId)
    {
        std::string result = "gladius-";
        for (char c : profileId)
        {
            bool const allowed = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                                 || (c >= '0' && c <= '9') || c == '_' || c == '-';
            result += allowed ? c : '-';
        }
        return result;
    }

    /// @brief Metadata for a discovered or configured LLM model
    struct ModelMetadata
    {
        std::string id;
        std::string name;
        int contextLength = 0;
        /// @brief Completion-token ceiling the endpoint reports for this model; 0 is unknown
        /// @details OpenRouter publishes it per model (top_provider.max_completion_tokens);
        ///          other endpoints often report nothing, so 0 must never be read as "no output".
        int maxOutputTokens = 0;
        double promptPricePerMillion = -1.0;
        double completionPricePerMillion = -1.0;
        bool supportsVision = false;
        /// @brief True when `supportsVision` was reported by a model-list endpoint
        bool visionKnown = false;
        /// @brief Optional user-selected vision capability; an empty value uses discovered metadata
        std::optional<bool> visionOverride;
        bool isFree = false;
        /// @brief Reasoning efforts the endpoint advertises; empty means "unknown"
        /// @details An empty list keeps every level selectable: silence is not evidence that the
        ///          server rejects an effort, and many local servers simply do not report metadata.
        std::vector<ReasoningEffort> supportedReasoningEfforts;

        /// @brief Whether an effort may be sent to this model (`Auto` always may)
        [[nodiscard]] bool supportsReasoningEffort(ReasoningEffort effort) const
        {
            if (supportedReasoningEfforts.empty() || effort == ReasoningEffort::Auto)
            {
                return true;
            }
            return std::find(supportedReasoningEfforts.begin(), supportedReasoningEfforts.end(), effort)
                   != supportedReasoningEfforts.end();
        }

        [[nodiscard]] std::string formatPriceSummary() const
        {
            if (isFree || (promptPricePerMillion == 0.0 && completionPricePerMillion == 0.0))
            {
                return "Free";
            }
            if (promptPricePerMillion >= 0.0 && completionPricePerMillion >= 0.0)
            {
                char buf[96];
                std::snprintf(buf,
                              sizeof(buf),
                              "$%.2f in / $%.2f out per 1M",
                              promptPricePerMillion,
                              completionPricePerMillion);
                return buf;
            }
            return "Pricing unknown";
        }

        [[nodiscard]] nlohmann::json toJson() const
        {
            std::vector<std::string> effortNames;
            for (auto const effort : supportedReasoningEfforts)
            {
                effortNames.emplace_back(toString(effort));
            }
            return {{"id", id},
                    {"name", name},
                    {"contextLength", contextLength},
                    {"maxOutputTokens", maxOutputTokens},
                    {"promptPricePerMillion", promptPricePerMillion},
                    {"completionPricePerMillion", completionPricePerMillion},
                    {"supportsVision", supportsVision},
                    {"visionKnown", visionKnown},
                    {"visionOverride",
                     visionOverride.has_value() ? nlohmann::json(*visionOverride) : nlohmann::json(nullptr)},
                    {"isFree", isFree},
                    {"supportedReasoningEfforts", effortNames}};
        }

        static ModelMetadata fromJson(nlohmann::json const & j)
        {
            ModelMetadata m;
            m.id = j.value("id", "");
            m.name = j.value("name", "");
            m.contextLength = j.value("contextLength", 0);
            m.maxOutputTokens = j.value("maxOutputTokens", 0);
            m.promptPricePerMillion = j.value("promptPricePerMillion", -1.0);
            m.completionPricePerMillion = j.value("completionPricePerMillion", -1.0);
            m.supportsVision = j.value("supportsVision", false);
            m.visionKnown = j.value("visionKnown", false);
            if (auto const it = j.find("visionOverride"); it != j.end() && it->is_boolean())
            {
                m.visionOverride = it->get<bool>();
            }
            m.isFree = j.value("isFree", false);
            if (auto const it = j.find("supportedReasoningEfforts");
                it != j.end() && it->is_array())
            {
                for (auto const & entry : *it)
                {
                    if (!entry.is_string())
                    {
                        continue;
                    }
                    auto const effort = reasoningEffortFromString(entry.get<std::string>());
                    if (effort != ReasoningEffort::Auto)
                    {
                        m.supportedReasoningEfforts.push_back(effort);
                    }
                }
            }
            return m;
        }
    };

    /// @brief Named LLM provider profile supporting multiple models
    struct ProviderProfile
    {
        std::string id;
        std::string name;
        ApiType apiType = ApiType::OpenAiCompatible;
        std::string endpoint;
        std::vector<std::string> models;
        std::unordered_map<std::string, ModelMetadata> modelMetadata;

        /**
         * @brief True if the model is part of this profile's configured model list
         * @details Selections are persisted separately from the profiles, so a saved selection can
         *          outlive the model it names (a model removed in Settings, or one that was never
         *          added after a provider was recreated). Anything that resolves a selection must
         *          check this, otherwise a stale model keeps being called while never being listed.
         */
        [[nodiscard]] bool hasModel(std::string const & model) const
        {
            return std::find(models.begin(), models.end(), model) != models.end();
        }

        /**
         * @brief True if this provider/model can be used right now (has a credential, is local, or is OpenRouter free)
         * @param hasCredential Whether a credential is currently available for this profile
         * @details The credential is passed in rather than stored here: ProviderProfile is a
         *          persisted settings object and must never contain the API key. Does not say
         *          whether the model is configured in this profile; see hasModel().
         */
        [[nodiscard]] bool isModelAvailable(std::string const & model, bool hasCredential) const
        {
            if (model.empty())
            {
                return false;
            }
            if (hasCredential || isLocalEndpoint(endpoint))
            {
                return true;
            }
            if (isOpenRouterEndpoint(endpoint))
            {
                if (model.size() >= 5 && model.substr(model.size() - 5) == ":free")
                {
                    return true;
                }
                auto it = modelMetadata.find(model);
                return it != modelMetadata.end() && it->second.isFree;
            }
            return false;
        }

        [[nodiscard]] nlohmann::json toJson() const
        {
            nlohmann::json metaObj = nlohmann::json::object();
            for (auto const & [mid, meta] : modelMetadata)
            {
                metaObj[mid] = meta.toJson();
            }
            return {
              {"id", id},
              {"name", name},
              {"apiType", toString(apiType)},
              {"endpoint", endpoint},
              {"models", models},
              {"modelMetadata", std::move(metaObj)}};
        }

        static ProviderProfile fromJson(nlohmann::json const & j)
        {
            ProviderProfile p;
            p.id = j.value("id", "");
            p.name = j.value("name", "");
            if (j.contains("apiType"))
            {
                p.apiType = apiTypeFromString(j.value("apiType", "openai"));
            }
            else
            {
                p.apiType = apiTypeFromString(j.value("kind", "openai"));
            }
            p.endpoint = j.value("endpoint", "");
            p.models = j.value("models", std::vector<std::string>{});
            if (j.contains("modelMetadata") && j["modelMetadata"].is_object())
            {
                for (auto const & [k, v] : j["modelMetadata"].items())
                {
                    p.modelMetadata.emplace(k, ModelMetadata::fromJson(v));
                }
            }
            return p;
        }

    };

    /// @brief Replaces endpoint metadata while retaining the user's explicit capability choice
    [[nodiscard]] inline ModelMetadata mergeDiscoveredModelMetadata(
      ModelMetadata const & current,
      ModelMetadata discovered)
    {
        discovered.visionOverride = current.visionOverride;
        return discovered;
    }

    /**
     * @brief Id not used by any profile yet, derived from @p prefix
     * @details Profile ids key the credential store, so a new profile must never reuse an id an
     *          existing profile (or a reserved wizard draft) still owns.
     */
    [[nodiscard]] inline std::string makeUniqueProfileId(
      std::vector<ProviderProfile> const & profiles, std::string const & prefix)
    {
        std::string candidate = prefix;
        int suffix = 2;
        while (std::any_of(profiles.begin(),
                           profiles.end(),
                           [&](ProviderProfile const & profile) { return profile.id == candidate; }))
        {
            candidate = prefix + "_" + std::to_string(suffix++);
        }
        return candidate;
    }

    /**
     * @brief First free name in a sequence: @p desired, else "desired 2", "desired 3", ...
     */
    [[nodiscard]] inline std::string makeUniqueName(std::vector<std::string> const & takenNames,
                                                    std::string const & desired)
    {
        std::string const base = desired.empty() ? std::string{"Provider"} : desired;
        std::string candidate = base;
        int suffix = 2;
        while (std::find(takenNames.begin(), takenNames.end(), candidate) != takenNames.end())
        {
            candidate = base + " " + std::to_string(suffix++);
        }
        return candidate;
    }

    /**
     * @brief Display name not used by any profile yet, derived from @p desired
     * @details Names are shown in pickers and are also ImGui item ids; duplicates therefore
     *          assert in debug builds and make a profile impossible to tell apart from another.
     *          @p ignoreId lets a profile keep its own name while it is being renamed.
     */
    [[nodiscard]] inline std::string makeUniqueProfileName(
      std::vector<ProviderProfile> const & profiles,
      std::string const & desired,
      std::string const & ignoreId = {})
    {
        std::vector<std::string> takenNames;
        takenNames.reserve(profiles.size());
        for (auto const & profile : profiles)
        {
            if (profile.id != ignoreId)
            {
                takenNames.push_back(profile.name);
            }
        }
        return makeUniqueName(takenNames, desired);
    }

    /**
     * @brief Whether images may be sent to a model
     * @details User overrides take precedence over discovery. Unknown or absent capability metadata
     *          fails closed; positive values from older profiles remain usable even if they predate
     *          the `visionKnown` field.
     */
    [[nodiscard]] inline bool modelSupportsVision(ProviderProfile const & profile,
                                                  std::string const & model)
    {
        auto const it = profile.modelMetadata.find(model);
        if (it == profile.modelMetadata.end())
        {
            return false;
        }
        ModelMetadata const & meta = it->second;
        if (meta.visionOverride.has_value())
        {
            return *meta.visionOverride;
        }
        return meta.supportsVision;
    }

    /// @brief Identifies a specific (provider profile, model) pair for primary or fallback routing
    struct ModelSelection
    {
        std::string profileId;
        std::string model;

        [[nodiscard]] bool operator==(ModelSelection const & other) const noexcept
        {
            return profileId == other.profileId && model == other.model;
        }

        [[nodiscard]] nlohmann::json toJson() const
        {
            return {{"profileId", profileId}, {"model", model}};
        }

        static ModelSelection fromJson(nlohmann::json const & j)
        {
            return ModelSelection{j.value("profileId", ""), j.value("model", "")};
        }
    };
} // namespace gladius::agent

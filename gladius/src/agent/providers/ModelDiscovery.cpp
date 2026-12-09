#include "ModelDiscovery.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace gladius::agent
{
    namespace
    {
        /// @brief Builds a friendly failure for a local (non-HTTP) discovery problem
        [[nodiscard]] ProviderError
        makeError(ProviderErrorKind kind, char const * message, char const * hint = "")
        {
            return ProviderError{kind, message, hint, ""};
        }

        std::string trimTrailingSlash(std::string url)
        {
            while (!url.empty() && url.back() == '/')
            {
                url.pop_back();
            }
            return url;
        }

        double parsePricePerMillion(nlohmann::json const & val)
        {
            try
            {
                double perToken = -1.0;
                if (val.is_string())
                {
                    std::string const s = val.get<std::string>();
                    if (!s.empty())
                    {
                        perToken = std::stod(s);
                    }
                }
                else if (val.is_number())
                {
                    perToken = val.get<double>();
                }
                if (perToken >= 0.0)
                {
                    return perToken * 1000000.0;
                }
            }
            catch (...)
            {
            }
            return -1.0;
        }

        ModelMetadata parseModelMetadata(nlohmann::json const & entry, bool localEndpoint)
        {
            ModelMetadata meta;
            meta.id = entry.value("id", "");
            meta.name = entry.value("name", meta.id);
            meta.contextLength = entry.value("context_length", 0);
            if (meta.contextLength <= 0)
            {
                meta.contextLength = entry.value("max_context_length", 0);
            }
            // The completion ceiling is model metadata too: a manually configured output
            // budget above it is rejected by the endpoint.
            meta.maxOutputTokens = entry.value("max_output_tokens", 0);
            if (meta.maxOutputTokens <= 0)
            {
                meta.maxOutputTokens = entry.value("max_completion_tokens", 0);
            }
            if (meta.maxOutputTokens <= 0 && entry.contains("top_provider") &&
                entry["top_provider"].is_object())
            {
                // OpenRouter's shape: the serving provider's limits live under top_provider
                meta.maxOutputTokens = entry["top_provider"].value("max_completion_tokens", 0);
            }

            if (entry.contains("pricing") && entry["pricing"].is_object())
            {
                auto const & p = entry["pricing"];
                if (p.contains("prompt"))
                {
                    meta.promptPricePerMillion = parsePricePerMillion(p["prompt"]);
                }
                if (p.contains("completion"))
                {
                    meta.completionPricePerMillion = parsePricePerMillion(p["completion"]);
                }
            }

            if (entry.contains("architecture") && entry["architecture"].is_object())
            {
                auto const & arch = entry["architecture"];
                if (arch.contains("input_modalities") && arch["input_modalities"].is_array())
                {
                    // The endpoint answered the modality question: even "no image" is now a fact.
                    meta.visionKnown = true;
                    for (auto const & mod : arch["input_modalities"])
                    {
                        if (mod.is_string() && mod.get<std::string>() == "image")
                        {
                            meta.supportsVision = true;
                            break;
                        }
                    }
                }
                std::string const modality = arch.value("modality", "");
                if (!modality.empty())
                {
                    meta.visionKnown = true;
                    if (modality.find("image") != std::string::npos)
                    {
                        meta.supportsVision = true;
                    }
                }
            }

            for (char const * key : {"supportsReasoningEffort", "supported_reasoning_efforts", "reasoning_efforts"})
            {
                if (!entry.contains(key) || !entry[key].is_array())
                {
                    continue;
                }
                for (auto const & eff : entry[key])
                {
                    if (!eff.is_string())
                    {
                        continue;
                    }
                    auto const effort = reasoningEffortFromString(eff.get<std::string>());
                    if (effort != ReasoningEffort::Auto)
                    {
                        meta.supportedReasoningEfforts.push_back(effort);
                    }
                }
                break;
            }

            bool const hasFreeSuffix =
              meta.id.size() >= 5 && meta.id.substr(meta.id.size() - 5) == ":free";
            bool const zeroPricing =
              (meta.promptPricePerMillion == 0.0 && meta.completionPricePerMillion == 0.0);
            meta.isFree = hasFreeSuffix || zeroPricing || localEndpoint;
            if (localEndpoint && meta.promptPricePerMillion < 0.0)
            {
                meta.promptPricePerMillion = 0.0;
                meta.completionPricePerMillion = 0.0;
            }
            return meta;
        }
    } // namespace

    namespace
    {
        bool buildModelsRequest(ProviderProfile const & profile,
                                std::string const & apiKey,
                                HttpRequest & outReq,
                                std::string & outBase,
                                std::string & outError)
        {
            outBase = trimTrailingSlash(profile.endpoint);
            if (outBase.empty())
            {
                outError = "Endpoint is empty";
                return false;
            }

            outReq.timeoutSeconds = 20;
            outReq.headers.emplace_back("Accept: application/json");

            if (profile.apiType == ApiType::Anthropic)
            {
                bool const local = isLocalEndpoint(outBase);
                if (apiKey.empty() && !local)
                {
                    outError = "API key is required to query Anthropic models";
                    return false;
                }
                // Endpoint may be the API root, ending in /v1, or directly the messages URL.
                if (outBase.size() >= 9 && outBase.substr(outBase.size() - 9) == "/messages")
                {
                    outBase = trimTrailingSlash(outBase.substr(0, outBase.size() - 9));
                }
                if (outBase.size() >= 3 && outBase.substr(outBase.size() - 3) == "/v1")
                {
                    outReq.url = outBase + "/models";
                }
                else
                {
                    outReq.url = outBase + "/v1/models";
                }
                if (!apiKey.empty())
                {
                    outReq.headers.emplace_back("x-api-key: " + apiKey);
                }
                outReq.headers.emplace_back("anthropic-version: 2023-06-01");
            }
            else
            {
                if (outBase.size() >= 7 && outBase.substr(outBase.size() - 7) == "/models")
                {
                    outReq.url = outBase;
                }
                else
                {
                    outReq.url = outBase + "/models";
                }
                if (!apiKey.empty())
                {
                    outReq.headers.emplace_back("Authorization: Bearer " + apiKey);
                }
                if (isOpenRouterEndpoint(outBase))
                {
                    outReq.headers.emplace_back("HTTP-Referer: https://github.com/3MFConsortium/gladius");
                    outReq.headers.emplace_back("X-Title: Gladius Design Agent");
                }
            }
            return true;
        }

        ModelDiscoveryResult parseModelsResponse(ProviderProfile const & profile,
                                                 std::string const & base,
                                                 std::string const & apiKey,
                                                 HttpResponse const & httpRes,
                                                 bool freeOnly,
                                                 std::size_t maxFreeModels)
        {
            ModelDiscoveryResult result;
            auto fail = [&](std::string text, ProviderError info) {
                result.error = std::move(text);
                result.errorInfo = std::move(info);
                return result;
            };
            bool const keyMissing = apiKey.empty();
            if (httpRes.cancelled)
            {
                return fail("Cancelled",
                            makeError(ProviderErrorKind::Cancelled, "The query was cancelled."));
            }
            if (!httpRes.error.empty())
            {
                return fail(httpRes.error,
                            classifyErrorText(httpRes.error, keyMissing, false, profile.name));
            }
            if (httpRes.statusCode < 200 || httpRes.statusCode >= 300)
            {
                std::string const raw = "HTTP " + std::to_string(httpRes.statusCode) + ": "
                                      + trimProviderBody(httpRes.body);
                return fail(raw,
                            classifyHttpError(
                              httpRes.statusCode, httpRes.body, keyMissing, profile.name));
            }

            auto parsed = nlohmann::json::parse(httpRes.body, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                return fail("Invalid JSON response from models endpoint",
                            makeError(ProviderErrorKind::MalformedResponse,
                                      "The model list came back unreadable.",
                                      "Check that the endpoint is the API root, ending in /v1."));
            }

            if (!parsed.contains("data") || !parsed["data"].is_array())
            {
                return fail("Response missing 'data' array",
                            makeError(ProviderErrorKind::MalformedResponse,
                                      "The endpoint answered without a model list.",
                                      "Check that the endpoint is the API root, ending in /v1."));
            }

            bool const localEndpoint = isLocalEndpoint(base);
            bool const filterFreeOnly =
              freeOnly || (isOpenRouterEndpoint(base) && apiKey.empty());
            for (auto const & entry : parsed["data"])
            {
                if (!entry.is_object())
                {
                    continue;
                }
                ModelMetadata meta = parseModelMetadata(entry, localEndpoint);
                if (meta.id.empty())
                {
                    continue;
                }
                if (filterFreeOnly && !meta.isFree)
                {
                    continue;
                }
                result.models.push_back(meta.id);
                result.metadata.push_back(std::move(meta));
                if (filterFreeOnly && result.models.size() >= maxFreeModels)
                {
                    break;
                }
            }

            result.success = true;
            return result;
        }
    } // namespace

    ModelDiscoveryResult ModelDiscovery::fetchModels(ProviderProfile const & profile,
                                                     std::string const & apiKey,
                                                     IHttpTransport & transport,
                                                     io::CancellationToken const & cancellation,
                                                     bool freeOnly,
                                                     std::size_t maxFreeModels)
    {
        HttpRequest req;
        std::string base;
        std::string err;
        if (!buildModelsRequest(profile, apiKey, req, base, err))
        {
            ModelDiscoveryResult result;
            result.error = std::move(err);
            result.errorInfo
              = classifyErrorText(result.error, apiKey.empty(), false, profile.name);
            return result;
        }
        HttpResponse const httpRes = transport.getJson(req, cancellation);
        return parseModelsResponse(profile, base, apiKey, httpRes, freeOnly, maxFreeModels);
    }

    coro::task<ModelDiscoveryResult> ModelDiscovery::fetchModelsAsync(
      ProviderProfile const & profile,
      std::string const & apiKey,
      IHttpTransport & transport,
      io::CancellationToken const & cancellation,
      bool freeOnly,
      std::size_t maxFreeModels)
    {
        HttpRequest req;
        std::string base;
        std::string err;
        if (!buildModelsRequest(profile, apiKey, req, base, err))
        {
            ModelDiscoveryResult result;
            result.error = std::move(err);
            result.errorInfo
              = classifyErrorText(result.error, apiKey.empty(), false, profile.name);
            co_return result;
        }
        HttpResponse const httpRes = co_await transport.getJsonAsync(req, cancellation);
        co_return parseModelsResponse(profile, base, apiKey, httpRes, freeOnly, maxFreeModels);
    }
} // namespace gladius::agent

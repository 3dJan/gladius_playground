#include "ModelDiscovery.h"

#include "ModelCapabilities.h"

#include <algorithm>
#include <limits>
#include <nlohmann/json.hpp>
#include <unordered_map>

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

        /// @brief Reads a string member, tolerating a missing or null-typed value
        std::string stringValue(nlohmann::json const & obj,
                                char const * key,
                                std::string fallback = {})
        {
            auto const it = obj.find(key);
            if (it == obj.end() || !it->is_string())
            {
                return fallback;
            }
            return it->get<std::string>();
        }

        /// @brief Reads an integer member, tolerating a missing or null-typed value
        int intValue(nlohmann::json const & obj, char const * key, int fallback = 0)
        {
            auto const it = obj.find(key);
            if (it == obj.end() || !it->is_number())
            {
                return fallback;
            }
            return static_cast<int>(it->get<double>());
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

        ModelMetadata parseModelMetadata(nlohmann::json const & entry,
                                         std::string const & endpoint,
                                         bool localEndpoint)
        {
            ModelMetadata meta;
            meta.id = stringValue(entry, "id");
            meta.name = stringValue(entry, "name", stringValue(entry, "display_name", meta.id));
            meta.contextLength = intValue(entry, "context_length");
            if (meta.contextLength <= 0)
            {
                meta.contextLength = intValue(entry, "max_context_length");
            }
            if (meta.contextLength <= 0)
            {
                meta.contextLength = intValue(entry, "max_input_tokens");
            }
            // The completion ceiling is model metadata too: a manually configured output
            // budget above it is rejected by the endpoint.
            meta.maxOutputTokens = intValue(entry, "max_output_tokens");
            if (meta.maxOutputTokens <= 0)
            {
                meta.maxOutputTokens = intValue(entry, "max_completion_tokens");
            }
            if (meta.maxOutputTokens <= 0)
            {
                meta.maxOutputTokens = intValue(entry, "max_tokens");
            }
            if (meta.maxOutputTokens <= 0 && entry.contains("top_provider") &&
                entry["top_provider"].is_object())
            {
                // OpenRouter's shape: the serving provider's limits live under top_provider
                meta.maxOutputTokens = intValue(entry["top_provider"], "max_completion_tokens");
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
                std::string const modality = stringValue(arch, "modality");
                if (!modality.empty())
                {
                    meta.visionKnown = true;
                    if (modality.find("image") != std::string::npos)
                    {
                        meta.supportsVision = true;
                    }
                }
            }

            if (!meta.visionKnown)
            {
                if (auto const known = knownVisionCapability(endpoint, meta.id);
                    known.has_value())
                {
                    meta.supportsVision = *known;
                    meta.visionKnown = true;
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
        std::string trimModelsPath(std::string endpoint)
        {
            endpoint = trimTrailingSlash(std::move(endpoint));
            for (char const * suffix : {"/chat/completions", "/messages", "/models"})
            {
                std::size_t const suffixLength = std::char_traits<char>::length(suffix);
                if (endpoint.size() >= suffixLength &&
                    endpoint.compare(endpoint.size() - suffixLength, suffixLength, suffix) == 0)
                {
                    endpoint.erase(endpoint.size() - suffixLength);
                    break;
                }
            }
            return trimTrailingSlash(std::move(endpoint));
        }

        bool buildModelsRequest(ProviderProfile const & profile,
                                ApiType apiType,
                                bool allowMissingCredential,
                                std::string const & apiKey,
                                HttpRequest & outReq,
                                std::string & outBase,
                                std::string & outError)
        {
            outBase = trimModelsPath(profile.endpoint);
            if (outBase.empty())
            {
                outError = "Endpoint is empty";
                return false;
            }

            outReq.timeoutSeconds = 20;
            outReq.headers.emplace_back("Accept: application/json");

            if (apiType == ApiType::Anthropic)
            {
                bool const local = isLocalEndpoint(outBase);
                if (apiKey.empty() && !local && !allowMissingCredential)
                {
                    outError = "API key is required to query Anthropic models";
                    return false;
                }
                if (outBase.size() >= 3 && outBase.substr(outBase.size() - 3) == "/v1")
                {
                    outReq.url = outBase + "/models";
                }
                else
                {
                    outReq.url = outBase + "/v1/models";
                }
                // Anthropic pages the model list (20 by default); ask for the maximum page.
                outReq.url += "?limit=1000";
                if (!apiKey.empty())
                {
                    outReq.headers.emplace_back("x-api-key: " + apiKey);
                }
                outReq.headers.emplace_back("anthropic-version: 2023-06-01");
            }
            else
            {
                outReq.url = outBase + "/models";
                if (!apiKey.empty())
                {
                    outReq.headers.emplace_back("Authorization: Bearer " + apiKey);
                }
            }
            if (isOpenRouterEndpoint(outBase))
            {
                outReq.headers.emplace_back("HTTP-Referer: https://github.com/3MFConsortium/gladius");
                outReq.headers.emplace_back("X-Title: Gladius Design Agent");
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
                ModelMetadata meta = parseModelMetadata(entry, base, localEndpoint);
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

        [[nodiscard]] std::string normalizeModelId(std::string modelId)
        {
            constexpr char const * kAnthropicPrefix = "anthropic/";
            constexpr char const * kOneMillionContextSuffix = "[1m]";
            constexpr std::size_t kAnthropicPrefixLength = 10;
            constexpr std::size_t kOneMillionContextSuffixLength = 4;
            if (modelId.compare(0, kAnthropicPrefixLength, kAnthropicPrefix) == 0)
            {
                modelId.erase(0, kAnthropicPrefixLength);
            }
            if (modelId.size() >= kOneMillionContextSuffixLength &&
                modelId.compare(modelId.size() - kOneMillionContextSuffixLength,
                                kOneMillionContextSuffixLength,
                                kOneMillionContextSuffix) == 0)
            {
                modelId.erase(modelId.size() - kOneMillionContextSuffixLength);
            }
            return modelId;
        }

        [[nodiscard]] bool hasUnknownVision(std::vector<ModelMetadata> const & metadata)
        {
            return std::any_of(metadata.begin(), metadata.end(), [](ModelMetadata const & model) {
                return !model.visionKnown;
            });
        }

        void mergeVisionCapabilities(ModelDiscoveryResult & primary,
                                     ModelDiscoveryResult const & alternate)
        {
            std::unordered_map<std::string, bool> capabilities;
            for (auto const & model : alternate.metadata)
            {
                if (model.visionKnown)
                {
                    capabilities.emplace(normalizeModelId(model.id), model.supportsVision);
                }
            }

            for (auto & model : primary.metadata)
            {
                if (model.visionKnown)
                {
                    continue;
                }
                auto const it = capabilities.find(normalizeModelId(model.id));
                if (it != capabilities.end())
                {
                    model.supportsVision = it->second;
                    model.visionKnown = true;
                }
            }
        }

        void setVisionCapabilityWarning(ModelDiscoveryResult & result, std::string reason = {})
        {
            std::size_t const unknownCount = static_cast<std::size_t>(std::count_if(
              result.metadata.begin(), result.metadata.end(), [](ModelMetadata const & model) {
                  return !model.visionKnown;
              }));
            if (unknownCount == 0)
            {
                return;
            }

            result.visionCapabilityWarning = std::move(reason);
            if (!result.visionCapabilityWarning.empty())
            {
                result.visionCapabilityWarning += "; ";
            }
            result.visionCapabilityWarning +=
              "vision remains unknown for " + std::to_string(unknownCount)
              + (unknownCount == 1 ? " model; image inputs are disabled until enabled manually"
                                   : " models; image inputs are disabled until enabled manually");
        }

        void applyVisionCapabilityFallback(ProviderProfile const & profile,
                                           ApiType primaryApiType,
                                           std::string const & apiKey,
                                           IHttpTransport & transport,
                                           io::CancellationToken const & cancellation,
                                           ModelDiscoveryResult & primary)
        {
            if (!primary.success || !hasUnknownVision(primary.metadata))
            {
                return;
            }

            ApiType const alternateApiType = primaryApiType == ApiType::Anthropic
                                               ? ApiType::OpenAiCompatible
                                               : ApiType::Anthropic;
            HttpRequest alternateRequest;
            std::string alternateBase;
            std::string requestError;
            if (!buildModelsRequest(profile,
                                    alternateApiType,
                                    /*allowMissingCredential=*/true,
                                    apiKey,
                                    alternateRequest,
                                    alternateBase,
                                    requestError))
            {
                setVisionCapabilityWarning(
                  primary, "Alternate model-list protocol unavailable: " + requestError);
                return;
            }

            HttpResponse const response = transport.getJson(alternateRequest, cancellation);
            ModelDiscoveryResult const alternate =
              parseModelsResponse(profile,
                                  alternateBase,
                                  apiKey,
                                  response,
                                  /*freeOnly=*/false,
                                  std::numeric_limits<std::size_t>::max());
            if (!alternate.success)
            {
                setVisionCapabilityWarning(
                  primary, "Alternate model-list protocol failed: " + alternate.error);
                return;
            }

            mergeVisionCapabilities(primary, alternate);
            setVisionCapabilityWarning(primary);
        }

        coro::task<void> applyVisionCapabilityFallbackAsync(
          ProviderProfile const & profile,
          ApiType primaryApiType,
          std::string const & apiKey,
          IHttpTransport & transport,
          io::CancellationToken const & cancellation,
          ModelDiscoveryResult & primary)
        {
            if (!primary.success || !hasUnknownVision(primary.metadata))
            {
                co_return;
            }

            ApiType const alternateApiType = primaryApiType == ApiType::Anthropic
                                               ? ApiType::OpenAiCompatible
                                               : ApiType::Anthropic;
            HttpRequest alternateRequest;
            std::string alternateBase;
            std::string requestError;
            if (!buildModelsRequest(profile,
                                    alternateApiType,
                                    /*allowMissingCredential=*/true,
                                    apiKey,
                                    alternateRequest,
                                    alternateBase,
                                    requestError))
            {
                setVisionCapabilityWarning(
                  primary, "Alternate model-list protocol unavailable: " + requestError);
                co_return;
            }

            HttpResponse const response =
              co_await transport.getJsonAsync(alternateRequest, cancellation);
            ModelDiscoveryResult const alternate =
              parseModelsResponse(profile,
                                  alternateBase,
                                  apiKey,
                                  response,
                                  /*freeOnly=*/false,
                                  std::numeric_limits<std::size_t>::max());
            if (!alternate.success)
            {
                setVisionCapabilityWarning(
                  primary, "Alternate model-list protocol failed: " + alternate.error);
                co_return;
            }

            mergeVisionCapabilities(primary, alternate);
            setVisionCapabilityWarning(primary);
            co_return;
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
        if (!buildModelsRequest(profile,
                                profile.apiType,
                                /*allowMissingCredential=*/false,
                                apiKey,
                                req,
                                base,
                                err))
        {
            ModelDiscoveryResult result;
            result.error = std::move(err);
            result.errorInfo
              = classifyErrorText(result.error, apiKey.empty(), false, profile.name);
            return result;
        }
        HttpResponse const httpRes = transport.getJson(req, cancellation);
        ModelDiscoveryResult result =
          parseModelsResponse(profile, base, apiKey, httpRes, freeOnly, maxFreeModels);
        applyVisionCapabilityFallback(profile, profile.apiType, apiKey, transport, cancellation, result);
        return result;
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
        if (!buildModelsRequest(profile,
                                profile.apiType,
                                /*allowMissingCredential=*/false,
                                apiKey,
                                req,
                                base,
                                err))
        {
            ModelDiscoveryResult result;
            result.error = std::move(err);
            result.errorInfo
              = classifyErrorText(result.error, apiKey.empty(), false, profile.name);
            co_return result;
        }
        HttpResponse const httpRes = co_await transport.getJsonAsync(req, cancellation);
        ModelDiscoveryResult result =
          parseModelsResponse(profile, base, apiKey, httpRes, freeOnly, maxFreeModels);
        co_await applyVisionCapabilityFallbackAsync(
          profile, profile.apiType, apiKey, transport, cancellation, result);
        co_return result;
    }
} // namespace gladius::agent

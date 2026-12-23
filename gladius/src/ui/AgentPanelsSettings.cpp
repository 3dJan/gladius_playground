#include "AgentPanels.h"
#include "../design/ManufacturingValidator.h"

#include "AgentRequestTuning.h"
#include "ClipboardImageHelper.h"
#include "WebCredentialDialog.h"
#include "AgentDemoState.h"
#include "OrbitalCamera.h"
#include "SignalColors.h"
#include "../ConfigManager.h"
#include "../Document.h"
#include "../compute/ViewportFraming.h"
#include "../ExpressionParser.h"
#include "../ExpressionToGraphConverter.h"
#include "../ProgramSnippetApplier.h"
#include "../agent/VisionJudge.h"
#include "../agent/providers/AnthropicProvider.h"
#include "../agent/providers/FallbackProvider.h"
#include "../agent/providers/OpenAiProvider.h"
#include "../agent/trace/AgentTrace.h"
#include "../agent/trace/AgentTraceProfile.h"
#include "../design/Renderability.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "../compute/ComputeCore.h"
#endif

#ifndef __EMSCRIPTEN__
#include <sago/platform_folders.h>
#endif

#include <IconsFontAwesome5.h>
#include <imgui.h>
#include <lodepng.h>
#include <tinyfiledialogs/tinyfiledialogs.h>
#if defined(GLADIUS_UI_BACKEND_OPENGL)
#include <glad/glad.h>
#endif
#if defined(GLADIUS_UI_BACKEND_WEBGPU)
#include "../compute/ApplicationComputeRuntime.h"
#include "../webgpu/WebGPUComputeContext.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>


namespace gladius::ui
{
    namespace
    {
        constexpr int kDefaultWallTimeMinutes = 0;
        constexpr int kDefaultMaxModelTurns = 0;

        std::chrono::milliseconds wallTimeFromMinutes(int minutes)
        {
            return std::chrono::milliseconds(std::max(0, minutes) * 60000);
        }

        int minutesFromWallTime(std::chrono::milliseconds const duration)
        {
            return static_cast<int>(duration.count() / 60000);
        }
    } // namespace

    void AgentPanels::loadSettings()
    {
        if (m_configManager == nullptr)
        {
            return;
        }
        m_visible = m_configManager->getValue<bool>("Agent", "panelVisible", true);
        m_providerIndex = m_configManager->getValue<int>("Agent", "providerIndex", 0);
        int const autonomyInt = std::clamp(
          m_configManager->getValue<int>("Agent", "autonomy",
                                         static_cast<int>(agent::defaultAutonomyLevel)),
          0,
          2);
        m_policy.setAutonomy(static_cast<agent::AutonomyLevel>(autonomyInt));
        m_useHierarchicalSession =
          m_configManager->getValue<bool>("Agent", "hierarchicalSession", true);
        m_useContinuousDevelop =
          m_configManager->getValue<bool>("Agent", "continuousDevelopSession", true);
        m_useDesignPlan =
          m_configManager->getValue<bool>("Agent", "designPlanSession", true);
        m_simpleRequestFastPath =
          m_configManager->getValue<bool>("Agent", "simpleRequestFastPath", true);
        std::string const ep =
          m_configManager->getValue<std::string>("Agent", "endpoint", "");
        std::string const mdl = m_configManager->getValue<std::string>("Agent", "model", "");
        std::snprintf(m_endpointBuf, sizeof(m_endpointBuf), "%s", ep.c_str());
        std::snprintf(m_modelBuf, sizeof(m_modelBuf), "%s", mdl.c_str());

        auto privacy = m_policy.privacy();
        privacy.allowConversationText =
          m_configManager->getValue<bool>("AgentPrivacy", "allowConversationText", true);
        privacy.allowModelMetadata =
          m_configManager->getValue<bool>("AgentPrivacy", "allowModelMetadata", true);
        privacy.allowValidationResults =
          m_configManager->getValue<bool>("AgentPrivacy", "allowValidationResults", true);
        privacy.allowViewportImages =
          m_configManager->getValue<bool>("AgentPrivacy", "allowViewportImages", true);
        privacy.allowReferenceImages =
          m_configManager->getValue<bool>("AgentPrivacy", "allowReferenceImages", true);
        privacy.allowRawGeometry =
          m_configManager->getValue<bool>("AgentPrivacy", "allowRawGeometry", false);
        m_policy.setPrivacy(privacy);
        m_remotePrivacyAcknowledged =
          m_configManager->getValue<bool>("AgentPrivacy", "remoteAcknowledged", false);
        m_remotePrivacyWarnedEndpoint =
          m_configManager->getValue<std::string>("AgentPrivacy", "remoteWarnedEndpoint", "");

        m_limits.maxWallTime =
          wallTimeFromMinutes(m_configManager->getValue<int>(
            "Agent", "maxWallTimeMinutes", kDefaultWallTimeMinutes));
        m_limits.maxModelTurns =
          std::max(0, m_configManager->getValue<int>("Agent", "maxModelTurns", kDefaultMaxModelTurns));
        m_limits.maxToolCalls =
          std::max(0, m_configManager->getValue<int>("Agent", "maxToolCalls", 0));
        m_limits.maxViewportReviews =
          static_cast<std::size_t>(std::max(0,
            m_configManager->getValue<int>("Agent", "maxViewportReviews", 0)));
        m_maxVisualReviews =
          static_cast<std::size_t>(std::max(0,
            m_configManager->getValue<int>("Agent", "maxVisualReviews", 0)));

        m_contextWindowTokens = std::max(0,
          m_configManager->getValue<int>("Agent", "contextWindowTokens", 0));
        m_maxOutputTokens = std::max(1,
          m_configManager->getValue<int>("Agent", "maxOutputTokens", kDefaultMaxOutputTokens));
        m_thinkingTokens =
          m_configManager->getValue<int>("Agent", "thinkingTokens", kDefaultThinkingTokens);
        m_requestTimeoutSeconds = std::max(1,
          m_configManager->getValue<int>(
            "Agent", "requestTimeoutSeconds", kDefaultRequestTimeoutSeconds));
        m_retryAttempts = std::clamp(
          m_configManager->getValue<int>("Agent", "retryAttempts", kDefaultRetryAttempts), 1, 10);
        m_retryDelaySeconds = std::clamp(
          m_configManager->getValue<int>(
            "Agent", "retryDelaySeconds", kDefaultRetryDelaySeconds),
          0,
          120);
        m_emptyAnswerRetries = std::clamp(
          m_configManager->getValue<int>(
            "Agent", "emptyAnswerRetries", kDefaultEmptyAnswerRetries),
          0,
          10);
        m_cacheBreakpointMode = m_configManager->getValue<std::string>("Agent", "cacheBreakpoints", "auto");
        m_primaryReasoningEffort = agent::reasoningEffortFromString(m_configManager->getValue<std::string>(
          "Agent", "primaryReasoningEffort", agent::toString(kDefaultPrimaryReasoningEffort)));
        m_orchestratorReasoningEffort = agent::reasoningEffortFromString(m_configManager->getValue<std::string>(
          "Agent", "orchestratorReasoningEffort", agent::toString(kDefaultOrchestratorReasoningEffort)));

        // The legacy single-provider key stays in the credential store; it is only ever read
        // when a run falls back to the legacy config.
        std::string const legacyKey = legacyCredential();

        m_imageProviderConfig.apiType = static_cast<agent::ImageApiType>(std::clamp(
          m_configManager->getValue<int>("AgentImageProvider", "apiType", 0), 0, 2));
        m_imageProviderConfig.endpoint =
          m_configManager->getValue<std::string>("AgentImageProvider", "endpoint", "");
        m_imageProviderConfig.model =
          m_configManager->getValue<std::string>("AgentImageProvider", "model", "");
        m_imageProviderConfig.defaultSize =
          m_configManager->getValue<std::string>("AgentImageProvider", "defaultSize", "1024x1024");
        if (auto imgKey = m_credentialStore->loadSecret(agent::kCredentialService, "image_provider"))
        {
            m_imageProviderConfig.apiKey = *imgKey;
        }

        // Load multi-provider profiles (or seed defaults from legacy config)
        m_providerProfiles.clear();
        auto const profilesStr =
          m_configManager->getValue<std::string>("Agent", "providerProfiles", "");
        if (!profilesStr.empty())
        {
            auto parsed = nlohmann::json::parse(profilesStr, nullptr, false);
            if (parsed.is_array())
            {
                for (auto const & pj : parsed)
                {
                    auto prof = agent::ProviderProfile::fromJson(pj);
                    if (!prof.id.empty())
                    {
                        // The key is looked up on demand; it is never copied into the profile.
                        if (m_credentialStore->loadSecret(agent::kCredentialService,
                                                          "profile_" + prof.id))
                        {
                            m_profilesWithCredential.insert(prof.id);
                        }
                        m_providerProfiles.push_back(std::move(prof));
                    }
                }
            }
        }
        if (!m_providerProfiles.empty()
            && !m_configManager->getValue<bool>("Agent", "legacySeedModelsCleaned", false))
        {
            static constexpr char const * kLegacySeedModels[] = {
              "gpt-4.1",
              "o3-mini",
              "claude-sonnet-4-20250514",
              "claude-3-7-sonnet-latest",
              "anthropic/claude-sonnet-4",
              "openai/gpt-4o",
              "google/gemini-2.5-pro"};
            for (auto & prof : m_providerProfiles)
            {
                if (prof.id == "openai_default" || prof.id == "anthropic_default"
                    || prof.id == "openrouter_default")
                {
                    prof.models.erase(
                      std::remove_if(prof.models.begin(),
                                     prof.models.end(),
                                     [](std::string const & m) {
                                         for (auto const * legacy : kLegacySeedModels)
                                         {
                                             if (m == legacy)
                                             {
                                                 return true;
                                             }
                                         }
                                         return false;
                                     }),
                      prof.models.end());
                }
            }
            m_configManager->setValue<bool>("Agent", "legacySeedModelsCleaned", true);
            saveSettings();
        }
        if (m_providerProfiles.empty())
        {
            if (!ep.empty() || !mdl.empty() || !legacyKey.empty())
            {
                std::string const migratedName =
                  agent::isLocalEndpoint(ep)
                    ? "Local"
                    : (agent::isOpenRouterEndpoint(ep) ? "OpenRouter"
                                                       : ((m_providerIndex == 1) ? "Anthropic"
                                                                                 : "Custom Provider"));
                std::vector<std::string> migratedModels;
                if (!mdl.empty())
                {
                    migratedModels.push_back(mdl);
                }
                m_providerProfiles.push_back(agent::ProviderProfile{
                  "migrated_default",
                  migratedName,
                  (m_providerIndex == 1) ? agent::ApiType::Anthropic
                                         : agent::ApiType::OpenAiCompatible,
                  ep,
                  std::move(migratedModels)});
                if (!legacyKey.empty())
                {
                    // The migrated profile keeps the legacy credential under its own account name.
                    setProfileCredential("migrated_default", legacyKey);
                }
            }
            // No provider is seeded by default: every provider needs an API key anyway, so an empty
            // list is an honest state. The composer offers "Configure providers" to fill it.
        }

        auto const primStr = m_configManager->getValue<std::string>("Agent", "primarySelection", "");
        if (!primStr.empty())
        {
            auto pj = nlohmann::json::parse(primStr, nullptr, false);
            if (pj.is_object())
            {
                m_primarySelection = agent::ModelSelection::fromJson(pj);
            }
        }
        // A saved selection can name a model that no longer exists in its profile, and is dropped
        // here so it neither shows as selected nor gets called. It may still name a model that is
        // configured but unusable right now (missing key), which is kept: it becomes selectable as
        // soon as the credential is added.
        auto const isStaleSelection = [this](agent::ModelSelection const & sel) {
            if (sel.profileId.empty() || sel.model.empty())
            {
                return true;
            }
            auto const pit = std::find_if(m_providerProfiles.begin(),
                                          m_providerProfiles.end(),
                                          [&](agent::ProviderProfile const & p) {
                                              return p.id == sel.profileId;
                                          });
            return pit == m_providerProfiles.end() || !pit->hasModel(sel.model);
        };
        if (isStaleSelection(m_primarySelection))
        {
            m_primarySelection = {};
        }
        bool hasAnyAvailableModel = false;
        for (auto const & p : m_providerProfiles)
        {
            for (auto const & m : p.models)
            {
                if (isModelUsable(p, m))
                {
                    hasAnyAvailableModel = true;
                    if (m_primarySelection.profileId.empty())
                    {
                        m_primarySelection = agent::ModelSelection{p.id, m};
                    }
                    break;
                }
            }
            if (hasAnyAvailableModel && !m_primarySelection.profileId.empty())
            {
                break;
            }
        }

        m_orchestratorSelection = {};
        auto const orchStr =
          m_configManager->getValue<std::string>("Agent", "orchestratorSelection", "");
        if (!orchStr.empty())
        {
            auto oj = nlohmann::json::parse(orchStr, nullptr, false);
            if (oj.is_object())
            {
                m_orchestratorSelection = agent::ModelSelection::fromJson(oj);
            }
        }
        if (isStaleSelection(m_orchestratorSelection))
        {
            m_orchestratorSelection = {};
        }

        m_fallbackSelections.clear();
        auto const fbStr = m_configManager->getValue<std::string>("Agent", "fallbackSelections", "");
        if (!fbStr.empty())
        {
            auto fj = nlohmann::json::parse(fbStr, nullptr, false);
            if (fj.is_array())
            {
                for (auto const & item : fj)
                {
                    auto sel = agent::ModelSelection::fromJson(item);
                    if (!isStaleSelection(sel)
                        && std::find(m_fallbackSelections.begin(),
                                     m_fallbackSelections.end(),
                                     sel) == m_fallbackSelections.end())
                    {
                        m_fallbackSelections.push_back(std::move(sel));
                    }
                }
            }
        }

        // Profile names are how the user tells providers apart, and they double as ImGui ids.
        // Older settings may contain duplicates (the wizard used to append a profile on every
        // visit), so keep the first occurrence and suffix the rest. Run at the end so the save
        // below persists the selections loaded above instead of their defaults.
        bool namesChanged = false;
        std::vector<std::string> usedProfileNames;
        usedProfileNames.reserve(m_providerProfiles.size());
        for (auto & prof : m_providerProfiles)
        {
            std::string const uniqueName = agent::makeUniqueName(usedProfileNames, prof.name);
            usedProfileNames.push_back(uniqueName);
            if (uniqueName != prof.name)
            {
                prof.name = uniqueName;
                namesChanged = true;
            }
        }
        if (namesChanged)
        {
            saveSettings();
        }
    }

    void AgentPanels::saveSettings()
    {
        if (m_configManager != nullptr)
        {
            m_configManager->setValue<int>("Agent", "providerIndex", m_providerIndex);
            m_configManager->setValue<int>(
              "Agent", "autonomy", static_cast<int>(m_policy.autonomy()));
            m_configManager->setValue<bool>(
              "Agent", "hierarchicalSession", m_useHierarchicalSession);
            m_configManager->setValue<bool>(
              "Agent", "continuousDevelopSession", m_useContinuousDevelop);
            m_configManager->setValue<bool>(
              "Agent", "designPlanSession", m_useDesignPlan);
            m_configManager->setValue<bool>(
              "Agent", "simpleRequestFastPath", m_simpleRequestFastPath);
            m_configManager->setValue<std::string>("Agent", "endpoint", m_endpointBuf);
            m_configManager->setValue<std::string>("Agent", "model", m_modelBuf);
            m_configManager->setValue<int>(
              "Agent", "maxWallTimeMinutes", minutesFromWallTime(m_limits.maxWallTime));
            m_configManager->setValue<int>("Agent", "maxModelTurns", m_limits.maxModelTurns);
            m_configManager->setValue<int>(
              "Agent", "maxToolCalls", static_cast<int>(m_limits.maxToolCalls));
            m_configManager->setValue<int>(
              "Agent", "maxViewportReviews", static_cast<int>(m_limits.maxViewportReviews));
            m_configManager->setValue<int>(
              "Agent", "maxVisualReviews", static_cast<int>(m_maxVisualReviews));
            m_configManager->setValue<int>("Agent", "contextWindowTokens", m_contextWindowTokens);
            m_configManager->setValue<int>("Agent", "maxOutputTokens", m_maxOutputTokens);
            m_configManager->setValue<int>("Agent", "thinkingTokens", m_thinkingTokens);
            m_configManager->setValue<int>(
              "Agent", "requestTimeoutSeconds", m_requestTimeoutSeconds);
            m_configManager->setValue<std::string>(
              "Agent", "cacheBreakpoints", m_cacheBreakpointMode);
            auto privacyNow = m_policy.privacy();
            m_configManager->setValue<bool>("AgentPrivacy", "allowConversationText", privacyNow.allowConversationText);
            m_configManager->setValue<bool>("AgentPrivacy", "allowModelMetadata", privacyNow.allowModelMetadata);
            m_configManager->setValue<bool>("AgentPrivacy", "allowValidationResults", privacyNow.allowValidationResults);
            m_configManager->setValue<bool>("AgentPrivacy", "allowViewportImages", privacyNow.allowViewportImages);
            m_configManager->setValue<bool>("AgentPrivacy", "allowReferenceImages", privacyNow.allowReferenceImages);
            m_configManager->setValue<bool>("AgentPrivacy", "allowRawGeometry", privacyNow.allowRawGeometry);
            m_configManager->setValue<bool>("AgentPrivacy", "remoteAcknowledged", m_remotePrivacyAcknowledged);
            m_configManager->setValue<std::string>("AgentPrivacy", "remoteWarnedEndpoint", m_remotePrivacyWarnedEndpoint);
            m_configManager->setValue<std::string>(
              "Agent", "primaryReasoningEffort", agent::toString(m_primaryReasoningEffort));
            m_configManager->setValue<std::string>(
              "Agent", "orchestratorReasoningEffort", agent::toString(m_orchestratorReasoningEffort));

            // ProviderProfile::toJson never carries a key. Credentials live only in the credential
            // store: the OS keychain on desktop, WASM memory for the browser session.
            nlohmann::json profilesArr = nlohmann::json::array();
            for (auto const & prof : m_providerProfiles)
            {
                profilesArr.push_back(prof.toJson());
            }
            std::vector<std::string> orphaned;
            for (auto const & profileId : m_profilesWithCredential)
            {
                // The setup wizard reserves its profile id before the profile exists, so a key can
                // already be configured for it.
                bool const stillExists = profileId == m_wizardDraftProfileId
                  || std::any_of(m_providerProfiles.begin(),
                                 m_providerProfiles.end(),
                                 [&](agent::ProviderProfile const & p) {
                                     return p.id == profileId;
                                 });
                if (!stillExists)
                {
                    orphaned.push_back(profileId);
                }
            }
            for (auto const & profileId : orphaned)
            {
                (void) m_credentialStore->deleteSecret(agent::kCredentialService,
                                                       "profile_" + profileId);
                m_profilesWithCredential.erase(profileId);
            }
            m_configManager->setValue<std::string>(
              "Agent", "providerProfiles", profilesArr.dump());
            m_configManager->setValue<std::string>(
              "Agent", "primarySelection", m_primarySelection.toJson().dump());
            m_configManager->setValue<std::string>(
              "Agent", "orchestratorSelection", m_orchestratorSelection.toJson().dump());
            nlohmann::json fbArr = nlohmann::json::array();
            for (auto const & fb : m_fallbackSelections)
            {
                fbArr.push_back(fb.toJson());
            }
            m_configManager->setValue<std::string>("Agent", "fallbackSelections", fbArr.dump());

            auto const & privacy = m_policy.privacy();
            m_configManager->setValue<bool>("AgentPrivacy", "allowConversationText", privacy.allowConversationText);
            m_configManager->setValue<bool>("AgentPrivacy", "allowModelMetadata", privacy.allowModelMetadata);
            m_configManager->setValue<bool>("AgentPrivacy", "allowValidationResults", privacy.allowValidationResults);
            m_configManager->setValue<bool>("AgentPrivacy", "allowViewportImages", privacy.allowViewportImages);
            m_configManager->setValue<bool>("AgentPrivacy", "allowReferenceImages", privacy.allowReferenceImages);
            m_configManager->setValue<bool>("AgentPrivacy", "allowRawGeometry", privacy.allowRawGeometry);

            m_configManager->setValue<int>(
              "AgentImageProvider", "apiType", static_cast<int>(m_imageProviderConfig.apiType));
            m_configManager->setValue<std::string>(
              "AgentImageProvider", "endpoint", m_imageProviderConfig.endpoint);
            m_configManager->setValue<std::string>(
              "AgentImageProvider", "model", m_imageProviderConfig.model);
            m_configManager->setValue<std::string>(
              "AgentImageProvider", "defaultSize", m_imageProviderConfig.defaultSize);
            if (!m_imageProviderConfig.apiKey.empty())
            {
                (void) m_credentialStore->storeSecret(
                  agent::kCredentialService, "image_provider", m_imageProviderConfig.apiKey);
            }
            else
            {
                (void) m_credentialStore->deleteSecret(agent::kCredentialService,
                                                        "image_provider");
            }

            m_configManager->save();
        }
    }

    void AgentPanels::startModelFetch(std::string const & profileId,
                                    bool freeOnly,
                                    bool autoAddToProfile)
    {
        if (m_modelFetchRunning.load())
        {
            return;
        }
        auto pit = std::find_if(m_providerProfiles.begin(),
                                m_providerProfiles.end(),
                                [&](agent::ProviderProfile const & p) { return p.id == profileId; });
        if (pit == m_providerProfiles.end())
        {
            return;
        }
#ifndef __EMSCRIPTEN__
        if (m_modelFetchThread.joinable())
        {
            m_modelFetchThread.join();
        }
#else
        m_webModelFetchTask.reset();
#endif
        agent::ProviderProfile profileCopy = *pit;
        // Resolved on the UI thread: the fetch never reads a settings object for the key.
        std::string apiKey = profileCredential(profileCopy.id);
        m_modelFetchStatus = "Fetching models for " + profileCopy.name + "...";
        m_modelFetchRunning.store(true);
#ifdef __EMSCRIPTEN__
        m_webModelFetchTask = runModelFetchWeb(
          std::move(profileCopy), std::move(apiKey), freeOnly, autoAddToProfile);
        m_webModelFetchTask->resume();
#else
        m_modelFetchThread = std::thread([this,
                                          profileCopy = std::move(profileCopy),
                                          apiKey = std::move(apiKey),
                                          freeOnly,
                                          autoAddToProfile]() {
            agent::CurlHttpTransport transport;
            io::CancellationToken cancel;
            auto res = agent::ModelDiscovery::fetchModels(
              profileCopy, apiKey, transport, cancel, freeOnly);
            {
                std::lock_guard<std::mutex> lock(m_modelFetchMutex);
                m_modelFetchProfileId = profileCopy.id;
                m_modelFetchAutoAdd = autoAddToProfile;
                m_modelFetchResult = std::move(res);
                m_modelFetchPendingApply = true;
            }
            m_modelFetchRunning.store(false);
        });
#endif
    }

#ifdef __EMSCRIPTEN__
    coro::task<void> AgentPanels::runModelFetchWeb(agent::ProviderProfile profileCopy,
                                                   std::string apiKey,
                                                   bool freeOnly,
                                                   bool autoAddToProfile)
    {
        agent::CurlHttpTransport transport;
        io::CancellationToken cancel;
        auto res = co_await agent::ModelDiscovery::fetchModelsAsync(
          profileCopy, apiKey, transport, cancel, freeOnly);
        {
            std::lock_guard<std::mutex> lock(m_modelFetchMutex);
            m_modelFetchProfileId = profileCopy.id;
            m_modelFetchAutoAdd = autoAddToProfile;
            m_modelFetchResult = std::move(res);
            m_modelFetchPendingApply = true;
        }
        m_modelFetchRunning.store(false);
        co_return;
    }
#endif

    void AgentPanels::pollModelFetch()
    {
#ifdef __EMSCRIPTEN__
        if (m_webModelFetchTask && m_webModelFetchTask->is_ready())
        {
            m_webModelFetchTask.reset();
        }
#endif
        bool apply = false;
        bool autoAdd = false;
        std::string targetId;
        agent::ModelDiscoveryResult res;
        {
            std::lock_guard<std::mutex> lock(m_modelFetchMutex);
            if (m_modelFetchPendingApply)
            {
                apply = true;
                autoAdd = m_modelFetchAutoAdd;
                targetId = m_modelFetchProfileId;
                res = std::move(m_modelFetchResult);
                m_modelFetchPendingApply = false;
            }
        }
        if (!apply)
        {
            return;
        }
        if (res.success)
        {
            auto pit = std::find_if(m_providerProfiles.begin(),
                                    m_providerProfiles.end(),
                                    [&](agent::ProviderProfile const & p) { return p.id == targetId; });
            if (pit != m_providerProfiles.end())
            {
                for (auto const & meta : res.metadata)
                {
                    auto const existing = pit->modelMetadata.find(meta.id);
                    if (existing == pit->modelMetadata.end())
                    {
                        pit->modelMetadata.emplace(meta.id, meta);
                    }
                    else
                    {
                        existing->second =
                          agent::mergeDiscoveredModelMetadata(existing->second, meta);
                    }
                }
                m_queriedModelsProfileId = targetId;
                m_queriedModels = res.metadata;

                if (autoAdd)
                {
                    for (auto const & m : res.models)
                    {
                        if (std::find(pit->models.begin(), pit->models.end(), m) == pit->models.end())
                        {
                            pit->models.push_back(m);
                        }
                    }
                    if (m_primarySelection.profileId.empty() && !pit->models.empty())
                    {
                        for (auto const & m : pit->models)
                        {
                            if (isModelUsable(*pit, m))
                            {
                                m_primarySelection = agent::ModelSelection{pit->id, m};
                                break;
                            }
                        }
                    }
                }
                applyModelContextLimit();
                saveSettings();
                m_modelFetchStatus = "Queried " + std::to_string(res.metadata.size())
                                     + " models for " + pit->name
                                     + (autoAdd ? " (added)" : " (select below to add)");
                if (!res.visionCapabilityWarning.empty())
                {
                    m_modelFetchStatus += "; " + res.visionCapabilityWarning;
                }
            }
        }
        else
        {
            m_modelFetchStatus = "Model fetch failed: " + res.error;
        }
    }


} // namespace gladius::ui

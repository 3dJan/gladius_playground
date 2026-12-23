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
    void AgentPanels::renderProviderSettingsPanel()
    {
        // First open: fit the dialog to the viewport so small surfaces (web, phones) never get an
        // off-screen bottom edge. Later user resizes are kept by ImGui via FirstUseEver.
        auto const display = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowSize(ImVec2(std::min(640.f, display.x * 0.8f),
                                        std::min(640.f, display.y * 0.85f)),
                                 ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.1f, display.y * 0.06f), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("Agent Provider Settings", &m_showSettings))
        {
            ImGui::End();
            return;
        }

        if (ImGui::Button(ICON_FA_MAGIC " Setup Wizard..."))
        {
            openProviderSetupWizard();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Changes are saved automatically.");
        ImGui::Separator();

        if (ImGui::CollapsingHeader("Provider & Models", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (m_providerProfiles.empty())
            {
                // Empty is a valid state, but it must never be a dead end: the wizard and a blank
                // profile are both one click away.
                ImGui::TextDisabled("No provider configured yet.");
                if (ImGui::SmallButton("+ Profile"))
                {
                    addProviderProfile();
                }
            }

            if (!m_providerProfiles.empty())
            {
                m_editingProfileIndex =
                  std::clamp(m_editingProfileIndex, 0, static_cast<int>(m_providerProfiles.size()) - 1);
                std::string const curName =
                  m_providerProfiles[static_cast<std::size_t>(m_editingProfileIndex)].name;
                if (ImGui::BeginCombo("Profile", curName.c_str()))
                {
                    for (int i = 0; i < static_cast<int>(m_providerProfiles.size()); ++i)
                    {
                        bool const sel = (i == m_editingProfileIndex);
                        // Names are meant to be unique, but stale settings may still hold
                        // duplicates; the index keeps their item ids distinct meanwhile.
                        ImGui::PushID(i);
                        if (ImGui::Selectable(m_providerProfiles[static_cast<std::size_t>(i)].name.c_str(),
                                              sel))
                        {
                            m_editingProfileIndex = i;
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("+ Profile"))
                {
                    addProviderProfile();
                }
                if (m_providerProfiles.size() > 1)
                {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Remove"))
                    {
                        m_providerProfiles.erase(m_providerProfiles.begin() + m_editingProfileIndex);
                        m_editingProfileIndex = std::max(0, m_editingProfileIndex - 1);
                    }
                }

                auto & prof = m_providerProfiles[static_cast<std::size_t>(m_editingProfileIndex)];
                char nameBuf[128];
                std::snprintf(nameBuf, sizeof(nameBuf), "%s", prof.name.c_str());
                if (ImGui::InputText("Provider Name", nameBuf, sizeof(nameBuf)))
                {
                    prof.name = nameBuf;
                }
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    // The name is the user-facing identity (and an ImGui id), so it has to stay
                    // unique even after a manual edit.
                    prof.name =
                      agent::makeUniqueProfileName(m_providerProfiles, prof.name, prof.id);
                    saveSettings();
                }

                int apiTypeInt = static_cast<int>(prof.apiType);
                char const * apiTypes[] = {"OpenAI-compatible", "Anthropic Messages"};
                if (ImGui::Combo("API Type", &apiTypeInt, apiTypes, 2))
                {
                    prof.apiType = static_cast<agent::ApiType>(apiTypeInt);
                    saveSettings();
                }

                char epBuf[512];
                std::snprintf(epBuf, sizeof(epBuf), "%s", prof.endpoint.c_str());
                if (ImGui::InputText("Endpoint", epBuf, sizeof(epBuf)))
                {
                    prof.endpoint = epBuf;
                }
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    saveSettings();
                }

                renderCredentialEditor(prof.id);
                if (!m_credentialWarning.empty())
                {
                    ImGui::TextColored(colorWarn(), "%s", m_credentialWarning.c_str());
                }

                ImGui::BeginDisabled(m_modelFetchRunning.load() || prof.endpoint.empty());
                if (ImGui::Button("Fetch Free Models"))
                {
                    startModelFetch(prof.id, true, false);
                }
                ImGui::SameLine();
                if (ImGui::Button("Fetch All Models"))
                {
                    startModelFetch(prof.id, false, false);
                }
                ImGui::EndDisabled();
                if (!m_modelFetchStatus.empty())
                {
                    ImGui::TextDisabled("%s", m_modelFetchStatus.c_str());
                }

                if (m_queriedModelsProfileId == prof.id && !m_queriedModels.empty())
                {
                    ImGui::Text("Queried Models (%zu) - check to add to profile:",
                                m_queriedModels.size());
                    ImGui::InputTextWithHint(
                      "##ModelFilter", "Filter queried models...", m_modelFilterBuf, sizeof(m_modelFilterBuf));
                    ImGui::BeginChild("QueriedModelsList", ImVec2(0, 140.f), true);
                    std::string filterLower(m_modelFilterBuf);
                    std::transform(filterLower.begin(),
                                   filterLower.end(),
                                   filterLower.begin(),
                                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

                    for (auto const & qm : m_queriedModels)
                    {
                        if (!filterLower.empty())
                        {
                            std::string idLow = qm.id;
                            std::transform(idLow.begin(),
                                           idLow.end(),
                                           idLow.begin(),
                                           [](unsigned char c) {
                                               return static_cast<char>(std::tolower(c));
                                           });
                            if (idLow.find(filterLower) == std::string::npos)
                            {
                                continue;
                            }
                        }
                        auto it = std::find(prof.models.begin(), prof.models.end(), qm.id);
                        bool inProfile = (it != prof.models.end());
                        std::string label = qm.id + " [" + qm.formatPriceSummary();
                        if (qm.contextLength > 0)
                        {
                            label += ", " + std::to_string(qm.contextLength / 1000) + "k";
                        }
                        if (qm.supportsVision)
                        {
                            label += ", Vision";
                        }
                        label += "]";
                        if (ImGui::Checkbox(label.c_str(), &inProfile))
                        {
                            if (inProfile && it == prof.models.end())
                            {
                                prof.models.push_back(qm.id);
                            }
                            else if (!inProfile && it != prof.models.end())
                            {
                                prof.models.erase(it);
                            }
                            saveSettings();
                        }
                    }
                    ImGui::EndChild();
                }

                std::string modelsJoined;
                for (std::size_t i = 0; i < prof.models.size(); ++i)
                {
                    if (i > 0)
                    {
                        modelsJoined += ", ";
                    }
                    modelsJoined += prof.models[i];
                }
                char modelsBuf[4096];
                std::snprintf(modelsBuf, sizeof(modelsBuf), "%s", modelsJoined.c_str());
                if (ImGui::InputText("Models (comma-separated)", modelsBuf, sizeof(modelsBuf)))
                {
                    prof.models.clear();
                    std::string s(modelsBuf);
                    std::size_t pos = 0;
                    while (pos < s.size())
                    {
                        auto const comma = s.find(',', pos);
                        std::string tok =
                          (comma == std::string::npos) ? s.substr(pos) : s.substr(pos, comma - pos);
                        auto const first = tok.find_first_not_of(" \t\r\n");
                        auto const last = tok.find_last_not_of(" \t\r\n");
                        if (first != std::string::npos)
                        {
                            prof.models.push_back(tok.substr(first, last - first + 1));
                        }
                        if (comma == std::string::npos)
                        {
                            break;
                        }
                        pos = comma + 1;
                    }
                }
                if (ImGui::IsItemDeactivatedAfterEdit())
                {
                    saveSettings();
                }

                if (!prof.models.empty())
                {
                    ImGui::TextDisabled(
                      "Vision capability (Auto uses metadata; unknown disables image inputs)");
                    for (auto const & modelId : prof.models)
                    {
                        auto & meta = prof.modelMetadata[modelId];
                        if (meta.id.empty())
                        {
                            meta.id = modelId;
                        }
                        int visionMode = !meta.visionOverride.has_value()
                                           ? 0
                                           : (*meta.visionOverride ? 1 : 2);
                        char const * visionLabels[] = {"Auto", "Yes", "No"};
                        ImGui::PushID(modelId.c_str());
                        ImGui::SetNextItemWidth(120.f);
                        if (ImGui::Combo("##Vision", &visionMode, visionLabels, 3))
                        {
                            if (visionMode == 0)
                            {
                                meta.visionOverride.reset();
                            }
                            else
                            {
                                meta.visionOverride = visionMode == 1;
                            }
                            saveSettings();
                        }
                        if (ImGui::IsItemHovered())
                        {
                            if (meta.visionOverride.has_value())
                            {
                                ImGui::SetTooltip("Vision capability is set by a manual override.");
                            }
                            else if (meta.visionKnown)
                            {
                                ImGui::SetTooltip("Vision capability was detected from model metadata.");
                            }
                            else
                            {
                                ImGui::SetTooltip(
                                  "Vision capability is unknown; image inputs are disabled until "
                                  "you select Yes.");
                            }
                        }
                        ImGui::SameLine();
                        ImGui::TextUnformatted(modelId.c_str());
                        ImGui::PopID();
                    }
                }
            }

            int autonomy = static_cast<int>(m_policy.autonomy());
            char const * autonomyLabels[] = {
                "Ask frequently", "Ask at major design decisions", "Work autonomously"};
            if (ImGui::Combo("Autonomy", &autonomy, autonomyLabels, 3))
            {
                m_policy.setAutonomy(static_cast<agent::AutonomyLevel>(autonomy));
                if (m_configManager != nullptr)
                {
                    m_configManager->setValue<int>("Agent", "autonomy", autonomy);
                    m_configManager->save();
                }
            }
        }

        if (ImGui::CollapsingHeader("Execution Limits"))
        {
                renderExecutionLimits();
        }

        if (ImGui::CollapsingHeader("Knowledge Base"))
        {
            renderKnowledgeBase();
        }

        if (ImGui::CollapsingHeader("Per-request Tunables"))
        {
            struct ContextPreset
            {
                char const * label;
                int tokens;
            };
            static constexpr ContextPreset kContextPresets[] = {
              {"Auto (from model)", 0},
              {"32k", 32768},
              {"64k", 65536},
              {"128k", 131072},
              {"256k", 262144},
              {"512k", 524288},
              {"1M", 1048576},
              {"2M", 2097152},
              {"4M", 4194304}};
            constexpr int kPresetCount = static_cast<int>(sizeof(kContextPresets) / sizeof(kContextPresets[0]));
            int contextPresetIndex = 0;
            for (int i = 0; i < kPresetCount; ++i)
            {
                if (m_contextWindowTokens == kContextPresets[i].tokens)
                {
                    contextPresetIndex = i;
                    break;
                }
            }
            if (ImGui::BeginCombo("Context window", kContextPresets[contextPresetIndex].label))
            {
                for (int i = 0; i < kPresetCount; ++i)
                {
                    bool const selected = (i == contextPresetIndex);
                    if (ImGui::Selectable(kContextPresets[i].label, selected))
                    {
                        m_contextWindowTokens = kContextPresets[i].tokens;
                        applyModelContextLimit();
                        if (m_configManager != nullptr)
                        {
                            m_configManager->setValue<int>(
                              "Agent", "contextWindowTokens", m_contextWindowTokens);
                            m_configManager->save();
                        }
                    }
                    if (selected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("History compaction budget. Auto uses the selected model's "
                                  "reported context length; pick a fixed size (up to 4M tokens) "
                                  "when the endpoint does not report one or you want a larger/smaller "
                                  "window.");
            }

            struct OutputPreset
            {
                char const * label;
                int tokens;
            };
            static constexpr OutputPreset kOutputPresets[] = {
              {"4k", 4096},
              {"8k", 8192},
              {"16k", 16384},
              {"32k", 32768},
              {"64k", 65536},
              {"128k", 131072},
              {"256k", 262144}};
            constexpr int kOutputPresetCount =
              static_cast<int>(sizeof(kOutputPresets) / sizeof(kOutputPresets[0]));
            int outputPresetIndex = -1;
            for (int i = 0; i < kOutputPresetCount; ++i)
            {
                if (m_maxOutputTokens == kOutputPresets[i].tokens)
                {
                    outputPresetIndex = i;
                    break;
                }
            }
            std::string const customOutputLabel =
              outputPresetIndex >= 0 ? std::string{kOutputPresets[outputPresetIndex].label}
                                     : std::to_string(m_maxOutputTokens);
            if (ImGui::BeginCombo("Max output tokens", customOutputLabel.c_str()))
            {
                for (int i = 0; i < kOutputPresetCount; ++i)
                {
                    bool const selected = (i == outputPresetIndex);
                    if (ImGui::Selectable(kOutputPresets[i].label, selected))
                    {
                        m_maxOutputTokens = kOutputPresets[i].tokens;
                        applyModelContextLimit();
                        if (m_configManager != nullptr)
                        {
                            m_configManager->setValue<int>(
                              "Agent", "maxOutputTokens", m_maxOutputTokens);
                            m_configManager->save();
                        }
                    }
                    if (selected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Completion budget per model turn. A whole program snippet has to fit "
                                  "in here; too small makes the model stop mid-tool-call.");
            }
            ImGui::TextDisabled(" Completion budget per model turn; too small makes the model stop "
                                "mid-tool-call.");
            struct ThinkingPreset
            {
                char const * label;
                int tokens;
            };
            static constexpr ThinkingPreset kThinkingPresets[] = {
              {"Unbounded (0)", 0},
              {"1k", 1024},
              {"2k", 2048},
              {"4k", 4096},
              {"8k", 8192},
              {"16k", 16384},
              {"32k", 32768},
              {"64k", 65536},
              {"128k", 131072}};
            constexpr int kThinkingPresetCount =
              static_cast<int>(sizeof(kThinkingPresets) / sizeof(kThinkingPresets[0]));
            int thinkingPresetIndex = -1;
            for (int i = 0; i < kThinkingPresetCount; ++i)
            {
                if (m_thinkingTokens == kThinkingPresets[i].tokens)
                {
                    thinkingPresetIndex = i;
                    break;
                }
            }
            std::string const customThinkingLabel =
              thinkingPresetIndex >= 0 ? std::string{kThinkingPresets[thinkingPresetIndex].label}
                                       : std::to_string(m_thinkingTokens);
            if (ImGui::BeginCombo("Thinking tokens", customThinkingLabel.c_str()))
            {
                for (int i = 0; i < kThinkingPresetCount; ++i)
                {
                    bool const selected = (i == thinkingPresetIndex);
                    if (ImGui::Selectable(kThinkingPresets[i].label, selected))
                    {
                        m_thinkingTokens = kThinkingPresets[i].tokens;
                        if (m_configManager != nullptr)
                        {
                            m_configManager->setValue<int>(
                              "Agent", "thinkingTokens", m_thinkingTokens);
                            m_configManager->save();
                        }
                    }
                    if (selected)
                    {
                        ImGui::SetItemDefaultFocus();
                    }
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Cap on the model's hidden reasoning. 0 leaves it unbounded, which on "
                                  "reasoning models dominates the wall time of every turn.");
            }
            ImGui::TextDisabled(" Cap on the model's hidden reasoning; 0 is unbounded and can dominate "
                                "wall time on reasoning models.");
            renderReasoningEffortTunables();
            int timeoutSeconds = m_requestTimeoutSeconds;
            if (ImGui::SliderInt("Request timeout", &timeoutSeconds, 30, 1800, "%d s"))
            {
                m_requestTimeoutSeconds = timeoutSeconds;
                if (m_configManager != nullptr)
                {
                    m_configManager->setValue<int>(
                      "Agent", "requestTimeoutSeconds", m_requestTimeoutSeconds);
                    m_configManager->save();
                }
            }
            int retryAttempts = m_retryAttempts;
            if (ImGui::SliderInt("Provider retries", &retryAttempts, 1, 10))
            {
                m_retryAttempts = retryAttempts;
                if (m_configManager != nullptr)
                {
                    m_configManager->setValue<int>("Agent", "retryAttempts", m_retryAttempts);
                    m_configManager->save();
                }
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Attempts per provider when it does not answer (network drop, timeout, "
                                  "HTTP 5xx or 429). 1 never retries; after the last attempt the next "
                                  "fallback model is tried.");
            }
            int retryDelay = m_retryDelaySeconds;
            if (ImGui::SliderInt("Retry delay", &retryDelay, 0, 120, "%d s"))
            {
                m_retryDelaySeconds = retryDelay;
                if (m_configManager != nullptr)
                {
                    m_configManager->setValue<int>("Agent", "retryDelaySeconds", m_retryDelaySeconds);
                    m_configManager->save();
                }
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Fixed wait between provider attempts. Raise it for rate limited "
                                  "endpoints, where an immediate retry just hits the same limit.");
            }
            int emptyAnswerRetries = m_emptyAnswerRetries;
            if (ImGui::SliderInt("Empty answer retries", &emptyAnswerRetries, 0, 10))
            {
                m_emptyAnswerRetries = emptyAnswerRetries;
                if (m_configManager != nullptr)
                {
                    m_configManager->setValue<int>(
                      "Agent", "emptyAnswerRetries", m_emptyAnswerRetries);
                    m_configManager->save();
                }
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("Extra model turns after the model answers with neither text nor a "
                                  "tool call. 0 fails the run on the first empty answer.");
            }
            int cacheModeIndex = 0;
            char const * cacheModes[] = {"Auto (Anthropic only)", "None", "Tools", "All",
                                         "End of conversation"};
            char const * cacheModeKeys[] = {"auto", "none", "tools", "all", "conversation"};
            for (int i = 0; i < 5; ++i)
            {
                if (m_cacheBreakpointMode == cacheModeKeys[i])
                {
                    cacheModeIndex = i;
                }
            }
            if (ImGui::Combo("Prompt cache", &cacheModeIndex, cacheModes, 5))
            {
                m_cacheBreakpointMode = cacheModeKeys[cacheModeIndex];
                if (m_configManager != nullptr)
                {
                    m_configManager->setValue<std::string>(
                      "Agent", "cacheBreakpoints", m_cacheBreakpointMode);
                    m_configManager->save();
                }
            }
        }

        if (ImGui::CollapsingHeader("Dual-Model Routing (Cost & Cache Optimization)"))
        {
            std::string orchPreview = "Same as Primary (effort only)";
            if (!m_orchestratorSelection.profileId.empty() && !m_orchestratorSelection.model.empty())
            {
                std::string profName = m_orchestratorSelection.profileId;
                for (auto const & prof : m_providerProfiles)
                {
                    if (prof.id == m_orchestratorSelection.profileId)
                    {
                        profName = prof.name;
                        break;
                    }
                }
                orchPreview = profName + " / " + m_orchestratorSelection.model;
            }
            if (ImGui::BeginCombo("Orchestrator / Solver", orchPreview.c_str()))
            {
                bool const noneSelected = m_orchestratorSelection.model.empty();
                if (ImGui::Selectable("Same as Primary (no escalation)", noneSelected))
                {
                    m_orchestratorSelection = {};
                    saveSettings();
                }
                for (auto const & prof : m_providerProfiles)
                {
                    std::vector<std::string> availModels;
                    for (auto const & mdl : prof.models)
                    {
                        if (isModelUsable(prof, mdl))
                        {
                            availModels.push_back(mdl);
                        }
                    }
                    if (availModels.empty())
                    {
                        continue;
                    }
                    ImGui::PushID(prof.id.c_str());
                    ImGui::SeparatorText(prof.name.c_str());
                    for (auto const & mdl : availModels)
                    {
                        agent::ModelSelection const sel{prof.id, mdl};
                        bool const selected = (sel == m_orchestratorSelection);
                        if (ImGui::Selectable(mdl.c_str(), selected))
                        {
                            m_orchestratorSelection = sel;
                            saveSettings();
                        }
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip(
                  "Optional stronger/expensive model used for Orchestrator roles (Requirements, "
                  "Decomposition, Review) and escalated retries when the cheap Primary model gets stuck.\n"
                  "\"Same as Primary\" keeps one model and only differs by the Orchestrator effort above.");
            }
            ImGui::TextDisabled(" Optional stronger model for Orchestrator roles and escalated retries; "
                                "\"Same as Primary\" keeps a single model.");
        }

        if (ImGui::CollapsingHeader("Image Generation Provider"))
        {
            // ## discriminator: the dialog already has a same-labelled LLM wizard button, and
            // duplicate IDs in one window make both buttons ambiguous to ImGui.
            if (ImGui::Button(ICON_FA_MAGIC " Setup Wizard...##imgWizard"))
            {
                openImageProviderSetupWizard();
            }
            ImGui::SameLine();
            if (m_imageProviderConfig.endpoint.empty())
            {
                ImGui::TextDisabled("No image provider configured yet.");
            }

            int imgApiType = static_cast<int>(m_imageProviderConfig.apiType);
            char const * imgApiTypes[] = {
                "OpenAI-compatible (/images/generations)",
                "SD WebUI / Forge (/sdapi/v1/txt2img)",
                "Google Gemini / Imagen"};
            if (ImGui::Combo("Image Backend", &imgApiType, imgApiTypes, 3))
            {
                m_imageProviderConfig.apiType = static_cast<agent::ImageApiType>(imgApiType);
                saveSettings();
            }

            char imgEpBuf[512];
            std::snprintf(imgEpBuf, sizeof(imgEpBuf), "%s", m_imageProviderConfig.endpoint.c_str());
            if (ImGui::InputText("Image Endpoint", imgEpBuf, sizeof(imgEpBuf)))
            {
                m_imageProviderConfig.endpoint = imgEpBuf;
            }
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                saveSettings();
            }

            renderImageCredentialEditor();

            char imgMdlBuf[256];
            std::snprintf(imgMdlBuf, sizeof(imgMdlBuf), "%s", m_imageProviderConfig.model.c_str());
            if (ImGui::InputText("Image Model", imgMdlBuf, sizeof(imgMdlBuf)))
            {
                m_imageProviderConfig.model = imgMdlBuf;
            }
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                saveSettings();
            }

            char imgSizeBuf[64];
            std::snprintf(imgSizeBuf, sizeof(imgSizeBuf), "%s", m_imageProviderConfig.defaultSize.c_str());
            if (ImGui::InputText("Default Image Size", imgSizeBuf, sizeof(imgSizeBuf)))
            {
                m_imageProviderConfig.defaultSize = imgSizeBuf;
            }
            if (ImGui::IsItemDeactivatedAfterEdit())
            {
                saveSettings();
            }
        }

        if (ImGui::CollapsingHeader("Privacy Controls"))
        {
            auto privacy = m_policy.privacy();
            bool changed = false;
            changed |= ImGui::Checkbox("Send conversation text", &privacy.allowConversationText);
            changed |= ImGui::Checkbox("Send model metadata", &privacy.allowModelMetadata);
            changed |= ImGui::Checkbox("Send deterministic validation results", &privacy.allowValidationResults);
            changed |= ImGui::Checkbox("Send viewport images", &privacy.allowViewportImages);
            changed |= ImGui::Checkbox("Send reference images", &privacy.allowReferenceImages);
            changed |= ImGui::Checkbox("Send raw geometry", &privacy.allowRawGeometry);
            if (changed)
            {
                m_policy.setPrivacy(privacy);
                saveSettings();
            }
        }

        ImGui::End();
    }

} // namespace gladius::ui

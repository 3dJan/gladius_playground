// Credential handling for the Design Agent: the API key never lives in a settings object.
// Desktop resolves it from the OS credential store, browser builds from the ephemeral store
// fed by the DOM credential form (see docs/web-api-credentials.md).

#include "AgentPanels.h"
#include "AgentRequestTuning.h"
#include "WebCredentialDialog.h"
#include "../ConfigManager.h"
#include "../agent/providers/ProviderProfile.h"

#include <IconsFontAwesome5.h>
#include <imgui.h>

#include <algorithm>
#include <utility>

namespace gladius::ui
{
    namespace
    {
        /// @brief Credential account for a profile inside the credential service
        std::string credentialAccount(std::string const & profileId)
        {
            return "profile_" + profileId;
        }

        /// @brief Password-manager account of the image provider (not a profile in settings)
        std::string imageCredentialUsername()
        {
            return agent::credentialUsername("image");
        }

        /// @brief Sentinel request id for the image provider, which has no profile id
        constexpr char const * kImageCredentialRequest = "image_provider";
    } // namespace

    std::string AgentPanels::profileCredential(std::string const & profileId) const
    {
        if (m_credentialStore == nullptr || profileId.empty())
        {
            return {};
        }
        return m_credentialStore
                 ->loadSecret(agent::kCredentialService, credentialAccount(profileId))
                 .value_or(std::string{});
    }

    bool AgentPanels::hasProfileCredential(std::string const & profileId) const
    {
        if (profileId.empty())
        {
            return false;
        }
        // The set is filled by loadSettings() and kept current by setProfileCredential(), so the
        // combos never touch the OS keychain once per frame.
        return m_profilesWithCredential.contains(profileId);
    }

    void AgentPanels::setProfileCredential(std::string const & profileId, std::string const & apiKey)
    {
        if (m_credentialStore == nullptr || profileId.empty())
        {
            return;
        }
        std::string const account = credentialAccount(profileId);
        if (apiKey.empty())
        {
            (void) m_credentialStore->deleteSecret(agent::kCredentialService, account);
            m_profilesWithCredential.erase(profileId);
            return;
        }
        if (m_credentialStore->storeSecret(agent::kCredentialService, account, apiKey))
        {
            m_profilesWithCredential.insert(profileId);
            m_credentialWarning.clear();
        }
        else
        {
            m_credentialWarning = "Warning: credential store ("
                                  + m_credentialStore->backendName()
                                  + ") could not hold the key for " + profileId;
        }
    }

    bool AgentPanels::isModelUsable(agent::ProviderProfile const & profile,
                                    std::string const & model) const
    {
        return profile.isModelAvailable(model, hasProfileCredential(profile.id));
    }

    std::string AgentPanels::legacyCredential() const
    {
        if (m_credentialStore == nullptr)
        {
            return {};
        }
        std::string const account = (m_providerIndex == 1) ? "anthropic" : "openai";
        return m_credentialStore->loadSecret(agent::kCredentialService, account)
          .value_or(std::string{});
    }

    std::vector<AgentPanels::RunCandidate> AgentPanels::buildRunCandidates() const
    {
        std::vector<agent::ModelSelection> selections;
        if (!m_primarySelection.profileId.empty() && !m_primarySelection.model.empty())
        {
            selections.push_back(m_primarySelection);
        }
        for (auto const & fb : m_fallbackSelections)
        {
            if (std::find(selections.begin(), selections.end(), fb) == selections.end())
            {
                selections.push_back(fb);
            }
        }

        std::vector<RunCandidate> candidates;
        for (auto const & sel : selections)
        {
            auto pit = std::find_if(m_providerProfiles.begin(),
                                    m_providerProfiles.end(),
                                    [&](agent::ProviderProfile const & p) { return p.id == sel.profileId; });
            if (pit == m_providerProfiles.end() || !pit->hasModel(sel.model))
            {
                continue;
            }
            std::string apiKey = profileCredential(pit->id);
            if (!pit->isModelAvailable(sel.model, !apiKey.empty()))
            {
                continue;
            }
            RunCandidate candidate;
            candidate.label = pit->name + "/" + sel.model;
            candidate.apiType = pit->apiType;
            candidate.config.endpoint = pit->endpoint;
            candidate.config.apiKey = std::move(apiKey);
            candidate.config.model = sel.model;
            candidate.config.stream = true;
            candidate.config.sessionId = m_providerSessionId;
            applyRequestTuning(candidate.config,
                               pit->apiType,
                               m_maxOutputTokens,
                               m_thinkingTokens,
                               m_primaryReasoningEffort,
                               m_requestTimeoutSeconds,
                               m_cacheBreakpointMode);
            candidates.push_back(std::move(candidate));
        }
        return candidates;
    }

    std::vector<AgentPanels::RunCandidate> AgentPanels::buildOrchestratorCandidates() const
    {
        // With no separate escalation model the orchestrator role still runs, on the primary
        // model and differing only by effort, so a candidate list is always built when a model
        // is selected at all.
        auto const model = orchestratorModel();
        if (model.profileId.empty() || model.model.empty())
        {
            return {};
        }
        std::vector<agent::ModelSelection> selections;
        selections.push_back(model);
        for (auto const & fb : m_fallbackSelections)
        {
            if (std::find(selections.begin(), selections.end(), fb) == selections.end())
            {
                selections.push_back(fb);
            }
        }

        std::vector<RunCandidate> candidates;
        for (auto const & sel : selections)
        {
            auto pit = std::find_if(m_providerProfiles.begin(),
                                    m_providerProfiles.end(),
                                    [&](agent::ProviderProfile const & p) { return p.id == sel.profileId; });
            if (pit == m_providerProfiles.end() || !pit->hasModel(sel.model))
            {
                continue;
            }
            std::string apiKey = profileCredential(pit->id);
            if (!pit->isModelAvailable(sel.model, !apiKey.empty()))
            {
                continue;
            }
            RunCandidate candidate;
            candidate.label = pit->name + "/" + sel.model;
            candidate.apiType = pit->apiType;
            candidate.config.endpoint = pit->endpoint;
            candidate.config.apiKey = std::move(apiKey);
            candidate.config.model = sel.model;
            candidate.config.stream = true;
            candidate.config.sessionId = m_providerSessionId;
            applyRequestTuning(candidate.config,
                               pit->apiType,
                               m_maxOutputTokens,
                               m_thinkingTokens,
                               m_orchestratorReasoningEffort,
                               m_requestTimeoutSeconds,
                               m_cacheBreakpointMode);
            candidates.push_back(std::move(candidate));
        }
        return candidates;
    }

    std::vector<agent::ReasoningEffort> AgentPanels::advertisedReasoningEfforts(
      agent::ModelSelection const & selection) const
    {
        if (selection.profileId.empty() || selection.model.empty())
        {
            return {};
        }
        auto const pit = std::find_if(m_providerProfiles.begin(),
                                      m_providerProfiles.end(),
                                      [&](agent::ProviderProfile const & p) { return p.id == selection.profileId; });
        if (pit == m_providerProfiles.end())
        {
            return {};
        }
        auto const mit = pit->modelMetadata.find(selection.model);
        return mit == pit->modelMetadata.end() ? std::vector<agent::ReasoningEffort>{} : mit->second.supportedReasoningEfforts;
    }

    bool AgentPanels::isReasoningEffortSelectable(agent::ModelSelection const & selection,
                                                  agent::ReasoningEffort effort) const
    {
        auto const advertised = advertisedReasoningEfforts(selection);
        if (advertised.empty() || effort == agent::ReasoningEffort::Auto)
        {
            return true;
        }
        return std::find(advertised.begin(), advertised.end(), effort) != advertised.end();
    }

    void AgentPanels::addProviderProfile()
    {
        m_providerProfiles.push_back(
          agent::ProviderProfile{agent::makeUniqueProfileId(m_providerProfiles, "custom"),
                                 agent::makeUniqueProfileName(m_providerProfiles, "Local / Custom"),
                                 agent::ApiType::OpenAiCompatible,
                                 "http://localhost:11434/v1",
                                 {}});
        m_editingProfileIndex = static_cast<int>(m_providerProfiles.size()) - 1;
    }

    void AgentPanels::renderWebCredentialRow(std::string const & profileId,
                                             std::string const & label,
                                             bool keyOptional)
    {
        bool const available = hasProfileCredential(profileId);
        // The account name is not secret; showing it lets the user find the entry in the
        // password manager and confirms which profile a saved key belongs to.
        ImGui::TextDisabled("Account: %s", agent::credentialUsername(profileId).c_str());
        if (available)
        {
            ImGui::TextDisabled("Credential: available for this session");
        }
        else if (keyOptional)
        {
            ImGui::TextDisabled("Credential: not configured (optional for this provider)");
        }
        else
        {
            ImGui::TextDisabled("Credential: not configured");
        }
        if (ImGui::Button(available ? ICON_FA_KEY " Change credential..."
                                    : ICON_FA_KEY " Configure credential..."))
        {
            requestCredential(profileId, label);
        }
        if (available)
        {
            ImGui::SameLine();
            if (ImGui::Button("Forget key"))
            {
                forgetCredential(profileId);
            }
        }
        ImGui::TextWrapped("Gladius does not save this API key. Your browser or password manager "
                           "may remember it under the account name above.");
    }

    void AgentPanels::renderCredentialEditor(std::string const & profileId)
    {
#ifdef __EMSCRIPTEN__
        renderWebCredentialRow(profileId, "Provider API key", false);
#else
        // ImGui re-draws every frame, so the key is staged in a buffer while the field has focus
        // and written to the OS store once, when the user leaves the field.
        if (m_profileKeyBufProfileId != profileId)
        {
            m_profileKeyBufProfileId = profileId;
            m_profileKeyEditing = false;
            std::snprintf(m_profileKeyBuf,
                          sizeof(m_profileKeyBuf),
                          "%s",
                          profileCredential(profileId).c_str());
        }
        char const * label = hasProfileCredential(profileId) ? "API Key" : "API Key (not configured)";
        ImGui::PushID(profileId.c_str());
        ImGui::InputText(label, m_profileKeyBuf, sizeof(m_profileKeyBuf), ImGuiInputTextFlags_Password);
        bool const focused = ImGui::IsItemActive();
        ImGui::PopID();
        if (m_profileKeyEditing && !focused)
        {
            setProfileCredential(profileId, m_profileKeyBuf);
            m_profileKeyEditing = false;
            saveSettings();
        }
        m_profileKeyEditing = m_profileKeyEditing || focused;
        ImGui::TextDisabled("Credential storage: %s (never written to settings.json)",
                            m_credentialStore ? m_credentialStore->backendName().c_str() : "none");
#endif
    }

    void AgentPanels::requestCredential(std::string const & profileId, std::string const & title)
    {
        if (profileId.empty())
        {
            return;
        }
        m_credentialRequestId = profileId;
        // The username is the password-manager identity: stable, visible, never secret. It only
        // depends on the profile id, so a profile that is still being set up can already get its key.
        WebCredentialDialog::show(agent::credentialUsername(profileId), title);
    }

    void AgentPanels::requestImageCredential()
    {
        m_credentialRequestId = kImageCredentialRequest;
        WebCredentialDialog::show(imageCredentialUsername(), "Image generation API key");
    }

    void AgentPanels::renderImageCredentialEditor()
    {
#ifdef __EMSCRIPTEN__
        // Same rule as the LLM providers: the key is typed into the DOM form so the browser's
        // password manager owns it, and it lives only in this session's memory.
        bool const available = !m_imageProviderConfig.apiKey.empty();
        ImGui::TextDisabled("Account: %s", imageCredentialUsername().c_str());
        ImGui::TextDisabled("Credential: %s",
                            available ? "available for this session" : "not configured");
        if (ImGui::Button(available ? ICON_FA_KEY " Change image credential..."
                                    : ICON_FA_KEY " Configure image credential..."))
        {
            requestImageCredential();
        }
        if (available)
        {
            ImGui::SameLine();
            if (ImGui::Button("Forget image key"))
            {
                m_imageProviderConfig.apiKey.clear();
                (void) m_credentialStore->deleteSecret(agent::kCredentialService,
                                                       kImageCredentialRequest);
                saveSettings();
            }
        }
#else
        // ImGui re-draws every frame, so the key is staged in a buffer while the field has focus
        // and written to the OS store once, when the user leaves the field.
        if (!m_imageKeyEditing)
        {
            std::snprintf(m_imageKeyBuf,
                          sizeof(m_imageKeyBuf),
                          "%s",
                          m_imageProviderConfig.apiKey.c_str());
        }
        ImGui::PushID("imageApiKey");
        ImGui::InputText(m_imageProviderConfig.apiKey.empty() ? "Image API Key (not configured)"
                                                              : "Image API Key",
                         m_imageKeyBuf,
                         sizeof(m_imageKeyBuf),
                         ImGuiInputTextFlags_Password);
        bool const focused = ImGui::IsItemActive();
        ImGui::PopID();
        if (m_imageKeyEditing && !focused)
        {
            m_imageProviderConfig.apiKey = m_imageKeyBuf;
            m_imageKeyEditing = false;
            saveSettings();
        }
        m_imageKeyEditing = m_imageKeyEditing || focused;
#endif
    }

    void AgentPanels::pollCredentialDialog()
    {
        if (!WebCredentialDialog::isAvailable())
        {
            return;
        }
        std::string username;
        std::string apiKey;
        if (!WebCredentialDialog::takeResult(username, apiKey))
        {
            return;
        }
        if (m_credentialRequestId == kImageCredentialRequest)
        {
            m_credentialRequestId.clear();
            m_imageProviderConfig.apiKey = std::move(apiKey);
            saveSettings();
            return;
        }
        // The form answers with the username it was shown, which maps back to the profile id.
        auto pit = std::find_if(m_providerProfiles.begin(),
                                m_providerProfiles.end(),
                                [&](agent::ProviderProfile const & p) {
                                    return agent::credentialUsername(p.id) == username;
                                });
        std::string targetId = pit != m_providerProfiles.end() ? pit->id : std::string{};
        if (targetId.empty() && agent::credentialUsername(m_wizardDraftProfileId) == username)
        {
            // Submitted while the setup wizard was still creating the profile.
            targetId = m_wizardDraftProfileId;
        }
        if (targetId.empty())
        {
            return;
        }
        setProfileCredential(targetId, apiKey);
        applyModelContextLimit();
        saveSettings();
    }

    void AgentPanels::discardWizardDraft()
    {
        m_wizardApiKeyBuf[0] = '\0';
        if (m_wizardDraftProfileId.empty())
        {
            return;
        }
        bool const created = std::any_of(m_providerProfiles.begin(),
                                         m_providerProfiles.end(),
                                         [&](agent::ProviderProfile const & p) {
                                             return p.id == m_wizardDraftProfileId;
                                         });
        std::string const draftId = std::exchange(m_wizardDraftProfileId, {});
        if (!created)
        {
            forgetCredential(draftId);
        }
    }

    void AgentPanels::forgetCredential(std::string const & profileId)
    {
        setProfileCredential(profileId, {});
        WebCredentialDialog::cancel();
        applyModelContextLimit();
        saveSettings();
    }
} // namespace gladius::ui

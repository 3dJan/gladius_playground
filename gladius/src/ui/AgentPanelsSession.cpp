#include "AgentPanels.h"
#include "../design/ManufacturingValidator.h"

#include "AgentRequestTuning.h"
#include "ClipboardImageHelper.h"
#include "ImageAttachmentPolicy.h"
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
#else
#include <emscripten.h>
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
#include <iterator>

namespace gladius::ui
{
    namespace
    {
        std::filesystem::path sessionStatePath()
        {
#ifdef __EMSCRIPTEN__
            return std::filesystem::path{"/gladius"} / "agent_session.json";
#else
            return std::filesystem::path{sago::getConfigHome()} / "gladius" / "agent_session.json";
#endif
        }

        std::filesystem::path sidecarStatePath(std::filesystem::path const & docPath)
        {
            return std::filesystem::path(docPath.string() + ".gladius_agent.json");
        }

        std::vector<std::byte> readBinaryFile(std::string const & path)
        {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (!in)
            {
                return {};
            }
            auto const size = in.tellg();
            if (size <= 0)
            {
                return {};
            }
            std::vector<std::byte> bytes(static_cast<std::size_t>(size));
            in.seekg(0, std::ios::beg);
            in.read(reinterpret_cast<char *>(bytes.data()), size);
            return bytes;
        }

        nlohmann::json promptHistoryToJson(std::vector<std::string> const & history)
        {
            nlohmann::json array = nlohmann::json::array();
            for (auto const & prompt : history)
            {
                array.push_back(prompt);
            }
            return array;
        }

        void promptHistoryFromJson(nlohmann::json const & state, std::vector<std::string> & history)
        {
            history.clear();
            if (!state.is_array())
            {
                return;
            }
            for (auto const & entry : state)
            {
                if (history.size() == PROMPT_HISTORY_LIMIT)
                {
                    break;
                }
                if (!entry.is_string())
                {
                    continue;
                }
                std::string prompt = entry.get<std::string>();
                if (!prompt.empty())
                {
                    history.push_back(std::move(prompt));
                }
            }
        }

#ifndef __EMSCRIPTEN__
        std::filesystem::path promptHistoryPath()
        {
            return std::filesystem::path{sago::getConfigHome()} / "gladius" / "prompt_history.json";
        }
#else
        // The web build's filesystem is not persisted between page loads, so the prompt history
        // lives in the browser's local storage instead.
        EM_JS(char *, gladiusReadPromptHistory, (), {
            try {
                const value = window.localStorage.getItem('gladius.promptHistory');
                if (!value) return 0;
                const bytes = new TextEncoder().encode(value);
                const buffer = _malloc(bytes.length + 1);
                HEAPU8.set(bytes, buffer);
                HEAPU8[buffer + bytes.length] = 0;
                return buffer;
            } catch (e) {
                return 0;
            }
        });

        EM_JS(void, gladiusWritePromptHistory, (const char * value, int length), {
            try {
                if (value && length > 0) {
                    const text = new TextDecoder('utf-8').decode(HEAPU8.subarray(value, value + length));
                    window.localStorage.setItem('gladius.promptHistory', text);
                } else {
                    window.localStorage.removeItem('gladius.promptHistory');
                }
            } catch (e) {
            }
        });
#endif

        /// @brief Reads the stored prompt history JSON, empty when nothing was stored
        std::string readPromptHistoryStorage()
        {
#ifdef __EMSCRIPTEN__
            char * stored = gladiusReadPromptHistory();
            if (stored == nullptr)
            {
                return {};
            }
            std::string const text = stored;
            std::free(stored);
            return text;
#else
            std::ifstream in(promptHistoryPath());
            if (!in)
            {
                return {};
            }
            return std::string((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
#endif
        }

        void writePromptHistoryStorage(std::string const & text)
        {
#ifdef __EMSCRIPTEN__
            gladiusWritePromptHistory(text.c_str(), static_cast<int>(text.size()));
#else
            auto const path = promptHistoryPath();
            std::error_code ec;
            if (!path.parent_path().empty())
            {
                std::filesystem::create_directories(path.parent_path(), ec);
            }
            std::ofstream out(path, std::ios::trunc);
            if (out)
            {
                out << text;
            }
#endif
        }
    } // namespace

    bool AgentPanels::attachImageFile(std::filesystem::path const & path)
    {
        auto bytes = readBinaryFile(path.string());
        if (bytes.empty())
        {
            m_lastError = "Could not read the image: " + path.filename().string();
            return false;
        }
        return attachImageBytes(path.filename().string(),
                                std::move(bytes),
                                ImageAttachmentPolicy::mimeTypeForName(path.string()));
    }

    bool AgentPanels::attachPromptTextFile(std::filesystem::path const & path)
    {
        std::string error;
        if (!m_prompt.appendTextFile(path, error))
        {
            m_lastError = error;
            return false;
        }
        m_lastError.clear();
        return true;
    }

    void AgentPanels::syncSessionToDocument()
    {
        if (m_document == nullptr)
        {
            return;
        }
        try
        {
            nlohmann::json traceHistoryJson = nlohmann::json::array();
            {
                std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
                traceHistoryJson = m_sessionTraceHistory.toJson();
            }
            nlohmann::json conversationJson = m_conversation.toJson();
            // Strip base64 image payloads from the 3MF-embedded copy so long sessions do not
            // exceed lib3mf's XML text buffer limit; full images remain in agent_session.json.
            if (conversationJson.is_array())
            {
                for (auto & msg : conversationJson)
                {
                    if (!msg.contains("parts") || !msg["parts"].is_array())
                    {
                        continue;
                    }
                    for (auto & part : msg["parts"])
                    {
                        if (part.value("type", "") == "image" && part.contains("dataBase64"))
                        {
                            part["type"] = "text";
                            part["text"] = "[Image omitted from 3MF metadata]";
                            part.erase("dataBase64");
                            part.erase("mimeType");
                        }
                    }
                }
            }
            nlohmann::json designGraphJson = uiGraph().toJson();
            nlohmann::json state = {{"version", 1},
                                    {"designGraph", std::move(designGraphJson)},
                                    {"conversation", std::move(conversationJson)},
                                    {"todos", uiTodos().toJson()},
                                    {"traceHistory", std::move(traceHistoryJson)}};
            constexpr std::size_t kMaxEmbeddedMetadataBytes = 2u * 1024u * 1024u;
            std::string dumped = state.dump();
            if (dumped.size() > kMaxEmbeddedMetadataBytes)
            {
                if (state["designGraph"].is_object())
                {
                    state["designGraph"].erase("referenceImages");
                }
                dumped = state.dump();
            }
            if (dumped.size() > kMaxEmbeddedMetadataBytes && state["conversation"].is_array())
            {
                auto & conv = state["conversation"];
                while (conv.size() > 16 && state.dump().size() > kMaxEmbeddedMetadataBytes)
                {
                    conv.erase(conv.begin());
                }
                dumped = state.dump();
            }
            if (dumped.size() > kMaxEmbeddedMetadataBytes)
            {
                state["conversation"] = nlohmann::json::array();
                dumped = state.dump();
            }
            m_document->setAgentSessionJson(std::move(dumped));
        }
        catch (...)
        {
        }
    }

    void AgentPanels::saveSessionState()
    {
        syncSessionToDocument();
        try
        {
            auto const path = sessionStatePath();
            std::error_code ec;
            if (!path.parent_path().empty())
            {
                std::filesystem::create_directories(path.parent_path(), ec);
            }
            nlohmann::json state;
            state["version"] = 1;
            state["designGraph"] = uiGraph().toJson();
            state["conversation"] = m_conversation.toJson();
            state["todos"] = uiTodos().toJson();
            {
                std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
                state["traceHistory"] = m_sessionTraceHistory.toJson();
            }
            if (m_document && m_document->getAssembly())
            {
                state["programSnippet"] =
                  ExpressionToGraphConverter::convertProgramToSnippet(*m_document->getAssembly());
                if (auto const docFile = m_document->getCurrentAssemblyFilename())
                {
                    state["documentPath"] = docFile->string();
                }
            }
            std::ofstream out(path, std::ios::trunc);
            if (out)
            {
                out << state.dump(2);
            }
        }
        catch (...)
        {
        }
    }

    void AgentPanels::onNewDocument()
    {
        m_graph.clear();
        m_conversation.clear();
        m_providerSessionId.clear();
        m_todos.clear();
        m_checkpoints.clear();
        m_activityLog.clear();
        m_lastError.clear();
        m_lastProviderError = {};
        m_pendingLimitKind.reset();
        m_pendingLimitError.clear();
        m_pendingLimitUsed = 0;
        m_lastAgentMessage.clear();
        m_awaitingUserReply = false;
        m_replyExpanded = false;
        m_streamingBuffer.clear();
        m_lastActivePhaseIndex = kWorkflowPhaseCount;
        if (!m_running.load())
        {
            m_liveTraceRecorder.reset();
        }
        {
            std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
            m_sessionTraceHistory.clear();
        }
        applyDemoSession();
        m_uiGraph = m_graph;
        m_uiTodos = m_todos;
    }

    void AgentPanels::loadSessionState()
    {
        try
        {
            if (!m_document || !m_document->getCurrentAssemblyFilename().has_value())
            {
                return;
            }
            std::string const currentDocPath =
              m_document->getCurrentAssemblyFilename()->string();
            if (currentDocPath.empty())
            {
                return;
            }
            auto const path = sessionStatePath();
            if (!std::filesystem::exists(path))
            {
                return;
            }
            std::ifstream in(path);
            if (!in)
            {
                return;
            }
            nlohmann::json state;
            in >> state;
            if (!state.is_object())
            {
                return;
            }
            if (state.value("documentPath", "") != currentDocPath)
            {
                return;
            }
            if (state.contains("designGraph"))
            {
                (void) m_graph.fromJson(state["designGraph"]);
            }
            if (state.contains("conversation"))
            {
                (void) m_conversation.fromJson(state["conversation"]);
            }
            if (state.contains("todos"))
            {
                (void) m_todos.fromJson(state["todos"]);
            }
            if (state.contains("traceHistory"))
            {
                std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
                m_sessionTraceHistory.fromJson(state["traceHistory"]);
            }
        }
        catch (...)
        {
        }
    }

    void AgentPanels::loadPromptHistory()
    {
        try
        {
            std::string const stored = readPromptHistoryStorage();
            if (stored.empty())
            {
                return;
            }
            nlohmann::json const state = nlohmann::json::parse(stored);
            if (state.contains("promptHistory"))
            {
                promptHistoryFromJson(state["promptHistory"], m_promptHistory);
            }
        }
        catch (...)
        {
        }
    }

    void AgentPanels::savePromptHistory() const
    {
        try
        {
            nlohmann::json const state = {{"version", 1},
                                          {"promptHistory", promptHistoryToJson(m_promptHistory)}};
            writePromptHistoryStorage(state.dump());
        }
        catch (...)
        {
        }
    }

    void AgentPanels::applyDemoSession()
    {
        if (!agentDemo::requested())
        {
            return;
        }
        agentDemo::populate(m_graph, m_conversation);
        m_conversationExpanded = true;
    }

    void AgentPanels::onDocumentSaved(std::filesystem::path const & docPath)
    {
        syncSessionToDocument();
        if (docPath.empty())
        {
            return;
        }
        saveSessionState();
    }

    void AgentPanels::onDocumentOpened(std::filesystem::path const & docPath)
    {
        std::string const embeddedJson =
          m_document != nullptr ? m_document->getAgentSessionJson() : std::string{};
        onNewDocument();
        auto applyState = [this](nlohmann::json const & state) {
            if (state.contains("designGraph"))
            {
                (void) m_graph.fromJson(state["designGraph"]);
            }
            if (state.contains("conversation"))
            {
                (void) m_conversation.fromJson(state["conversation"]);
            }
            if (state.contains("todos"))
            {
                (void) m_todos.fromJson(state["todos"]);
            }
            if (state.contains("traceHistory"))
            {
                std::lock_guard<std::mutex> lock(m_traceHistoryMutex);
                m_sessionTraceHistory.fromJson(state["traceHistory"]);
            }
            m_uiGraph = m_graph;
            m_uiTodos = m_todos;
            m_lastActivePhaseIndex = kWorkflowPhaseCount;
        };

        if (!embeddedJson.empty())
        {
            try
            {
                nlohmann::json const state = nlohmann::json::parse(embeddedJson);
                if (state.is_object())
                {
                    applyState(state);
                    return;
                }
            }
            catch (...)
            {
            }
        }

        if (docPath.empty())
        {
            return;
        }
        try
        {
            auto const sidecar = sidecarStatePath(docPath);
            if (std::filesystem::exists(sidecar))
            {
                std::ifstream in(sidecar);
                if (in)
                {
                    nlohmann::json state;
                    in >> state;
                    applyState(state);
                    return;
                }
            }

            // Fallback: restore from last session only if it matches the opened document path
            auto const sessPath = sessionStatePath();
            if (std::filesystem::exists(sessPath))
            {
                std::ifstream in(sessPath);
                if (in)
                {
                    nlohmann::json state;
                    in >> state;
                    if (state.is_object() && state.value("documentPath", "") == docPath.string())
                    {
                        applyState(state);
                    }
                }
            }
        }
        catch (...)
        {
        }
    }


} // namespace gladius::ui

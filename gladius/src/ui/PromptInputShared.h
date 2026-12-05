#pragma once

#include "PromptInput.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <cstddef>
#include <fstream>
#include <string>

namespace gladius::ui
{
    /// @brief Per-field state shared between a prompt field and its InputText callback
    struct PromptSubmitState
    {
        /// @brief False while sending is not allowed; Enter then keeps its newline
        bool sendEnabled = false;
        /// @brief Set by the callback when Enter asked for a submit
        bool submitRequested = false;
    };

    /**
     * @brief InputText callback: Enter submits the prompt, Shift+Enter inserts a newline.
     * @details The multiline field has already inserted the newline when the callback runs, so
     *          the caret's newline is removed again before the draft is submitted.
     */
    inline int promptEnterCallback(ImGuiInputTextCallbackData * data)
    {
        if (data->EventFlag != ImGuiInputTextFlags_CallbackAlways)
        {
            return 0;
        }
        auto & state = *static_cast<PromptSubmitState *>(data->UserData);
        if (!state.sendEnabled || ImGui::GetIO().KeyShift)
        {
            return 0;
        }
        if (!ImGui::IsKeyPressed(ImGuiKey_Enter, false) &&
            !ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false))
        {
            return 0;
        }
        if (data->CursorPos > 0 && data->Buf[data->CursorPos - 1] == '\n')
        {
            data->DeleteChars(data->CursorPos - 1, 1);
        }
        state.submitRequested = true;
        return 0;
    }

    /// @brief Mean glyph width of a representative sentence, for soft-wrap estimation
    inline float averageGlyphWidth()
    {
        constexpr char const * reference =
          "The quick brown fox jumps over 13 lazy dogs, 0123456789.";
        float const referenceWidth = ImGui::CalcTextSize(reference).x;
        if (referenceWidth <= 0.f)
        {
            return ImGui::GetFontSize() * 0.5f;
        }
        return referenceWidth / static_cast<float>(PromptInput::countUtf8Characters(reference));
    }

    /// @brief Key hint shown next to the prompt fields
    inline constexpr char const * sendKeyHelp()
    {
        return "Enter sends, Shift+Enter adds a line";
    }

    /// @brief Reads a whole file into outContent, capped at maxBytes; returns bytes read
    inline std::size_t readTextFile(std::filesystem::path const & path,
                                    std::size_t maxBytes,
                                    std::string & outContent,
                                    std::string & outError)
    {
        std::error_code ec;
        auto const size = std::filesystem::file_size(path, ec);
        if (ec)
        {
            outError = "Cannot read file: " + path.string();
            return 0u;
        }
        if (size > maxBytes)
        {
            outError = "File is larger than " + std::to_string(maxBytes / 1024u)
                     + " KiB: " + path.filename().string();
            return 0u;
        }

        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            outError = "Cannot open file: " + path.string();
            return 0u;
        }

        outContent.assign(size, '\0');
        in.read(outContent.data(), static_cast<std::streamsize>(size));
        return static_cast<std::size_t>(in.gcount());
    }
} // namespace gladius::ui

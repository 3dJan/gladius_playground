#pragma once

#include <string>

namespace gladius::ui
{
    /**
     * @brief Browser credential dialog backed by a real HTML username/password form
     *
     * On browser builds Gladius must never persist an API key. The key is entered into a
     * temporary DOM form so the browser or its password manager can save and autofill it,
     * and it then lives only in WASM memory. Native builds get no-op stubs: the key stays
     * in the OS credential store and is edited in the ImGui settings panel.
     */
    class WebCredentialDialog
    {
      public:
        /// @brief True when the platform can show the DOM credential form
        [[nodiscard]] static bool isAvailable() noexcept;

        /**
         * @brief Show the form for one credential account
         * @param username Account name shown in the form and used by the password manager
         * @param title Human-readable purpose, e.g. "OpenRouter API key"
         * @return True when the form was opened
         */
        static bool show(std::string const & username, std::string const & title);

        /// @brief Close the form, discarding anything typed into it
        static void cancel();

        /**
         * @brief Take the credential submitted since the last call
         * @param outUsername Receives the username the form submitted
         * @param outApiKey Receives the secret, never logged
         * @return True when a credential is available
         */
        static bool takeResult(std::string & outUsername, std::string & outApiKey);
    };
} // namespace gladius::ui

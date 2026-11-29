#include "WebCredentialDialog.h"

#include <mutex>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace gladius::ui
{
#ifdef __EMSCRIPTEN__
    namespace
    {
        std::mutex g_credentialMutex;
        std::string g_pendingUsername;
        std::string g_resultUsername;
        std::string g_resultApiKey;
        bool g_resultReady = false;
    } // namespace

    extern "C"
    {
        /**
         * @brief Receives the credential the browser form submitted
         * @details The secret is copied into WASM memory for the active session. It is never
         *          written to the filesystem, the console, or any log; browser-managed copies
         *          are outside Gladius's zeroization guarantees.
         */
        EMSCRIPTEN_KEEPALIVE void gladiusOnCredentialResult(char const * username,
                                                            char const * apiKey)
        {
            if (username == nullptr || apiKey == nullptr)
            {
                return;
            }
            std::lock_guard<std::mutex> lock(g_credentialMutex);
            g_resultUsername = username;
            g_resultApiKey = apiKey;
            g_resultReady = !g_resultApiKey.empty();
        }
    }

    bool WebCredentialDialog::isAvailable() noexcept
    {
        return true;
    }

    bool WebCredentialDialog::show(std::string const & username, std::string const & title)
    {
        {
            std::lock_guard<std::mutex> lock(g_credentialMutex);
            g_pendingUsername = username;
            g_resultUsername.clear();
            g_resultApiKey.clear();
            g_resultReady = false;
        }
        int const opened = EM_ASM_INT({
            if (typeof window.gladiusShowCredentialForm !== 'function') {
                return 0;
            }
            return window.gladiusShowCredentialForm(UTF8ToString($0), UTF8ToString($1)) ? 1 : 0;
        },
                                      username.c_str(),
                                      title.c_str());
        return opened != 0;
    }

    void WebCredentialDialog::cancel()
    {
        {
            std::lock_guard<std::mutex> lock(g_credentialMutex);
            g_pendingUsername.clear();
            g_resultUsername.clear();
            g_resultApiKey.clear();
            g_resultReady = false;
        }
        EM_ASM({
            if (typeof window.gladiusHideCredentialForm === 'function') {
                window.gladiusHideCredentialForm();
            }
        });
    }

    bool WebCredentialDialog::takeResult(std::string & outUsername, std::string & outApiKey)
    {
        std::lock_guard<std::mutex> lock(g_credentialMutex);
        if (!g_resultReady)
        {
            return false;
        }
        // A result for another account belongs to a request that was already replaced.
        bool const matches = g_pendingUsername.empty() || g_pendingUsername == g_resultUsername;
        g_resultReady = false;
        if (!matches)
        {
            g_resultUsername.clear();
            g_resultApiKey.clear();
            return false;
        }
        outUsername = std::move(g_resultUsername);
        outApiKey = std::move(g_resultApiKey);
        g_resultUsername.clear();
        g_resultApiKey.clear();
        return true;
    }
#else
    bool WebCredentialDialog::isAvailable() noexcept
    {
        return false;
    }

    bool WebCredentialDialog::show(std::string const & username, std::string const & title)
    {
        (void) username;
        (void) title;
        return false;
    }

    void WebCredentialDialog::cancel()
    {
    }

    bool WebCredentialDialog::takeResult(std::string & outUsername, std::string & outApiKey)
    {
        (void) outUsername;
        (void) outApiKey;
        return false;
    }
#endif
} // namespace gladius::ui

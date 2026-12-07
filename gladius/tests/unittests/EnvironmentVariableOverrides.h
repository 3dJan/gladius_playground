#pragma once

#include <cstdlib>
#include <string>

namespace gladius::tests
{
    /// @brief Set an environment variable portably (setenv/unsetenv do not exist on Windows).
    inline void setEnvironmentVariable(std::string const & name, std::string const & value)
    {
#if defined(_WIN32)
        _putenv_s(name.c_str(), value.c_str());
#else
        ::setenv(name.c_str(), value.c_str(), 1);
#endif
    }

    /// @brief Remove an environment variable portably.
    inline void unsetEnvironmentVariable(std::string const & name)
    {
#if defined(_WIN32)
        _putenv_s(name.c_str(), "");
#else
        ::unsetenv(name.c_str());
#endif
    }
} // namespace gladius::tests
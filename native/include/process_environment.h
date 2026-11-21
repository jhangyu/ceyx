#pragma once

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace ceyx {

// The value of a process environment variable, or nullopt when it is not set.
// Every library-side environment read goes through here.
//
// WHY NOT std::getenv: on Windows the library is a DLL built with the static
// CRT (/MT), so it carries its own CRT environment copy, taken when the DLL
// loads. A host that sets a variable afterwards (_putenv_s, SetEnvironmentVariable)
// updates the process environment block, which std::getenv inside the DLL
// never sees. GetEnvironmentVariableA reads the process block itself, the
// same block getenv reads on every other platform. Same observable
// behaviour on every platform: the current process environment.
inline std::optional<std::string> process_environment_variable(const char *name) {
#if defined(_WIN32)
    std::string value;
    DWORD capacity = 0;  // first call asks for the size
    for (;;) {
        SetLastError(ERROR_SUCCESS);
        const DWORD result =
            GetEnvironmentVariableA(name, capacity ? value.data() : nullptr, capacity);
        if (result == 0) {
            const DWORD error = GetLastError();
            if (error == ERROR_ENVVAR_NOT_FOUND) return std::nullopt;
            if (error == ERROR_SUCCESS) return std::string();  // set and empty
            std::fprintf(stderr,
                         "process_environment_variable: GetEnvironmentVariableA(\"%s\") "
                         "failed with error %lu (expected success or ERROR_ENVVAR_NOT_FOUND)\n",
                         name, static_cast<unsigned long>(error));
            std::abort();
        }
        if (result < capacity) {  // fits: result is the length without the null
            value.resize(result);
            return value;
        }
        // result is the size needed, null included; the value may have grown
        // between calls, so ask again with the new size.
        capacity = result;
        value.resize(capacity);
    }
#else
    const char *value = std::getenv(name);
    if (value == nullptr) return std::nullopt;
    return std::string(value);
#endif
}

}  // namespace ceyx

// test_environment.h -- the one process-environment setter for test harnesses.
// POSIX setenv/unsetenv do not exist on Windows; _putenv_s updates both the CRT
// copy and the OS environment block, so the library under test (which reads the
// environment through either) sees the change on every platform.
#pragma once

#include <cstdlib>

namespace test_env {

inline void set(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

inline void unset(const char* name) {
#if defined(_WIN32)
    _putenv_s(name, "");  // an empty value removes the variable
#else
    unsetenv(name);
#endif
}

// Sets `name` only when it is not already present (setenv overwrite=0 semantics).
inline void set_if_unset(const char* name, const char* value) {
    if (std::getenv(name) == nullptr) set(name, value);
}

}  // namespace test_env

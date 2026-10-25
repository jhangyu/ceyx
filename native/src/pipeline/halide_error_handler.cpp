// halide_error_handler.cpp — Halide runtime errors become error codes.
//
// Halide's default error handler (halide_default_error) prints the message and
// calls abort(), so a GPU error (lost device, a submit the driver stopped, a
// failed allocation) or a CPU bounds error ended the whole app. Every Halide
// runtime entry and every AOT pipeline returns an error code after it reports
// the error, and ceyx already turns those codes into decode errors for the app
// (e.g. kRawErrKernelFailed). This handler prints the same message and
// returns, so those codes reach the caller.
//
// Installed once, when the library loads, through halide_set_error_handler —
// the one override mechanism Halide documents for AOT code on every platform
// (HalideRuntime.h: defining a strong halide_error needs weak linking, which
// Windows lacks). The library links one Halide runtime, so this one handler
// covers Metal, Vulkan and CPU pipelines.

#include "HalideRuntime.h"

#include <cstdio>

namespace {

constexpr size_t kErrorMessageCapacity = 4096;

void ceyx_halide_error(void *user_context, const char *message) {
    char line[kErrorMessageCapacity];
    std::snprintf(line, sizeof(line), "Error: %s", message);
    // halide_print reaches the platform's log (stderr, or logcat on Android).
    halide_print(user_context, line);
}

const bool kHalideErrorHandlerInstalled =
    (halide_set_error_handler(ceyx_halide_error), true);

}  // namespace

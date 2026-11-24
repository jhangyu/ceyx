// vulkan_engine_adapter.h — the OS adapter of Vulkan device selection that
// names the display engine's GPU adapter (vulkan_device_selection.cpp). Include
// after <vulkan/vulkan.h> (needs VK_LUID_SIZE). Vulkan legs only.
#pragma once

#include <cstdint>
#include <cstdio>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ceyx {

// The adapter the display engine renders with, which the decode device must
// equal: the display surface is created on the decode device's adapter and
// the engine opens it on its own (docs: Windows display design, risk R1).
// Windows: the Ceyx Flutter plugin (ceyx_plugin.dll) records the engine's DXGI
// adapter LUID at registration, before Dart loads this library. Elsewhere no
// engine adapter is published, so the selection has no requirement.
// False = no requirement (no plugin in the process: tests, command-line
// tools). An unknown LUID with the plugin present is not a free choice:
// *known is false and selection fails.
inline bool engine_adapter_luid(uint8_t luid_out[VK_LUID_SIZE], bool *known) {
#if defined(_WIN32)
    HMODULE plugin = GetModuleHandleW(L"ceyx_plugin.dll");
    if (plugin == nullptr) return false;
    using LuidFunction = bool (*)(uint8_t *);
    auto read_luid = reinterpret_cast<LuidFunction>(
        reinterpret_cast<void (*)()>(GetProcAddress(plugin, "CeyxDisplayEngineAdapterLuid")));
    *known = read_luid != nullptr && read_luid(luid_out);
    if (!*known) {
        std::fprintf(stderr,
                     "ceyx gpu: expected ceyx_plugin.dll to report the engine's adapter LUID "
                     "(CeyxDisplayEngineAdapterLuid), got %s; no Vulkan device is selected\n",
                     read_luid == nullptr ? "no such export" : "no LUID");
        std::fflush(stderr);
    }
    return true;
#else
    (void)luid_out;
    (void)known;
    return false;
#endif
}

}  // namespace ceyx

// test_vulkan_block_release.cpp -- the Halide Vulkan allocation pool returns
// its memory when it is done (halide_runtime_fork/vulkan_memory.h note 11).
//
// Through the runtime's own device_malloc / device_free on the selected
// Vulkan device, with mixed sizes:
//   decode active   after every free, at most one empty block of each memory
//                   kind remains (blocks <= live blocks + 1 per kind);
//   queue drained   halide_vulkan_set_decode_active(false) leaves no block;
//   decode idle     every free leaves no empty block at all.
// Metal has no pool (device_free releases the buffer at once): declared skip.
// No Vulkan device on this machine: declared skip.
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>

#include "HalideRuntime.h"
#include "test_report.h"

constexpr const char kReportPrefix[] = "VkBlockRelease";
constexpr int kSkipExitCode = 77;

#if defined(CEYX_HALIDE_VULKAN_BACKEND)

#include "HalideRuntimeVulkan.h"

extern "C" int halide_vulkan_set_decode_active(void *user_context, bool active);
extern "C" int halide_vulkan_debug_pool_census(void *user_context, uint64_t *blocks, uint64_t *empty_blocks,
                                               uint64_t *most_empty_blocks_of_one_kind);

namespace {

constexpr size_t kMiB = 1024 * 1024;
// Mixed sizes, so a freed region rarely fits the next request exactly.
constexpr size_t kSizesMiB[] = {1, 7, 3, 24, 2, 13, 5, 31, 4, 9};
constexpr int kCycles = 40;
constexpr size_t kLiveBuffers = 3;

struct DeviceBuffer {
    halide_dimension_t dim{};
    halide_buffer_t buf{};
};

bool device_malloc(DeviceBuffer *b, size_t bytes) {
    b->dim = halide_dimension_t(0, static_cast<int32_t>(bytes), 1);
    b->buf = halide_buffer_t{};
    b->buf.type = halide_type_t(halide_type_uint, 8);
    b->buf.dimensions = 1;
    b->buf.dim = &b->dim;
    return halide_device_malloc(nullptr, &b->buf, halide_vulkan_device_interface()) == 0;
}

struct Census {
    uint64_t blocks = 0;
    uint64_t empty = 0;
    uint64_t most_empty_of_one_kind = 0;
};

bool read_census(Census *c) {
    return halide_vulkan_debug_pool_census(nullptr, &c->blocks, &c->empty, &c->most_empty_of_one_kind) == 0;
}

std::string describe(const Census &c) {
    return "blocks=" + std::to_string(c.blocks) + " empty=" + std::to_string(c.empty) +
           " most_empty_of_one_kind=" + std::to_string(c.most_empty_of_one_kind);
}

// Allocates and frees kCycles mixed-size buffers, kLiveBuffers alive at a time.
// After every free: `ok(census)` must hold; the first violation is reported.
template <typename Predicate>
bool run_cycles(Predicate ok, std::string *detail) {
    std::deque<DeviceBuffer> live;
    bool passed = true;
    for (int cycle = 0; cycle < kCycles && passed; ++cycle) {
        live.emplace_back();
        const size_t bytes = kSizesMiB[cycle % (sizeof(kSizesMiB) / sizeof(kSizesMiB[0]))] * kMiB;
        if (!device_malloc(&live.back(), bytes)) {
            *detail = "halide_device_malloc of " + std::to_string(bytes) + " bytes failed at cycle " + std::to_string(cycle);
            live.pop_back();
            passed = false;
            break;
        }
        if (live.size() <= kLiveBuffers) continue;
        halide_device_free(nullptr, &live.front().buf);
        live.pop_front();
        Census c;
        if (!read_census(&c) || !ok(c)) {
            *detail = "cycle " + std::to_string(cycle) + ": " + describe(c);
            passed = false;
        }
    }
    while (!live.empty()) {
        halide_device_free(nullptr, &live.front().buf);
        live.pop_front();
    }
    return passed;
}

}  // namespace

int main() {
    // The first allocation creates the context; no device means nothing to test.
    DeviceBuffer probe;
    if (!device_malloc(&probe, kMiB)) {
        std::printf("[%s] SKIP: no Vulkan device (halide_device_malloc failed)\n", kReportPrefix);
        return kSkipExitCode;
    }
    halide_device_free(nullptr, &probe.buf);

    {
        halide_vulkan_set_decode_active(nullptr, true);
        std::string detail;
        const bool ok = run_cycles([](const Census &c) { return c.most_empty_of_one_kind <= 1; }, &detail);
        CHECK("active_keeps_at_most_one_empty_block_per_kind", ok, detail.c_str());
    }
    {
        const int rc = halide_vulkan_set_decode_active(nullptr, false);
        Census c;
        const bool read = read_census(&c);
        const std::string detail = "rc=" + std::to_string(rc) + " " + describe(c) + " (expected blocks=0)";
        CHECK("drain_releases_every_block", rc == 0 && read && c.blocks == 0, detail.c_str());
    }
    {
        std::string detail;
        const bool ok = run_cycles([](const Census &c) { return c.empty == 0; }, &detail);
        Census c;
        const bool read = read_census(&c);
        detail += " end: " + describe(c);
        CHECK("idle_free_leaves_no_empty_block", ok && read && c.blocks == 0, detail.c_str());
    }
    halide_device_release(nullptr, halide_vulkan_device_interface());
    return test_report::finish(kReportPrefix);
}

#else

int main() {
    std::printf("[%s] SKIP: not a Vulkan build; Halide's Metal runtime frees at device_free and keeps no pool\n",
                kReportPrefix);
    return kSkipExitCode;
}

#endif

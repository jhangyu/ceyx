// metal_command_buffer_status.cpp — see metal_command_buffer_status.h for the
// why.
//
// MECHANISM: Halide's Metal runtime declares its internal helpers WEAK; a
// strong definition compiled INTO libdng_decoder_native.dylib displaces the
// archive's weak one (the mechanism of dng_metal_context.cpp and
// metal_kernel_library_loader.cpp). Two are replaced (upstream bodies in
// src/runtime/metal.cpp of Halide v21.0.0; in v22.1.0 at metal.cpp:65 and :1098):
//   * add_command_buffer_completed_handler (metal.cpp:64-68), called by
//     halide_metal_run on the submitting thread just before commit
//     (metal.cpp:1014-1016). It adds Halide's handler unchanged, plus one of
//     ours that records the buffer's `error` and counts the buffer done.
//   * wait_until_completed (metal.cpp:241-245), the one GPU wait of the runtime:
//     device sync, copy to host/device, buffer copy and device release all
//     reach it through halide_metal_device_sync_internal (metal.cpp:701-714).
//     After the wait it blocks until every handler of this thread has run.
//
// WHY THE WAIT IS EXACT: dng_metal_context.cpp binds each thread to one serial
// MTLCommandQueue for the thread's life, and Halide commits the waited buffer
// on that queue after the thread's kernels, so when it completes every buffer
// this thread counted has completed too. Metal runs a completed handler for
// every committed buffer, failed ones included, but does not order the
// handlers against waitUntilCompleted returning — hence the condition
// variable, which the handlers signal (no timed wait).
//
// State is per submitting thread (std::this_thread id), so a failure is
// reported only to the thread whose kernel failed, also when two threads share
// a queue. The map and its mutex are intentionally leaked, like the queue
// pool's: Halide's Metal teardown runs from atexit, after function-local
// statics would be destroyed.

#if defined(__APPLE__)

#include "metal_command_buffer_status.h"

#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <objc/message.h>
#include <objc/runtime.h>

#include "HalideRuntime.h"
#include "HalideRuntimeMetal.h"
#include "gpu_capability.h"

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {
struct command_buffer_completed_handler_block_literal;
void add_command_buffer_completed_handler(halide_metal_command_buffer *command_buffer,
                                          command_buffer_completed_handler_block_literal *handler);
void wait_until_completed(halide_metal_command_buffer *buffer);
}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

namespace {

using MsgSendObject = void *(*)(void *, SEL);
using MsgSendConstCharPointer = const char *(*)(void *, SEL);
using MsgSendVoid = void (*)(void *, SEL);
using MsgSendAddHandler = void (*)(void *, SEL, void *);

struct ThreadState {
    int pending = 0;       // counted buffers whose handler has not run
    bool failed = false;   // a counted buffer completed with an error
    std::string message;   // the first such error, until taken
};

std::mutex &state_lock() {
    static std::mutex *m = new std::mutex();  // leaked on purpose
    return *m;
}

std::condition_variable &state_changed() {
    static std::condition_variable *cv = new std::condition_variable();  // leaked on purpose
    return *cv;
}

// Node addresses of an unordered_map are stable, so a handler may keep a
// ThreadState pointer. Entries live for the process (one per thread that ever
// submitted Metal work: the decode lanes).
std::unordered_map<std::thread::id, ThreadState> &states() {
    static auto *m = new std::unordered_map<std::thread::id, ThreadState>();  // leaked on purpose
    return *m;
}

// The error's localizedDescription, or a fixed text when it has none.
std::string error_text(void *error) {
    void *description = reinterpret_cast<MsgSendObject>(objc_msgSend)(
        error, sel_registerName("localizedDescription"));
    const char *text = description == nullptr
                           ? nullptr
                           : reinterpret_cast<MsgSendConstCharPointer>(objc_msgSend)(
                                 description, sel_registerName("UTF8String"));
    return text != nullptr ? text : "MTLCommandBuffer.error is set, no description";
}

// MTLCommandBufferErrorDeviceRemoved (Metal/MTLCommandBuffer.h): the Metal
// counterpart of VK_ERROR_DEVICE_LOST (gpu_capability.h DEVICE LOSS).
constexpr long kMetalCommandBufferErrorDeviceRemoved = 11;
using MsgSendLong = long (*)(void *, SEL);

bool is_device_removed(void *error) {
    void *domain = reinterpret_cast<MsgSendObject>(objc_msgSend)(error, sel_registerName("domain"));
    const char *domain_text = domain == nullptr
                                  ? nullptr
                                  : reinterpret_cast<MsgSendConstCharPointer>(objc_msgSend)(
                                        domain, sel_registerName("UTF8String"));
    return domain_text != nullptr && std::strcmp(domain_text, "MTLCommandBufferErrorDomain") == 0 &&
           reinterpret_cast<MsgSendLong>(objc_msgSend)(error, sel_registerName("code")) ==
               kMetalCommandBufferErrorDeviceRemoved;
}

}  // namespace

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {

void add_command_buffer_completed_handler(halide_metal_command_buffer *command_buffer,
                                          command_buffer_completed_handler_block_literal *handler) {
    ThreadState *state;
    {
        std::lock_guard<std::mutex> guard(state_lock());
        state = &states()[std::this_thread::get_id()];
        ++state->pending;
    }
    const SEL add = sel_registerName("addCompletedHandler:");
    // Halide's own handler first, unchanged (upstream body).
    reinterpret_cast<MsgSendAddHandler>(objc_msgSend)(command_buffer, add, handler);
    // Metal copies the block, so a stack block literal is valid here.
    void (^record)(void *) = ^(void *completed) {
        void *error = reinterpret_cast<MsgSendObject>(objc_msgSend)(completed, sel_registerName("error"));
        std::string text = error != nullptr ? error_text(error) : std::string();
        if (error != nullptr && is_device_removed(error)) {
            ceyx_gpu_device_mark_lost("metal:MTLCommandBufferErrorDeviceRemoved");
        }
        {
            std::lock_guard<std::mutex> guard(state_lock());
            if (error != nullptr && !state->failed) {
                state->failed = true;
                state->message = std::move(text);
            }
            --state->pending;
        }
        state_changed().notify_all();
    };
    reinterpret_cast<MsgSendAddHandler>(objc_msgSend)(command_buffer, add, reinterpret_cast<void *>(record));
}

void wait_until_completed(halide_metal_command_buffer *buffer) {
    reinterpret_cast<MsgSendVoid>(objc_msgSend)(buffer, sel_registerName("waitUntilCompleted"));
    std::unique_lock<std::mutex> guard(state_lock());
    auto it = states().find(std::this_thread::get_id());
    if (it == states().end()) return;  // this thread never submitted a kernel
    ThreadState &state = it->second;
    state_changed().wait(guard, [&state] { return state.pending == 0; });
}

}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

namespace ceyx {

int metal_take_command_buffer_failure(void *user_context) {
    if (ceyx_gpu_device_is_lost()) {
        halide_error(user_context, "Metal: the GPU device was lost earlier (MTLCommandBufferErrorDeviceRemoved); "
                                   "no GPU result is valid until the process restarts\n");
        return halide_error_code_device_run_failed;
    }
    std::string message;
    {
        std::lock_guard<std::mutex> guard(state_lock());
        auto it = states().find(std::this_thread::get_id());
        if (it == states().end() || !it->second.failed) return halide_error_code_success;
        it->second.failed = false;
        message.swap(it->second.message);
    }
    message.insert(0, "Metal command buffer failed: ");
    halide_error(user_context, message.c_str());
    return halide_error_code_device_run_failed;
}

}  // namespace ceyx

#endif  // __APPLE__

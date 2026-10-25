// metal_command_buffer_status.h — a failed Metal command buffer becomes an
// error code of the call that waited for it.
//
// WHY: Halide v21's Metal runtime commits kernels without waiting
// (halide_metal_run) and reads a command buffer's error only in a completion
// handler, which stores it in ONE process-wide status that the NEXT Metal
// entry on ANY thread returns, from its entry check, before it waits. So a
// fault in a decode's last kernel returned success to that decode (a wrong
// image, no error) and the code surfaced on an unrelated later call.
//
// WHAT THE TU DOES (metal_command_buffer_status.cpp): per submitting thread it
// counts the command buffers Halide gives a completion handler and records
// their errors; after every Halide GPU wait it blocks until this thread's
// handlers have run. The device-copy entries (dng_copy_lock.cpp) then return
// the recorded failure as halide_error_code_device_run_failed, reported through
// halide_error like every other runtime error. Vulkan needs none of this: its
// runtime waits on a fence per submit and returns the failure from the run.
//
// Apple-only, like dng_metal_context.cpp; elsewhere the TU compiles to nothing.

#ifndef METAL_COMMAND_BUFFER_STATUS_H
#define METAL_COMMAND_BUFFER_STATUS_H

namespace ceyx {

// Returns halide_error_code_success, or — once per failure — reports the
// calling thread's recorded command-buffer failure through halide_error and
// returns halide_error_code_device_run_failed. Never blocks on the GPU.
int metal_take_command_buffer_failure(void *user_context);

}  // namespace ceyx

#endif  // METAL_COMMAND_BUFFER_STATUS_H

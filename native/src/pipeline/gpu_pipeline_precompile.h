// gpu_pipeline_precompile.h — background compile of the GPU pipelines this
// device used before (user ruling 2026-11-22 "1a").
//
// WHY: the driver compiles a GPU pipeline (Vulkan vkCreateComputePipelines,
// Metal pipeline-state creation) the first time a decode dispatches it. With
// the driver caches cold (after an app update or a kernel change) that put
// single decodes over 1 s. Compiling every pipeline of the image instead took
// 26-36 s per cold phone and made the first decode slower, so only the
// pipelines this device used before are compiled, on ONE background thread.
//
// MECHANISM (one implementation on every backend):
//   * Identity. Every AOT pipeline registers its argv entry and metadata at
//     static initialization (the Halide-generated <name>.registration.cpp,
//     linked next to its archive by cmake/halide_aot.cmake). Once per process,
//     at the first device selection, each registered pipeline is called once as
//     an identification bounds query: its kernel-module creation reaches the
//     backend (Vulkan fork vk_compile_kernel_module, Metal
//     metal_kernel_library_loader.cpp) with the module's source pointer; the
//     backend asks ceyx_gpu_precompile_module_creating, which records
//     (source pointer -> pipeline name) and makes the backend create nothing.
//     The runtime reports that refused creation as an error; for the
//     identification loop only, a Halide error handler that takes the
//     identifying thread's messages (and passes every other thread's on to the
//     handler installed before) is installed, and a call that did not go as
//     expected has its messages printed.
//     A GPU pipeline is then keyed by (module source pointer, entry point name)
//     inside the process and by (pipeline name, entry point name) on disk.
//   * Used-pipeline list. <GPU pipeline cache path>.used-gpu-pipeline-groups,
//     the path of the backend's pipeline cache (ceyx_gpu_pipeline_cache_path;
//     no path = no list, as the cache then lives in memory only). Text: the
//     header line, then one "<group>\t<pipeline name>\t<entry point name>"
//     line per pipeline a process used; a group is the pipelines one process
//     used, in the order it first created them. Every successful decode-side
//     creation of a pipeline the process has not used yet appends its line
//     under the process's group. At load, of groups with equal sets of
//     pipelines only the newest stays, and only the newest 64 groups stay. A
//     line that
//     does not parse, names a pipeline this image does not link, or names an
//     entry point its module lacks is reported on stderr and dropped, and the
//     file is rewritten without it.
//   * Background compile. At the first device creation of the process,
//     gpu_pipeline_precompile_start reads the list, compiles its first line
//     (see EXIT) and starts ONE thread, which compiles right away (beside the
//     first decode's CPU work): first
//     the pipelines used together with the most common first pipeline of a
//     group (the predicted first request, which the decode creates itself),
//     then the rest, newest group first. When a
//     decode requests a pipeline (ceyx_gpu_precompile_wait), the pipelines
//     used together with it before move to the front, nearest after it in its
//     groups first, so the thread compiles what this decode needs next while
//     the decode works. Distance counts pipelines: the entry points of one
//     pipeline are requested within one call, so they share a distance and
//     the one with the most code goes first (ceyx_gpu_precompile_entry_code_bytes;
//     the decode creates the shorter ones itself meanwhile). For each pipeline the thread creates its kernel module
//     with a real bounds-query call when no decode created it yet, and has the
//     backend compile the entry point (ceyx_gpu_precompile_compile_entry).
//   * Decodes. Before creating a pipeline the backend calls
//     ceyx_gpu_precompile_wait: a pipeline the background thread is compiling
//     makes the decode wait for THAT pipeline only (its creation is then a
//     driver cache hit); a pipeline nobody compiles yet is claimed by the
//     decode; a pipeline whose background compile failed (reported on stderr)
//     is created by the decode as without the list.
//     ceyx_gpu_precompile_created reports the result.
//   * EXIT. Exit handlers run newest first, and the Mali compiler registers its
//     own shutdown at its first use, after ceyx's device release was
//     registered: an exit during a background compile tore the compiler down
//     under it (SIGSEGV / Scudo abort, docs STEP1-CRASH-GATE.md). The thread
//     therefore registers the stop with atexit right before every compile.
//     That cannot cover an exit during the compile that is the compiler's
//     first use (the driver registers its teardown inside it), so the first
//     listed compile (the line with the least code) runs on the selecting
//     thread inside gpu_pipeline_precompile_start, before the thread starts:
//     every background compile then has a stop registered after the driver's
//     teardown. That compile bypasses the persistent pipeline cache: a cache
//     hit never reaches the compiler, which then registered its teardown
//     (Adreno libllvm-qgl: about 80 exit handlers) during a later background
//     compile, after that compile's stop, and an exit inside that compile
//     crashed (SIGSEGV in libllvm-qgl). No thread-end hook joins the thread (a Windows DLL runs
//     thread-storage destructors under the loader lock).
//   * gpu_pipeline_precompile_stop (first step of the device-object release,
//     explicit and at exit) stops after the compile in flight and joins the
//     thread. The background compile runs once per process: after a device
//     release the persisted driver cache already holds what it compiled.
//     It allocates no device buffers, so the idle release has nothing of it.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ceyx {

// Called after every successful device selection. The first call of the
// process identifies the pipelines, reads the list and starts the thread;
// later calls only enable recording for the new device lifetime.
void gpu_pipeline_precompile_start();

// Stops the background thread after the compile in flight and joins it;
// forgets this device's modules and pipeline states.
void gpu_pipeline_precompile_stop();

}  // namespace ceyx

extern "C" {

// Backend side, at the start of a kernel-module creation (a compilation-cache
// miss) with the module source and its size in bytes. Returns 1 on an
// identification call: the backend then creates nothing and reports failure.
// Returns 0 otherwise.
int ceyx_gpu_precompile_module_creating(const void *module_source, size_t module_size);

// Backend side, defined by the linked GPU backend: the size in bytes of the
// code of one entry point inside a module source (Vulkan: that kernel's SPIR-V
// binary; Metal: that kernel's source text), the cost key of its compile. 0 =
// the module has no such entry point.
size_t ceyx_gpu_precompile_entry_code_bytes(const void *module_source, size_t module_size, const char *entry_name);

// Backend side, after a kernel module was created: the backend's module object
// (Vulkan compilation-cache entry, Metal library). It stays valid until the
// device is released, which stops the background thread first.
void ceyx_gpu_precompile_module_created(const void *module_source, void *module);

// Decode side, before the backend creates a pipeline: returns when the backend
// may create it (after waiting for a background compile of the same pipeline
// in flight). A failed background compile was reported on stderr and leaves
// the pipeline to this creation.
void ceyx_gpu_precompile_wait(const void *module_source, const char *entry_name);

// Decode side, after the creation a 0 from the wait allowed; created = 0 when
// it failed. A created pipeline not in the list is appended to it.
void ceyx_gpu_precompile_created(const void *module_source, const char *entry_name, int created);

// Backend side, defined by the linked GPU backend (Vulkan runtime fork,
// metal_kernel_library_loader.cpp): creates the pipeline of one entry point of
// a module, the way a decode's first creation does, and destroys it again
// (the driver keeps the compiled code in its cache). use_pipeline_cache = 0
// creates it without the backend's persistent pipeline cache, so the driver
// compiler runs even when the cache holds the pipeline (EXIT). Returns one of:
enum CeyxGpuPrecompileCompileResult {
  kCeyxGpuPrecompileCompiled = 0,
  kCeyxGpuPrecompileEntryAbsent = 1,           // the module has no such entry point (stale list line)
  kCeyxGpuPrecompileDependsOnDispatch = 2,     // pipeline needs the dispatch's constants; left to it
  kCeyxGpuPrecompileFailed = -1,               // error_text receives the failure
};
int ceyx_gpu_precompile_compile_entry(void *module, const char *entry_name, int use_pipeline_cache,
                                      char *error_text, size_t error_capacity);

// Backend side: copies the backend's effective pipeline cache file path into
// path (capacity bytes, NUL-terminated). Returns 1 when a path is set, 0 when
// the cache has no file (memory only or disabled), -1 when it does not fit.
int ceyx_gpu_pipeline_cache_path(char *path, size_t capacity);

}  // extern "C"

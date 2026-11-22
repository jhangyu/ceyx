// metal_pipeline_archive.cpp — MTLBinaryArchive persistence across launches,
// the Metal counterpart of the Vulkan runtime fork's VkPipelineCache
// persistence (native/halide_runtime_fork/dng_vk_pipeline_cache_persist.h).
//
// WHY: the metallibs (metal_kernel_library_loader.cpp) remove the source
// compile, but each kernel still needs its GPU binary. Halide (v21 and v22.1.0) creates a
// compute pipeline state on every halide_metal_run through the WEAK
// Halide::Runtime::Internal::Metal::new_compute_pipeline_state_with_function
// (runtime metal.cpp). With the OS Metal cache cold that backend compile
// costs up to ~500 ms per kernel (yuv420 output kernels).
//
// MECHANISM: this strong definition replaces it. With a cache path set (FFI
// dng_decoder_set_pipeline_cache_path, the same entry and app cache
// directory the Vulkan cache uses) the pipeline is created from a
// MTLComputePipelineDescriptor that lists one MTLBinaryArchive, first with
// MTLPipelineOptionFailOnBinaryArchiveMiss. A miss adds the function to the
// archive (compiling it once) and creates the pipeline from the archive. The
// archive is written to the path (atomically: <path>.tmp + rename) after
// warmup and when ceyx releases its device objects (explicit release and
// process exit) — the same save points as the Vulkan cache.
//
// Same as the Vulkan cache: no path = no persistence (plain pipeline
// creation, upstream behaviour); an unreadable or rejected archive file is
// replaced by an empty archive that the next save overwrites; cache I/O never
// fails a decode. Unlike the Vulkan cache, every rejection and save failure is
// printed to stderr unconditionally, not only with DNG_PIPELINE_VERBOSE=1.
// Status bitmask (dng_decoder_pipeline_cache_status), same bits as Vulkan:
//   1 = path set, 2 = archive object exists, 4 = archive was loaded from the
//   file this session, 8 = unsaved pipelines pending.
//
// Linked into every consumer of `halide_runtime` on the Metal backend as an
// INTERFACE source (cmake/halide_aot.cmake).
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <objc/message.h>
#include <objc/runtime.h>

#include "gpu_pipeline_precompile.h"

struct halide_metal_device;

// metal_kernel_library_loader.cpp: the module source pointer from the
// function's "ceyx:<pointer>" label.
extern "C" bool ceyx_metal_function_module_source(void *function, const void **module_source);

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {
struct mtl_function;
}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

namespace {

constexpr unsigned long kPipelineOptionNone = 0;
constexpr unsigned long kPipelineOptionFailOnBinaryArchiveMiss = 1ul << 2;  // MTLPipelineOption
constexpr int kStatusEnabled = 1;
constexpr int kStatusArchiveExists = 2;
constexpr int kStatusLoadedFromFile = 4;
constexpr int kStatusUnsavedPipelines = 8;

using MsgSendObject = void *(*)(void *, SEL);
using MsgSendObjectWithObject = void *(*)(void *, SEL, void *);
using MsgSendVoidWithObject = void (*)(void *, SEL, void *);
using MsgSendObjectWithObjectError = void *(*)(void *, SEL, void *, void **);
using MsgSendBoolWithObjectError = bool (*)(void *, SEL, void *, void **);
using MsgSendObjectWithCString = void *(*)(void *, SEL, const char *);
using MsgSendObjectsCount = void *(*)(void *, SEL, void *const *, unsigned long);
using MsgSendNewPipelineWithDescriptor = void *(*)(void *, SEL, void *, unsigned long, void *, void **);
using MsgSendConstCharPointer = const char *(*)(void *, SEL);

void *send(void *object, const char *selector) {
  return reinterpret_cast<MsgSendObject>(objc_msgSend)(object, sel_registerName(selector));
}

void release(void *object) {
  if (object != nullptr) send(object, "release");
}

void *new_object(const char *class_name) {
  return send(send(reinterpret_cast<void *>(objc_getClass(class_name)), "alloc"), "init");
}

// +1 retained NSURL for a file path.
void *new_file_url(const std::string &path) {
  void *string = reinterpret_cast<MsgSendObjectWithCString>(objc_msgSend)(
      send(reinterpret_cast<void *>(objc_getClass("NSString")), "alloc"),
      sel_registerName("initWithUTF8String:"), path.c_str());
  void *url = reinterpret_cast<MsgSendObjectWithObject>(objc_msgSend)(
      send(reinterpret_cast<void *>(objc_getClass("NSURL")), "alloc"),
      sel_registerName("initFileURLWithPath:"), string);
  release(string);
  return url;
}

const char *error_text(void *error) {
  if (error == nullptr) return "no error object";
  return reinterpret_cast<MsgSendConstCharPointer>(objc_msgSend)(
      send(error, "localizedDescription"), sel_registerName("UTF8String"));
}

// Archive state. One owner: every field is read and written under
// archive_mutex(). Leaked on purpose (used from exit handlers).
struct ArchiveState {
  std::string path;
  void *archive = nullptr;  // id<MTLBinaryArchive>, +1 retained
  void *device = nullptr;   // the device the archive was created against
  bool loaded_from_file = false;
  bool unsaved_pipelines = false;
};

std::mutex &archive_mutex() {
  static std::mutex &mutex = *new std::mutex();
  return mutex;
}

ArchiveState &state() {
  static ArchiveState &archive_state = *new ArchiveState();
  return archive_state;
}

void *new_archive(void *device, void *url, void **error) {
  void *descriptor = new_object("MTLBinaryArchiveDescriptor");
  reinterpret_cast<MsgSendVoidWithObject>(objc_msgSend)(descriptor, sel_registerName("setUrl:"), url);
  void *archive = reinterpret_cast<MsgSendObjectWithObjectError>(objc_msgSend)(
      device, sel_registerName("newBinaryArchiveWithDescriptor:error:"), descriptor, error);
  release(descriptor);
  return archive;
}

// Returns the archive for `device`, creating or loading it; nullptr without a
// path. Caller holds archive_mutex().
void *acquire_archive_locked(void *device) {
  ArchiveState &current = state();
  if (current.path.empty()) return nullptr;
  if (current.archive != nullptr && current.device == device) return current.archive;
  release(current.archive);
  current = ArchiveState{current.path};
  void *error = nullptr;
  void *archive = nullptr;
  if (FILE *file = std::fopen(current.path.c_str(), "rb")) {
    std::fclose(file);
    void *url = new_file_url(current.path);
    archive = new_archive(device, url, &error);
    release(url);
    if (archive == nullptr) {
      std::fprintf(stderr,
                   "[MetalPipelineArchive] rejected archive file %s (%s); starting with an "
                   "empty archive that the next save replaces\n",
                   current.path.c_str(), error_text(error));
    }
  }
  current.loaded_from_file = archive != nullptr;
  if (archive == nullptr) {
    archive = new_archive(device, nullptr, &error);
    if (archive == nullptr) {
      std::fprintf(stderr,
                   "[MetalPipelineArchive] could not create an empty archive (%s); pipelines "
                   "are created without persistence this session\n",
                   error_text(error));
      return nullptr;
    }
  }
  current.archive = archive;
  current.device = device;
  return archive;
}

void *new_pipeline(void *device, void *descriptor, unsigned long options, void **error) {
  return reinterpret_cast<MsgSendNewPipelineWithDescriptor>(objc_msgSend)(
      device, sel_registerName("newComputePipelineStateWithDescriptor:options:reflection:error:"),
      descriptor, options, nullptr, error);
}

// Caller holds archive_mutex().
int save_locked() {
  ArchiveState &current = state();
  if (!current.unsaved_pipelines || current.archive == nullptr) return 0;
  const std::string temporary_path = current.path + ".tmp";
  void *url = new_file_url(temporary_path);
  void *error = nullptr;
  const bool written = reinterpret_cast<MsgSendBoolWithObjectError>(objc_msgSend)(
      current.archive, sel_registerName("serializeToURL:error:"), url, &error);
  release(url);
  if (!written || std::rename(temporary_path.c_str(), current.path.c_str()) != 0) {
    std::fprintf(stderr, "[MetalPipelineArchive] save to %s failed (%s); decode unaffected\n",
                 current.path.c_str(), written ? "rename failed" : error_text(error));
    std::remove(temporary_path.c_str());
    return -1;
  }
  current.unsaved_pipelines = false;
  return 0;
}

}  // namespace

extern "C" int dng_metal_pipeline_cache_set_path(const char *path) {
  std::lock_guard<std::mutex> lock(archive_mutex());
  ArchiveState &current = state();
  release(current.archive);
  current = ArchiveState{path != nullptr ? path : ""};
  return 0;
}

extern "C" int dng_metal_pipeline_cache_save(void) {
  std::lock_guard<std::mutex> lock(archive_mutex());
  return save_locked();
}

static int status_locked() {  // Caller holds archive_mutex().
  const ArchiveState &current = state();
  return (current.path.empty() ? 0 : kStatusEnabled) |
         (current.archive != nullptr ? kStatusArchiveExists : 0) |
         (current.loaded_from_file ? kStatusLoadedFromFile : 0) |
         (current.unsaved_pipelines ? kStatusUnsavedPipelines : 0);
}

extern "C" int dng_metal_pipeline_cache_status(void) {
  std::lock_guard<std::mutex> lock(archive_mutex());
  return status_locked();
}

// Loads (or creates) the archive for `device` now instead of at the first
// pipeline creation, so the warmup can read bit 4 before any dispatch — the
// counterpart of dng_vk_pipeline_cache_prepare. `device` is the process
// Metal device (the one halide_metal_acquire_context hands Halide); nullptr
// (no device) leaves the archive untouched. Returns the status bitmask.
extern "C" int dng_metal_pipeline_cache_prepare(void *device) {
  std::lock_guard<std::mutex> lock(archive_mutex());
  if (device != nullptr) (void)acquire_archive_locked(device);
  return status_locked();
}

// The used-pipeline list of the background pipeline compile lives next to the
// archive file (gpu_pipeline_precompile.h). 1 = copied, 0 = no path, -1 = longer
// than capacity.
extern "C" int ceyx_gpu_pipeline_cache_path(char *path, size_t capacity) {
  std::lock_guard<std::mutex> lock(archive_mutex());
  const std::string &current_path = state().path;
  if (current_path.empty()) return 0;
  if (current_path.size() >= capacity) return -1;
  std::memcpy(path, current_path.c_str(), current_path.size() + 1);
  return 1;
}

namespace {

void *create_pipeline_state(halide_metal_device *device, void *function) {
  void *error = nullptr;
  // ponytail: with an archive, one lock covers its lookups and additions
  // (warm creation costs well under 1 ms); per-function locking only if
  // lanes contend. Without one, pipelines compile outside the lock.
  std::unique_lock<std::mutex> lock(archive_mutex());
  void *archive = acquire_archive_locked(device);
  void *pipeline = nullptr;
  if (archive == nullptr) {
    lock.unlock();
    pipeline = reinterpret_cast<MsgSendObjectWithObjectError>(objc_msgSend)(
        device, sel_registerName("newComputePipelineStateWithFunction:error:"), function, &error);
  } else {
    void *descriptor = new_object("MTLComputePipelineDescriptor");
    reinterpret_cast<MsgSendVoidWithObject>(objc_msgSend)(
        descriptor, sel_registerName("setComputeFunction:"), function);
    void *archives = reinterpret_cast<MsgSendObjectsCount>(objc_msgSend)(
        send(reinterpret_cast<void *>(objc_getClass("NSArray")), "alloc"),
        sel_registerName("initWithObjects:count:"), &archive, 1);
    reinterpret_cast<MsgSendVoidWithObject>(objc_msgSend)(
        descriptor, sel_registerName("setBinaryArchives:"), archives);
    release(archives);
    pipeline = new_pipeline(device, descriptor, kPipelineOptionFailOnBinaryArchiveMiss, &error);
    if (pipeline == nullptr) {
      // Miss: compile the function into the archive once, then create from it.
      if (reinterpret_cast<MsgSendBoolWithObjectError>(objc_msgSend)(
              archive, sel_registerName("addComputePipelineFunctionsWithDescriptor:error:"),
              descriptor, &error)) {
        state().unsaved_pipelines = true;
      } else {
        std::fprintf(stderr,
                     "[MetalPipelineArchive] adding a pipeline to the archive failed (%s); "
                     "it is compiled without persistence\n",
                     error_text(error));
      }
      pipeline = new_pipeline(device, descriptor, kPipelineOptionNone, &error);
    }
    release(descriptor);
  }
  if (pipeline == nullptr) {
    std::fprintf(stderr, "[MetalPipelineArchive] compute pipeline creation failed: %s\n",
                 error_text(error));
  }
  return pipeline;
}

}  // namespace

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {

void *new_compute_pipeline_state_with_function(halide_metal_device *device, mtl_function *function) {
  // Background pipeline compile (gpu_pipeline_precompile.h): wait for this
  // function's background compile if one is in flight, fail with its error if
  // it failed, then create (a compiler cache hit after a background compile).
  const void *module_source = nullptr;
  if (!ceyx_metal_function_module_source(function, &module_source)) return nullptr;
  const char *entry_name = reinterpret_cast<MsgSendConstCharPointer>(objc_msgSend)(
      send(function, "name"), sel_registerName("UTF8String"));
  char precompile_error[512];
  if (ceyx_gpu_precompile_wait(module_source, entry_name, precompile_error, sizeof(precompile_error)) != 0) {
    std::fprintf(stderr, "[MetalPipelineArchive] %s\n", precompile_error);
    return nullptr;
  }
  void *pipeline = create_pipeline_state(device, function);
  ceyx_gpu_precompile_created(module_source, entry_name, pipeline != nullptr ? 1 : 0);
  return pipeline;
}

}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

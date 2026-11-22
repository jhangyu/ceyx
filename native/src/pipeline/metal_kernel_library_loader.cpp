// metal_kernel_library_loader.cpp — loads Halide's Metal kernel modules from
// metallibs precompiled at build time, instead of compiling Metal source.
//
// MECHANISM: Halide's Metal runtime (v21 and v22.1.0, src/runtime/metal.cpp,
// halide_metal_initialize_kernels) builds each AOT pipeline's MTLLibrary by
// calling Halide::Runtime::Internal::Metal::new_library_with_source, a WEAK
// definition in the generated runtime object, which compiles the module's
// source with newLibraryWithSource:options:error:. With the macOS Metal cache
// cold that compile costs hundreds of milliseconds to seconds per decode route.
// This strong definition replaces it (the same strong-over-weak override
// dng_metal_context.cpp uses): it looks the source up in the table that
// native/scripts/build_metal_kernel_libraries.py generated from the very
// archives this image links, and creates the library with
// newLibraryWithData:error:. The runtime's own caching, locking and release
// of the returned (+1 retained) library are unchanged.
//
// There is no source-compilation fallback: a module with no precompiled
// metallib is a build defect, reported on stderr, and the returned nullptr
// makes halide_metal_initialize_kernels fail the decode.
//
// Background pipeline compile (gpu_pipeline_precompile.h), Metal side: the
// library creation asks ceyx_gpu_precompile_module_creating first (an
// identification call creates nothing) and reports the created library. Every
// library gets the label "ceyx:<module source pointer>" and every function
// created from it (new_function_with_name below) copies that label, so the
// pipeline-state creation (metal_pipeline_archive.cpp) finds the function's
// module through ceyx_metal_function_module_source.
// ceyx_gpu_precompile_compile_entry creates one function's pipeline state.
//
// Linked into every consumer of the `halide_runtime` target on the Metal
// backend as an INTERFACE source (cmake/halide_aot.cmake), so no image that
// runs Metal AOT kernels can miss it.
#include "metal_kernel_libraries.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "gpu_pipeline_precompile.h"

#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>

struct halide_metal_device;

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {
struct mtl_library;
struct mtl_function;
}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

namespace {

constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001b3ull;

uint64_t fnv1a_64(const char *data, size_t size) {
  uint64_t value = kFnvOffsetBasis;
  for (size_t index = 0; index < size; ++index) {
    value = (value ^ static_cast<unsigned char>(data[index])) * kFnvPrime;
  }
  return value;
}

const MetalKernelLibrary *find_library(const char *source, size_t source_size) {
  const uint64_t source_hash = fnv1a_64(source, source_size);
  for (size_t index = 0; index < ceyx_metal_kernel_library_count; ++index) {
    const MetalKernelLibrary &entry = ceyx_metal_kernel_libraries[index];
    if (entry.source_hash == source_hash && entry.source_size == source_size) return &entry;
  }
  std::fprintf(stderr,
               "[MetalKernelLibrary] no precompiled metallib for kernel source hash=0x%016llx "
               "size=%zu (table has %zu entries built from the linked AOT archives); "
               "the build's metallib table is stale or incomplete\n",
               static_cast<unsigned long long>(source_hash), source_size,
               ceyx_metal_kernel_library_count);
  return nullptr;
}

using MsgSendNewLibraryWithData = void *(*)(void *, SEL, dispatch_data_t, void **);
using MsgSendObject = void *(*)(void *, SEL);
using MsgSendConstCharPointer = const char *(*)(void *, SEL);
using MsgSendVoidWithObject = void (*)(void *, SEL, void *);
using MsgSendObjectWithObject = void *(*)(void *, SEL, void *);
using MsgSendObjectWithObjectError = void *(*)(void *, SEL, void *, void **);
using MsgSendInitWithBytes = void *(*)(void *, SEL, const void *, unsigned long, unsigned long);

constexpr unsigned long kUtf8StringEncoding = 4;  // NSUTF8StringEncoding
constexpr char kModuleLabelPrefix[] = "ceyx:";
constexpr size_t kModuleLabelPrefixLength = sizeof(kModuleLabelPrefix) - 1;

void *send(void *object, const char *selector) {
  return reinterpret_cast<MsgSendObject>(objc_msgSend)(object, sel_registerName(selector));
}

void release(void *object) {
  if (object != nullptr) send(object, "release");
}

const char *utf8(void *string) {
  return string == nullptr
             ? nullptr
             : reinterpret_cast<MsgSendConstCharPointer>(objc_msgSend)(string, sel_registerName("UTF8String"));
}

// +1 retained NSString of `size` UTF-8 bytes.
void *new_string(const char *text, size_t size) {
  return reinterpret_cast<MsgSendInitWithBytes>(objc_msgSend)(
      send(reinterpret_cast<void *>(objc_getClass("NSString")), "alloc"),
      sel_registerName("initWithBytes:length:encoding:"), text, size, kUtf8StringEncoding);
}

void set_label(void *object, void *label) {
  reinterpret_cast<MsgSendVoidWithObject>(objc_msgSend)(object, sel_registerName("setLabel:"), label);
}

const char *error_description(void *error) {
  return error == nullptr ? "unknown error" : utf8(send(error, "localizedDescription"));
}

}  // namespace

// Called by metal_pipeline_archive.cpp before creating a pipeline state: the
// module source pointer from the function's "ceyx:<pointer>" label (copied
// from its library by new_function_with_name below). False, with a stderr
// line, for a function without that label: a library that did not come from
// this loader.
extern "C" bool ceyx_metal_function_module_source(void *function, const void **module_source) {
  const char *label = utf8(send(function, "label"));
  if (label != nullptr && std::strncmp(label, kModuleLabelPrefix, kModuleLabelPrefixLength) == 0) {
    char *end = nullptr;
    const unsigned long long value = std::strtoull(label + kModuleLabelPrefixLength, &end, 16);
    if (end != label + kModuleLabelPrefixLength && *end == '\0') {
      *module_source = reinterpret_cast<const void *>(static_cast<uintptr_t>(value));
      return true;
    }
  }
  std::fprintf(stderr,
               "[MetalKernelLibrary] function %s has label \"%s\", expected \"%s<module source pointer>\" "
               "from metal_kernel_library_loader.cpp\n",
               utf8(send(function, "name")), label == nullptr ? "(none)" : label, kModuleLabelPrefix);
  return false;
}

// Background side (gpu_pipeline_precompile.h): a pipeline state for one
// function of a library. Plain creation outside the pipeline archive's lock,
// so decodes never wait behind it; it fills the OS Metal compiler cache that
// the decode's own creation then hits.
// Compile cost key (gpu_pipeline_precompile.h): the source text of one kernel,
// from its "kernel void <name>(" to the next kernel's or the module's end.
extern "C" size_t ceyx_gpu_precompile_entry_code_bytes(const void *module_source, size_t module_size,
                                                       const char *entry_name) {
  static constexpr char kKernelPrefix[] = "kernel void ";
  const std::string_view source(static_cast<const char *>(module_source), module_size);
  const std::string signature = std::string(kKernelPrefix) + entry_name + "(";
  const size_t start = source.find(signature);
  if (start == std::string_view::npos) return 0;
  const size_t next = source.find(kKernelPrefix, start + signature.size());
  return (next == std::string_view::npos ? source.size() : next) - start;
}

// use_pipeline_cache has nothing to select here: this creation never reads a
// pipeline archive, so the compiler service always compiles it (or answers
// from the system's own shader cache).
extern "C" int ceyx_gpu_precompile_compile_entry(void *module, const char *entry_name, int use_pipeline_cache,
                                                 char *error_text, size_t error_capacity) {
  (void)use_pipeline_cache;
  void *name = new_string(entry_name, std::strlen(entry_name));
  void *function = reinterpret_cast<MsgSendObjectWithObject>(objc_msgSend)(
      module, sel_registerName("newFunctionWithName:"), name);
  release(name);
  if (function == nullptr) return kCeyxGpuPrecompileEntryAbsent;
  void *error = nullptr;
  void *pipeline = reinterpret_cast<MsgSendObjectWithObjectError>(objc_msgSend)(
      send(module, "device"), sel_registerName("newComputePipelineStateWithFunction:error:"), function, &error);
  release(function);
  if (pipeline == nullptr) {
    std::snprintf(error_text, error_capacity, "newComputePipelineStateWithFunction failed: %s",
                  error_description(error));
    return kCeyxGpuPrecompileFailed;
  }
  release(pipeline);
  return kCeyxGpuPrecompileCompiled;
}

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {

void *new_library_with_source(halide_metal_device *device, const char *source, size_t source_size) {
  // An identification call creates nothing (gpu_pipeline_precompile.h).
  if (ceyx_gpu_precompile_module_creating(source, source_size) != 0) return nullptr;
  const MetalKernelLibrary *entry = find_library(source, source_size);
  if (entry == nullptr) return nullptr;
  // DISPATCH_DATA_DESTRUCTOR_DEFAULT copies the bytes, so the dispatch data
  // never refers to the table's storage.
  dispatch_data_t data = dispatch_data_create(entry->metallib, entry->metallib_size, nullptr,
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  void *error = nullptr;
  void *library = reinterpret_cast<MsgSendNewLibraryWithData>(objc_msgSend)(
      device, sel_registerName("newLibraryWithData:error:"), data, &error);
  dispatch_release(data);
  if (library == nullptr) {
    const char *description = "unknown error";
    if (error != nullptr) {
      void *text = reinterpret_cast<MsgSendObject>(objc_msgSend)(
          error, sel_registerName("localizedDescription"));
      description = reinterpret_cast<MsgSendConstCharPointer>(objc_msgSend)(
          text, sel_registerName("UTF8String"));
    }
    std::fprintf(stderr,
                 "[MetalKernelLibrary] newLibraryWithData failed for kernel source hash=0x%016llx "
                 "(metallib %zu bytes): %s\n",
                 static_cast<unsigned long long>(entry->source_hash), entry->metallib_size,
                 description);
    return nullptr;
  }
  char label_text[sizeof(kModuleLabelPrefix) + 16];
  const int label_size = std::snprintf(label_text, sizeof(label_text), "%s%016llx", kModuleLabelPrefix,
                                       static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(source)));
  void *label = new_string(label_text, static_cast<size_t>(label_size));
  set_label(library, label);
  release(label);
  ceyx_gpu_precompile_module_created(source, library);
  return library;
}

// Replaces the runtime's WEAK definition (the same newFunctionWithName: call)
// and copies the library's "ceyx:<module source pointer>" label to the function.
mtl_function *new_function_with_name(mtl_library *library, const char *name, size_t name_length) {
  void *name_string = new_string(name, name_length);
  void *function = reinterpret_cast<MsgSendObjectWithObject>(objc_msgSend)(
      library, sel_registerName("newFunctionWithName:"), name_string);
  release(name_string);
  if (function != nullptr) set_label(function, send(library, "label"));
  return static_cast<mtl_function *>(function);
}

}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

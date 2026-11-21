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
// Linked into every consumer of the `halide_runtime` target on the Metal
// backend as an INTERFACE source (cmake/halide_aot.cmake), so no image that
// runs Metal AOT kernels can miss it.
#include "metal_kernel_libraries.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>

#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>

struct halide_metal_device;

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

}  // namespace

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Metal {

void *new_library_with_source(halide_metal_device *device, const char *source, size_t source_size) {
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
  }
  return library;
}

}  // namespace Metal
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

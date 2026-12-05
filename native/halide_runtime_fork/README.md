# Halide Vulkan runtime fork

## What this is

A fork of the Halide **v22.1.0** Vulkan runtime module. It is the only Vulkan
module in every Vulkan build (Windows, Linux, Android). It adds:

1. **Concurrent decodes.** Upstream serializes all Vulkan work: one `VkQueue`,
   a process-wide lock held from `halide_vulkan_acquire_context` to
   `halide_vulkan_release_context`, and `vkQueueWaitIdle` after every submit.
   The fork runs each Halide call on a *decode lane* (`vulkan_context.h`): a
   queue (up to 16 from the compute family, shared round-robin when the device
   has fewer), a fence, and per-lane kernel state (descriptor pool/set, compute
   pipeline, scalar-argument buffer — `vulkan_resources.h`). A call submits on
   its lane queue under a short per-queue lock and waits on its own fence.
   The context lock guards creation/destruction only; the memory allocator has
   its own mutex and maps blocks with a reference count (`vulkan_memory.h`).
   Every call stays blocking, so callers see the same ordering as before.
2. **A working buffer-wrap entry.** Upstream `halide_vulkan_wrap_vk_buffer`
   stores the raw `VkBuffer` in `buf->device`, which every consumer reads as a
   `MemoryRegion *`. The fork builds a real external region; run, copies,
   crops, `halide_vulkan_get_vk_buffer` and detach work on it. The caller owns
   the `VkBuffer` (create it on the runtime's `VkDevice`, from
   `halide_vulkan_acquire_context`; it must cover `buf->size_in_bytes()`).
3. **VkPipelineCache persistence across launches** (`dng_vk_pipeline_cache_persist.h`),
   inert unless a cache path is set (see Switches).
4. **Device pick by UUID**: `halide_vulkan_set_device_uuid(const uint8_t *uuid)`
   selects the physical device whose `VkPhysicalDeviceIDProperties::deviceUUID`
   (16 bytes) matches; the UUID is stable across `VkInstance`s, enumeration
   order is not (no match = context creation fails; `nullptr` = stock
   type-string selection). **External-memory device extensions**
   (`VK_KHR_external_memory`, `_fd`, `_win32`,
   `VK_ANDROID_external_memory_android_hardware_buffer`,
   `VK_EXT_queue_family_foreign`) are in the optional list, so display
   surfaces can live on Halide's `VkDevice`; unsupported names are skipped.
   Both in `vulkan_extensions.h` (patched copy).
5. Two upstream bug fixes met on the way: `vk_destroy_context` destroyed the
   allocator before the debug messenger that reads it (use-after-free at
   device release), and `vk_setup_compute_pipeline` ignored its output
   parameter.
6. **Exit release ordered before the driver's teardown.** Upstream's
   `halide_vulkan_cleanup` destructor called `vkDestroyDevice` during process
   teardown, after the driver could already have destroyed its own statics
   (Mali on Android 16 aborts: "pthread_mutex_lock called on a destroyed
   mutex"; Halide issue 8497, closed upstream with no runtime change). The fork
   deletes it and registers `halide_vulkan_release_at_exit` with `atexit` once,
   right after the first context creation. Exit handlers run in reverse order of
   registration, so the release runs before the driver's statics are destroyed,
   and an earlier-registered host handler (`atexit(ceyx_native_release_gpu)`)
   then finds no context and makes no driver call. ceyx's own objects on the
   device (arena lanes, parameter cache) are released first on both paths:
   by `dng_halide_release_device` and by an exit handler registered right
   after device selection, so it runs before this one. Explicit release
   (`ceyx_native_release_gpu` -> `halide_device_release`) is unchanged.
   This ordering holds where atexit runs at `exit()`: an executable or an ELF
   shared library. In the Windows DLL built with the static CRT (/MT), atexit
   handlers registered inside the DLL run at its `DLL_PROCESS_DETACH`, after
   the Vulkan driver DLL has already been detached (Intel igvk64.dll then fails
   fast with 0xC0000409). The handlers are therefore a safety net, and the host
   owns the release: it calls `ceyx_native_release_gpu` itself (raw_ffi_api.h).
7. **No zero-fill of new device buffers** (`fb5da44c`, `vulkan.cpp` header note 8).
   Upstream records a `vkCmdFillBuffer` per allocation, also when it reuses a
   region. The fork leaves device memory uninitialized, as Metal and CPU do:
   Halide writes every intermediate before reading it.
8. **Device-to-host staging in cached memory** (`267fedfe`, `vulkan.cpp` header
   note 9, `vulkan_memory.h` notes 6 and 7). Staging memory takes a
   `HOST_CACHED` type wherever the device exposes one, and device-to-host
   staging is read after `vkInvalidateMappedMemoryRanges`.
9. **Nested crop offset** (`vulkan_memory.h` note 9). A crop of a crop adds
   its offset to the source crop's indexing offset, not the owner's (upstream
   addresses a nested crop at the wrong elements). Upstream v22 fixed the
   other v21 crop bug, release of a crop freeing the live owner (Halide #9237).
10. **Exact-span bindings** (`vulkan_resources.h` note 8). Each storage buffer
   binds only the bytes its dims address, from its crop offset, so a segmented
   dispatch stays inside `maxStorageBufferRange`. Upstream v22 binds the whole
   buffer and passes crops as element index offsets (Halide #8954); the fork
   keeps that kernel interface and passes only the part of the crop offset
   below `minStorageBufferOffsetAlignment`.
11. **Shader modules on first use** (`vulkan_resources.h` note 10, `vulkan.cpp`
   note 14). Upstream creates the shader module of every kernel of a pipeline
   when its kernels are initialized; the fork creates a kernel's module the
   first time a dispatch or the background compile asks for its entry point,
   so a process pays only for the kernels it runs.
12. **Release when done** (`vulkan_memory.h` note 11, `internal/block_allocator.h`,
   `vulkan.cpp` note 15). Upstream keeps every freed region in its block and
   frees a block's `VkDeviceMemory` only in `collect()`, which ceyx reached only
   from the idle funnel, so the pool grew while decodes kept coming. The fork:
   - destroys a block at the free that leaves it with no reserved bytes
     (release, reclaim and crop release alike). While a decode waits for or
     holds a decode slot, the largest empty block of each memory kind (usage,
     caching, visibility) is kept for it;
   - frees that kept block when the decode queue drains: the decode slot pool
     (`src/pipeline/decode_context.h`, which every decode entry passes through,
     display-surface decodes included) reports the first waiting decode and the
     last finished one to `halide_vulkan_set_decode_active` (through
     `dng_halide_set_decode_active`); a state event, no timer;
   - merges the free regions of every suitable block before it creates a new
     block, and destroys the empty blocks of the request's kind (none can hold
     it) before the new block is allocated. Upstream merged only the best-fit
     block.
   `halide_vulkan_debug_pool_census` reports the block counts for
   `tests/test_vulkan_block_release.cpp`. Metal needs no counterpart: its
   `device_free` releases the buffer at once.

## Provenance & layout

| Path | Status |
|---|---|
| `upstream/**` | **Pristine** Halide v22.1.0 `src/runtime` sources (include closure of `vulkan.cpp`, fetched from `https://github.com/halide/Halide/tree/v22.1.0/src/runtime` by `scripts/fetch_halide_runtime.sh` — see `third_party/halide/VERSION` for the vendor pin). Never edit. |
| `vulkan.cpp` | Patched copy of `upstream/vulkan.cpp`. |
| `vulkan_context.h` | Patched copy of `upstream/vulkan_context.h` (lanes, multi-queue device, submit helper). |
| `vulkan_memory.h` | Patched copy of `upstream/vulkan_memory.h` (allocator mutex, refcounted block mapping, external regions). |
| `vulkan_extensions.h` | Patched copy of `upstream/vulkan_extensions.h` (device index entry, external-memory extensions). |
| `vulkan_internal.h` | Patched copy of `upstream/vulkan_internal.h` (declarations only). |
| `vulkan_resources.h` | Patched copy of `upstream/vulkan_resources.h` (per-lane kernel state, pipeline cache use). |
| `internal/block_allocator.h` | Patched copy of `upstream/internal/block_allocator.h` (empty-block release, collect before grow, census). `vulkan_memory.h` fails the build (`#error`) if the upstream copy won. |
| `dng_vk_pipeline_cache_persist.h` | **New file** — pipeline-cache persistence logic. |

Every changed hunk is tagged `[CEYX-FORK]`; each patched file's header comment
lists its changes. `diff upstream/<file> <file>` is the whole delta of a file.
Quoted includes resolve to this directory first (patched files), then
`-I upstream/`. `upstream/vulkan_extensions.h` includes `"vulkan_internal.h"`
from its own directory, so `vulkan_context.h` includes this directory's copy
first and `vulkan.cpp` fails the build (`#error`) if the upstream copy won.

## How it is linked

`cmake/halide_aot.cmake` generates the Halide runtime as an **object**, for the
AOT target with its Vulkan features removed (`-vulkan`, `-vk_int*`), so the
generated runtime contains no Vulkan module. The `halide_runtime` static
library is that object plus `vulkan.cpp` whenever the AOT target uses the
Vulkan backend; every consumer links the `halide_runtime` target. There is no
symbol override, no object weakening and exactly one copy of every Vulkan
symbol and global. The allocation-pool constructor is the upstream one.
In a two-stage cross build, stage 1 emits the runtime object and stage 2
compiles the fork with the target toolchain.

## Switches

- **Runtime**: the pipeline cache is on by default. It persists to the file
  set via FFI `dng_decoder_set_pipeline_cache_path()` / `dng_vk_pipeline_cache_set_path()`
  (the plugin passes its application cache directory at load) or env
  `DNG_VK_PIPELINE_CACHE_PATH`; with neither it lives in memory only.
  Env `DNG_VK_PIPELINE_CACHE=0` turns it off. Verbose evidence lines (`[VkPCache] ...`) require
  `DNG_PIPELINE_VERBOSE=1`.
- **Prewarm skip (user-approved)**: on a validated cross-launch cache HIT
  (status bit 4), `dng_pipeline_warmup_for_size` skips the full-size S3/S4
  prewarm dispatches (via `dng_vk_pipeline_cache_prepare()`).
  `DNG_VK_SKIP_PREWARM_ON_HIT=0` restores the full prewarm while keeping the
  cache active.

## Invalidation & corruption safety (pipeline cache)

Cache file = envelope header (magic `DNGVKPC1`, version,
vendorID/deviceID/driverVersion/pipelineCacheUUID, payload size, FNV-1a 64
hash) + `vkGetPipelineCacheData` payload. Any mismatch/truncation ⇒ silent
empty-cache fallback. Writes are atomic (`<path>.tmp` + a replace-existing rename: `rename` on POSIX, `MoveFileExA` with `MOVEFILE_REPLACE_EXISTING` on Windows, where CRT `rename` fails on an existing target). Cache
failure can never fail a decode: pipeline creation retries with
`VK_NULL_HANDLE` on any cache-path error.

## Re-applying on a Halide upgrade

1. Re-fetch `upstream/` with `scripts/fetch_halide_runtime.sh <tag>`.
2. For each patched file, copy the new upstream file over it and re-apply the
   `[CEYX-FORK]` hunks listed in that file's header comment.
3. Re-run the concurrency stress (byte-identical concurrent vs serial output,
   ThreadSanitizer clean) on a Vulkan device before landing.

## Known limits

- `vulkan_maximum_lane_count` = 16 lanes (the host library's decode-slot
  ceiling). A 17th concurrent Halide call waits for a free lane.
- Pipelines with dispatch-size specialization constants are still re-created
  on every run (upstream behaviour), now per lane.

#ifndef HALIDE_RUNTIME_VULKAN_MEMORY_H
#define HALIDE_RUNTIME_VULKAN_MEMORY_H

// =============================================================================
// [CEYX-FORK] Forked copy of Halide v22.1.0 src/runtime/vulkan_memory.h
// Pristine copy: ./upstream/vulkan_memory.h (diff against it for the delta).
// Changes (all tagged [CEYX-FORK]):
//   1. VulkanMemoryAllocator carries its own mutex. Every public method that
//      reads or writes allocator state (reserve, release, reclaim, retain,
//      collect, map, unmap, create_crop, destroy_crop, destroy) holds it.
//      Upstream relied on the process-wide context lock for this; the fork no
//      longer holds that lock while GPU work runs.
//   2. Mapping is reference counted per block: the whole VkDeviceMemory is
//      mapped on the first map() and unmapped when the last mapped region is
//      unmapped. Vulkan forbids mapping a memory object that is already
//      mapped, and two decode lanes may map regions of one block at once.
//   3. Regions created by halide_vulkan_wrap_vk_buffer (external regions, no
//      owning block) are accepted by create_crop / destroy_crop.
//   4. vk_clear_device_buffer removed (vulkan.cpp header note 8).
//   5. (No change left: upstream conform_memory_request, Halide #9223, rounds
//      block and region sizes up to the driver memory alignment.)
//   6. map_for_host_read: map() plus vkInvalidateMappedMemoryRanges over the
//      region, for device-to-host staging on a CPU-cached memory type
//      (vulkan.cpp header note 9).
//   7. Host-visible blocks take their memory type from one rule,
//      vk_host_visible_memory_type_rank, shared with the decode arena; types
//      are tried in rank order. Device-only blocks keep upstream selection.
//   8. flush_host_writes: vkFlushMappedMemoryRanges over the region after the
//      CPU wrote it and before the GPU reads it (the rule may pick a cached,
//      non-coherent type for host-to-device staging and scalar arguments).
//   9. create_crop adds the crop's indexing offset to the indexing offset of
//      the region being cropped, not of its owner. Upstream adds the owner's
//      (twice, as the memcpy already copied it), so a crop of a crop
//      (halide_vulkan_device_crop computes the offset relative to its source
//      buffer) addressed the owner's elements at the child offset only.
//  10. (No change left: upstream sets a new region's usage_count to 1,
//      Halide #9237, so destroy_crop's release leaves the live owner's count
//      above 0 and release_block_region keeps it in use.)
//  11. Release when done. release, reclaim and destroy_crop end with
//      BlockAllocator::release_empty_blocks (internal/block_allocator.h, the
//      forked copy): a block left with no reserved bytes is destroyed and its
//      VkDeviceMemory freed at once. While a decode is waiting or running
//      (vulkan_decode_active, set through halide_vulkan_set_decode_active,
//      vulkan.cpp note 15) the largest empty block of each memory kind is kept
//      for it; when the decode queue drains that block is freed too. reserve
//      merges free regions before it creates a block. census() reports the
//      block counts for the release test.
// =============================================================================

#include "internal/block_allocator.h"
#include "internal/memory_resources.h"
#include "vulkan_internal.h"

// [CEYX-FORK] note 11: the forked block allocator, not the upstream copy.
#if !defined(HALIDE_RUNTIME_BLOCK_ALLOCATOR_IS_CEYX_FORK)
#error "upstream/internal/block_allocator.h was included instead of the fork copy"
#endif

// Uncomment to enable verbose memory allocation debugging
// #define HL_VK_DEBUG_MEM 1

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

// --------------------------------------------------------------------------

// Enable external client to override Vulkan allocation callbacks (if they so desire)
WEAK ScopedSpinLock::AtomicFlag custom_allocation_callbacks_lock = 0;
WEAK const VkAllocationCallbacks *custom_allocation_callbacks = nullptr;  // nullptr => use Vulkan runtime implementation

// --------------------------------------------------------------------------

// [CEYX-FORK] header note 7. The memory model the host-visible rule matches:
// -1 = not set yet, 0 = discrete, 1 = unified. Written once by
// halide_vulkan_set_unified_memory_model when the GPU capability record is
// published (vulkan_device_selection.cpp), before any decode allocates staging.
WEAK int vulkan_unified_memory_model = -1;

// [CEYX-FORK] header note 11. 1 while a decode is waiting or running (the
// host's decode slot pool reports it through halide_vulkan_set_decode_active),
// else 0: then no empty block is kept.
WEAK int vulkan_decode_active = 0;

// [CEYX-FORK] header note 7. The one rule for host-visible memory types, used
// by this allocator's staging and by the decode arena
// (halide_vulkan_host_visible_memory_type_rank, raw_persistent_device_arena.cpp).
// -1 = not host-visible. Higher is better, in order of weight: HOST_CACHED
// (the CPU reads readbacks and pool slots; uncached reads are several times
// slower), then DEVICE_LOCAL matching the memory model (unified: the GPU's own
// memory; discrete: system memory reached by DMA, keeping staging out of the
// device-local BAR window), then HOST_COHERENT (no cache maintenance needed).
// A cached type that is not coherent is handled by flush after CPU writes and
// invalidate before CPU reads (notes 6 and 8).
ALWAYS_INLINE int vk_host_visible_memory_type_rank(VkMemoryPropertyFlags flags, bool unified_memory) {
    if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
        return -1;
    }
    const bool device_local = (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
    return ((flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0 ? 4 : 0) +
           (device_local == unified_memory ? 2 : 0) +
           ((flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0 ? 1 : 0);
}

// Runtime configuration parameters to adjust the behaviour of the block allocator
struct VulkanMemoryConfig {
    size_t maximum_pool_size = 0;          //< Maximum number of bytes to allocate for the entire pool (including all blocks). Specified in bytes. Zero means no constraint
    size_t minimum_block_size = 4 * 1024;  //< Default block size is 4KB
    size_t maximum_block_size = 0;         //< Specified in bytes. Zero means no constraint
    size_t maximum_block_count = 0;        //< Maximum number of blocks to allocate. Zero means no constraint
    size_t nearest_multiple = 32;          //< Always round up the requested region sizes to the given integer value. Zero means no constraint
};
WEAK VulkanMemoryConfig memory_allocator_config;

// --------------------------------------------------------------------------

/** Vulkan Memory Allocator class interface for managing large
 * memory requests stored as contiguous blocks of memory, which
 * are then sub-allocated into smaller regions of
 * memory to avoid the excessive cost of vkAllocate and the limited
 * number of available allocation calls through the API.
 */
class VulkanMemoryAllocator {
public:
    // disable copy constructors and assignment
    VulkanMemoryAllocator(const VulkanMemoryAllocator &) = delete;
    VulkanMemoryAllocator &operator=(const VulkanMemoryAllocator &) = delete;

    // disable non-factory construction
    VulkanMemoryAllocator() = delete;
    ~VulkanMemoryAllocator() = delete;

    // Factory methods for creation / destruction
    static VulkanMemoryAllocator *create(void *user_context, const VulkanMemoryConfig &config,
                                         VkDevice dev, VkPhysicalDevice phys_dev,
                                         const SystemMemoryAllocatorFns &system_allocator,
                                         const VkAllocationCallbacks *alloc_callbacks = nullptr);

    static int destroy(void *user_context, VulkanMemoryAllocator *allocator);

    // Public interface methods
    MemoryRegion *reserve(void *user_context, const MemoryRequest &request);
    int conform(void *user_context, MemoryRequest *request);  //< conforms the given memory request into one that can be allocated
    int release(void *user_context, MemoryRegion *region);    //< unmark and cache the region for reuse
    int reclaim(void *user_context, MemoryRegion *region);    //< free the region and consolidate
    int retain(void *user_context, MemoryRegion *region);     //< retain the region and increase its use count
    bool collect(void *user_context);                         //< returns true if any blocks were removed
    int destroy(void *user_context);
    // [CEYX-FORK] header note 11
    BlockAllocator::Census census();

    void *map(void *user_context, MemoryRegion *region);
    // [CEYX-FORK] map() for a CPU read of GPU-written memory (header note 6).
    void *map_for_host_read(void *user_context, MemoryRegion *region);
    // [CEYX-FORK] after a CPU write of a mapped region, before the GPU reads it (header note 8).
    int flush_host_writes(void *user_context, MemoryRegion *region);
    int unmap(void *user_context, MemoryRegion *region);
    MemoryRegion *create_crop(void *user_context, MemoryRegion *region, const RegionIndexing &indexing);
    int destroy_crop(void *user_context, MemoryRegion *region);
    MemoryRegion *owner_of(void *user_context, MemoryRegion *region);

    VkDevice current_device() const {
        return this->device;
    }
    VkPhysicalDevice current_physical_device() const {
        return this->physical_device;
    }
    VkPhysicalDeviceLimits current_physical_device_limits() const {
        return this->physical_device_limits;
    }
    const VkAllocationCallbacks *callbacks() const {
        return this->alloc_callbacks;
    }

    static const VulkanMemoryConfig &default_config();

    static int allocate_block(void *instance_ptr, MemoryBlock *block);
    static int deallocate_block(void *instance_ptr, MemoryBlock *block);
    static int conform_block_request(void *instance_ptr, MemoryRequest *request);

    static int allocate_region(void *instance_ptr, MemoryRegion *region);
    static int deallocate_region(void *instance_ptr, MemoryRegion *region);
    static int conform_region_request(void *instance_ptr, MemoryRequest *request);

    size_t bytes_allocated_for_blocks() const;
    size_t blocks_allocated() const;

    size_t bytes_allocated_for_regions() const;
    size_t regions_allocated() const;

private:
    static constexpr uint32_t invalid_memory_heap = uint32_t(-1);
    static constexpr uint32_t invalid_usage_flags = uint32_t(-1);
    static constexpr uint32_t invalid_memory_type = uint32_t(VK_MAX_MEMORY_TYPES);

    // Initializes a new instance
    int initialize(void *user_context, const VulkanMemoryConfig &config,
                   VkDevice dev, VkPhysicalDevice phys_dev,
                   const SystemMemoryAllocatorFns &system_allocator,
                   const VkAllocationCallbacks *alloc_callbacks = nullptr);

    uint32_t select_memory_usage(void *user_context, MemoryProperties properties) const;

    uint32_t preferred_flags_for_memory_properties(void *user_context, MemoryProperties properties) const;
    uint32_t required_flags_for_memory_properties(void *user_context, MemoryProperties properties) const;

    bool is_valid_memory_type_for_heap(void *user_context,
                                       VkPhysicalDeviceMemoryProperties *memory_properties,
                                       uint32_t memory_type_index,
                                       uint32_t heap_index) const;

    bool is_preferred_memory_type_for_flags(void *user_context,
                                            VkPhysicalDeviceMemoryProperties *memory_properties,
                                            uint32_t memory_type_index,
                                            uint32_t preferred_flags,
                                            uint32_t required_flags) const;

    bool is_valid_memory_type_for_flags(void *user_context,
                                        VkPhysicalDeviceMemoryProperties *memory_properties,
                                        uint32_t memory_type_index,
                                        uint32_t required_flags) const;

    int lookup_requirements(void *user_context, size_t size, uint32_t usage_flags, VkMemoryRequirements *memory_requirements);

    // [CEYX-FORK] flush (true) or invalidate (false) the mapped bytes of a region (notes 6, 8).
    VkResult host_cache_operation(void *user_context, MemoryRegion *region, bool flush);

    // [CEYX-FORK] header note 11. After a region is given back: destroys the
    // blocks left empty (keeping one per kind while a decode is active).
    // Caller holds `mutex`.
    int release_empty_blocks();

    size_t block_byte_count = 0;
    size_t block_count = 0;
    size_t region_byte_count = 0;
    size_t region_count = 0;
    void *owner_context = nullptr;
    VulkanMemoryConfig config;
    VkDevice device = nullptr;
    VkPhysicalDevice physical_device = nullptr;
    VkPhysicalDeviceLimits physical_device_limits = {};
    const VkAllocationCallbacks *alloc_callbacks = nullptr;
    BlockAllocator *block_allocator = nullptr;
    halide_mutex mutex;  // [CEYX-FORK] guards all allocator state (see header note 1)
};

// [CEYX-FORK] Native handle stored in MemoryBlock::handle. The VkDeviceMemory
// stays the first member, so every reinterpret_cast<VkDeviceMemory *>(handle)
// in this runtime keeps working. mapped_base / map_count implement the
// reference-counted whole-block mapping (header note 2).
struct VulkanBlockMemory {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t *mapped_base = nullptr;
    uint32_t map_count = 0;
};

// [CEYX-FORK] A region registered by halide_vulkan_wrap_vk_buffer. Shaped as a
// BlockRegion with a null block_ptr so RegionAllocator::find_allocator returns
// nullptr for it (allocator-made regions always have a block). The region's
// handle points at `buffer`, which is what every consumer dereferences.
struct VulkanExternalRegion {
    BlockRegion block_region;
    VkBuffer buffer = VK_NULL_HANDLE;
};

// Returns the external region owning `owner`, or nullptr for allocator regions.
ALWAYS_INLINE VulkanExternalRegion *vk_external_region_of(MemoryRegion *owner) {
    if ((owner == nullptr) || !owner->is_owner) {
        return nullptr;
    }
    BlockRegion *block_region = reinterpret_cast<BlockRegion *>(owner);
    if (block_region->block_ptr != nullptr) {
        return nullptr;
    }
    return reinterpret_cast<VulkanExternalRegion *>(owner);
}

VulkanMemoryAllocator *VulkanMemoryAllocator::create(void *user_context,
                                                     const VulkanMemoryConfig &cfg, VkDevice dev, VkPhysicalDevice phys_dev,
                                                     const SystemMemoryAllocatorFns &system_allocator,
                                                     const VkAllocationCallbacks *alloc_callbacks) {

    if (system_allocator.allocate == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to create instance! Missing system allocator interface!\n";
        return nullptr;
    }

    VulkanMemoryAllocator *result = reinterpret_cast<VulkanMemoryAllocator *>(
        system_allocator.allocate(user_context, sizeof(VulkanMemoryAllocator)));

    if (result == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to create instance! Out of memory!\n";
        return nullptr;  // caller must handle error case for out-of-memory
    }

    result->initialize(user_context, cfg, dev, phys_dev, system_allocator, alloc_callbacks);
    return result;
}

int VulkanMemoryAllocator::destroy(void *user_context, VulkanMemoryAllocator *instance) {
    if (instance == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy instance! Invalid instance pointer!\n";
        return halide_error_code_internal_error;
    }
    BlockAllocator::MemoryAllocators allocators = instance->block_allocator->current_allocators();
    instance->destroy(user_context);
    if (allocators.system.deallocate == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy instance! Missing system allocator interface!\n";
        return halide_error_code_internal_error;
    }
    allocators.system.deallocate(user_context, instance);
    return halide_error_code_success;
}

int VulkanMemoryAllocator::initialize(void *user_context,
                                      const VulkanMemoryConfig &cfg, VkDevice dev, VkPhysicalDevice phys_dev,
                                      const SystemMemoryAllocatorFns &system_allocator,
                                      const VkAllocationCallbacks *callbacks) {

    // [CEYX-FORK] Instances come from a raw system allocation (no constructor
    // runs), so the mutex is zeroed explicitly; a zeroed halide_mutex is unlocked.
    memset(&mutex, 0, sizeof(mutex));
    owner_context = user_context;
    config = cfg;
    device = dev;
    physical_device = phys_dev;
    alloc_callbacks = callbacks;
    region_count = 0;
    region_byte_count = 0;
    block_count = 0;
    block_byte_count = 0;
    BlockAllocator::MemoryAllocators allocators;
    allocators.system = system_allocator;
    allocators.block = {VulkanMemoryAllocator::allocate_block, VulkanMemoryAllocator::deallocate_block, VulkanMemoryAllocator::conform_block_request};
    allocators.region = {VulkanMemoryAllocator::allocate_region, VulkanMemoryAllocator::deallocate_region, VulkanMemoryAllocator::conform_region_request};
    BlockAllocator::Config block_allocator_config = {0};
    block_allocator_config.maximum_pool_size = cfg.maximum_pool_size;
    block_allocator_config.maximum_block_count = cfg.maximum_block_count;
    block_allocator_config.maximum_block_size = cfg.maximum_block_size;
    block_allocator_config.minimum_block_size = cfg.minimum_block_size;
    block_allocator_config.nearest_multiple = cfg.nearest_multiple;
    block_allocator = BlockAllocator::create(user_context, block_allocator_config, allocators);
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to create BlockAllocator! Out of memory?!\n";
        return halide_error_code_out_of_memory;
    }

    // get the physical device properties to determine limits and allocation requirements
    VkPhysicalDeviceProperties physical_device_properties = {0};
    memset(&physical_device_limits, 0, sizeof(VkPhysicalDeviceLimits));
    vkGetPhysicalDeviceProperties(physical_device, &physical_device_properties);
    memcpy(&physical_device_limits, &(physical_device_properties.limits), sizeof(VkPhysicalDeviceLimits));
    return halide_error_code_success;
}

MemoryRegion *VulkanMemoryAllocator::reserve(void *user_context, const MemoryRequest &request) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Reserving memory ("
                   << "user_context=" << user_context << " "
                   << "block_allocator=" << (void *)(block_allocator) << " "
                   << "request_size=" << (uint32_t)(request.size) << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << ") ...\n";
#endif

    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reserve memory! Invalid device handle!\n";
        return nullptr;
    }

    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reserve memory! Invalid block allocator!\n";
        return nullptr;
    }

    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    return block_allocator->reserve(this, request);
}

void *VulkanMemoryAllocator::map(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Mapping region ("
                   << "user_context=" << user_context << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << " "
                   << "region=" << (void *)(region) << " "
                   << "region_size=" << (uint32_t)region->allocation.size << " "
                   << "region_offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map memory! Invalid device handle!\n";
        return nullptr;
    }

    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map memory! Invalid block allocator!\n";
        return nullptr;
    }

    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    MemoryRegion *owner = owner_of(user_context, region);
    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map region! Invalid region allocator handle!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    BlockResource *block_resource = region_allocator->block_resource();
    if (block_resource == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map region! Invalid block resource handle!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    // [CEYX-FORK] block handle is a VulkanBlockMemory (header note 2)
    VulkanBlockMemory *device_memory = reinterpret_cast<VulkanBlockMemory *>(block_resource->memory.handle);
    if (device_memory == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to map region! Invalid device memory handle!\n";
        return nullptr;  // NOTE: caller must handle nullptr
    }

    VkDeviceSize memory_offset = region->allocation.offset;
    VkDeviceSize memory_size = region->allocation.size;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: MapMemory ("
                   << "user_context=" << user_context << "\n"
                   << "  region_size=" << (uint32_t)region->allocation.size << "\n"
                   << "  region_offset=" << (uint32_t)region->allocation.offset << "\n"
                   << "  memory_offset=" << (uint32_t)memory_offset << "\n"
                   << "  memory_size=" << (uint32_t)memory_size << "\n)\n";
#endif
    (void)memory_size;
    // [CEYX-FORK] Map the whole block once; later regions reuse the mapping.
    if (device_memory->map_count == 0) {
        void *mapped_base = nullptr;
        VkResult result = vkMapMemory(device, device_memory->memory, 0, VK_WHOLE_SIZE, 0, &mapped_base);
        if (result != VK_SUCCESS) {
            error(user_context) << "VulkanMemoryAllocator: Mapping region failed! vkMapMemory returned error code: " << vk_get_error_name(result) << "\n";
            return nullptr;
        }
        device_memory->mapped_base = reinterpret_cast<uint8_t *>(mapped_base);
    }
    device_memory->map_count++;
    return device_memory->mapped_base + memory_offset;
}

// [CEYX-FORK] header notes 6 and 8. The range is widened to
// nonCoherentAtomSize inside the whole-block mapping (VK_WHOLE_SIZE past the
// block end). Blocks are never shared between host-to-device and
// device-to-host regions (the block allocator matches on visibility), so the
// widened bytes only belong to regions with the same direction.
VkResult VulkanMemoryAllocator::host_cache_operation(void *user_context, MemoryRegion *region, bool flush) {
    ScopedMutexLock lock(&mutex);
    MemoryRegion *owner = owner_of(user_context, region);
    BlockResource *block_resource = RegionAllocator::find_allocator(user_context, owner)->block_resource();
    VulkanBlockMemory *device_memory = reinterpret_cast<VulkanBlockMemory *>(block_resource->memory.handle);
    const VkDeviceSize atom = physical_device_limits.nonCoherentAtomSize > 0 ? physical_device_limits.nonCoherentAtomSize : 1;
    const VkDeviceSize begin = region->allocation.offset;
    const VkDeviceSize end = region->allocation.offset + region->allocation.size;
    const VkDeviceSize aligned_begin = (begin / atom) * atom;
    const VkDeviceSize aligned_end = ((end + atom - 1) / atom) * atom;
    VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, device_memory->memory, aligned_begin,
                                 aligned_end > block_resource->memory.size ? VK_WHOLE_SIZE : aligned_end - aligned_begin};
    const VkResult result = flush ? vkFlushMappedMemoryRanges(device, 1, &range) : vkInvalidateMappedMemoryRanges(device, 1, &range);
    if (result != VK_SUCCESS) {
        error(user_context) << "VulkanMemoryAllocator: " << (flush ? "vkFlushMappedMemoryRanges" : "vkInvalidateMappedMemoryRanges")
                            << " returned " << vk_get_error_name(result) << " (expected VK_SUCCESS) for bytes ["
                            << (uint64_t)aligned_begin << ", " << (uint64_t)aligned_end << ") of a block of "
                            << (uint64_t)block_resource->memory.size << " bytes\n";
    }
    return result;
}

int VulkanMemoryAllocator::flush_host_writes(void *user_context, MemoryRegion *region) {
    return host_cache_operation(user_context, region, true) == VK_SUCCESS ? halide_error_code_success
                                                                          : halide_error_code_copy_to_device_failed;
}

// [CEYX-FORK] header note 6. The command buffer that wrote the region ended
// with a HOST_READ memory barrier (vulkan.cpp header note 10) and its fence
// was waited for, so the writes are available to the host; invalidating the
// mapped range then makes them visible to the CPU on a cached, non-coherent
// memory type. On a coherent type the invalidate changes nothing.
void *VulkanMemoryAllocator::map_for_host_read(void *user_context, MemoryRegion *region) {
    uint8_t *mapped = reinterpret_cast<uint8_t *>(map(user_context, region));
    if (mapped == nullptr) {
        return nullptr;
    }
    if (host_cache_operation(user_context, region, false) != VK_SUCCESS) {
        unmap(user_context, region);
        return nullptr;
    }
    return mapped;
}

int VulkanMemoryAllocator::unmap(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Unmapping region ("
                   << "user_context=" << user_context << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << " "
                   << "region=" << (void *)(region) << " "
                   << "region_size=" << (uint32_t)region->allocation.size << " "
                   << "region_offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }

    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    MemoryRegion *owner = owner_of(user_context, region);
    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Invalid region allocator handle!\n";
        return halide_error_code_internal_error;
    }

    BlockResource *block_resource = region_allocator->block_resource();
    if (block_resource == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Invalid block resource handle!\n";
        return halide_error_code_internal_error;
    }

    // [CEYX-FORK] block handle is a VulkanBlockMemory (header note 2)
    VulkanBlockMemory *device_memory = reinterpret_cast<VulkanBlockMemory *>(block_resource->memory.handle);
    if (device_memory == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Invalid device memory handle!\n";
        return halide_error_code_internal_error;
    }

    // [CEYX-FORK] Unmap the block only when its last mapped region is unmapped.
    if (device_memory->map_count == 0) {
        error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Block is not mapped!\n";
        return halide_error_code_internal_error;
    }
    device_memory->map_count--;
    if (device_memory->map_count == 0) {
        vkUnmapMemory(device, device_memory->memory);
        device_memory->mapped_base = nullptr;
    }
    return halide_error_code_success;
}

MemoryRegion *VulkanMemoryAllocator::create_crop(void *user_context, MemoryRegion *region, const RegionIndexing &indexing) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Cropping region ("
                   << "user_context=" << user_context << " "
                   << "device=" << (void *)(device) << " "
                   << "physical_device=" << (void *)(physical_device) << " "
                   << "region=" << (void *)(region) << " "
                   << "region_size=" << (uint32_t)region->allocation.size << " "
                   << "region_offset=" << (uint32_t)region->allocation.offset << " "
                   << "indexing_offset=" << (int32_t)indexing.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to crop region! Invalid device handle!\n";
        return nullptr;
    }

    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    MemoryRegion *owner = owner_of(user_context, region);
    // [CEYX-FORK] External regions have no owning block and no usage count:
    // the caller owns their lifetime (header note 3).
    if (vk_external_region_of(owner) == nullptr) {
        RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
        if (region_allocator == nullptr) {
            error(user_context) << "VulkanMemoryAllocator: Unable to unmap region! Invalid region allocator handle!\n";
            return nullptr;  // NOTE: caller must handle nullptr
        }

        // increment usage count
        int error_code = region_allocator->retain(this, owner);
        if (error_code != halide_error_code_success) {
            error(user_context) << "VulkanMemoryAllocator: Unable to crop region! Failed to retain memory region!\n";
            return nullptr;  // NOTE: caller must handle nullptr
        }
    }

    // create a new region to return, and copy all the other region's properties
    const BlockAllocator::MemoryAllocators &allocators = block_allocator->current_allocators();
    if (allocators.system.allocate == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to create crop! Missing system allocator interface!\n";
        return nullptr;
    }

    MemoryRegion *memory_region = reinterpret_cast<MemoryRegion *>(
        allocators.system.allocate(user_context, sizeof(MemoryRegion)));

    if (memory_region == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to allocate memory region! Out of memory!\n";
        return nullptr;
    }
    memcpy(memory_region, owner, sizeof(MemoryRegion));

    // point the handle to the owner of the allocated region, and update the indexing offset
    memory_region->is_owner = false;
    memory_region->handle = (void *)owner;
    // [CEYX-FORK] note 9: offset is relative to `region` (the crop's source),
    // which is itself a crop when cropping a crop.
    memory_region->indexing.offset = region->indexing.offset + indexing.offset;
    return memory_region;
}

int VulkanMemoryAllocator::destroy_crop(void *user_context, MemoryRegion *region) {
    if (region == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Failed to destroy crop! Invalid memory region!\n";
        return halide_error_code_generic_error;
    }

    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    MemoryRegion *owner = owner_of(user_context, region);
    // [CEYX-FORK] External regions carry no usage count (header note 3).
    if (vk_external_region_of(owner) == nullptr) {
        RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, owner);
        if (region_allocator == nullptr) {
            error(user_context) << "VulkanMemoryAllocator: Unable to destroy crop region! Invalid region allocator handle!\n";
            return halide_error_code_internal_error;
        }

        // decrement usage count
        int error_code = region_allocator->release(this, owner);
        if (error_code != halide_error_code_success) {
            error(user_context) << "VulkanBlockAllocator: Unable to destroy crop region! Region allocator failed to release memory region!\n";
            return error_code;
        }
    }

    // discard the copied region struct
    const BlockAllocator::MemoryAllocators &allocators = block_allocator->current_allocators();
    if (allocators.system.deallocate == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to destroy crop region! Missing system allocator interface!\n";
        return halide_error_code_internal_error;
    }
    allocators.system.deallocate(user_context, region);
    return release_empty_blocks();  // [CEYX-FORK] header note 11
}

MemoryRegion *VulkanMemoryAllocator::owner_of(void *user_context, MemoryRegion *region) {
    if (region->is_owner) {
        return region;
    } else {
        // If this is a cropped region, use the handle to retrieve the owner of the allocation
        return reinterpret_cast<MemoryRegion *>(region->handle);
    }
}

int VulkanMemoryAllocator::release(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Releasing region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << " "
                   << "size=" << (uint32_t)region->allocation.size << " "
                   << "offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to release region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to release region! Invalid block allocator!\n";
        return halide_error_code_generic_error;
    }
    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    const int error_code = block_allocator->release(this, region);
    // [CEYX-FORK] header note 11
    return (error_code != halide_error_code_success) ? error_code : release_empty_blocks();
}

int VulkanMemoryAllocator::reclaim(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Reclaiming region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << " "
                   << "size=" << (uint32_t)region->allocation.size << " "
                   << "offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reclaim region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to reclaim region! Invalid block allocator!\n";
        return halide_error_code_generic_error;
    }
    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    const int error_code = block_allocator->reclaim(this, region);
    // [CEYX-FORK] header note 11
    return (error_code != halide_error_code_success) ? error_code : release_empty_blocks();
}

int VulkanMemoryAllocator::retain(void *user_context, MemoryRegion *region) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Retaining region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << " "
                   << "size=" << (uint32_t)region->allocation.size << " "
                   << "offset=" << (uint32_t)region->allocation.offset << ") ...\n";
#endif
    if ((device == nullptr) || (physical_device == nullptr)) {
        error(user_context) << "VulkanMemoryAllocator: Unable to retain region! Invalid device handle!\n";
        return halide_error_code_generic_error;
    }
    if (block_allocator == nullptr) {
        error(user_context) << "VulkanMemoryAllocator: Unable to retain region! Invalid block allocator!\n";
        return halide_error_code_generic_error;
    }
    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    return block_allocator->retain(this, region);
}

bool VulkanMemoryAllocator::collect(void *user_context) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Collecting unused memory ("
                   << "user_context=" << user_context << ") ... \n";
#endif
    if ((device == nullptr) || (physical_device == nullptr) || (block_allocator == nullptr)) {
        return false;
    }
    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    return block_allocator->collect(this);
}

// [CEYX-FORK] header note 11
int VulkanMemoryAllocator::release_empty_blocks() {
    const bool decode_active = __atomic_load_n(&vulkan_decode_active, __ATOMIC_ACQUIRE) != 0;
    return block_allocator->release_empty_blocks(this, decode_active);
}

// [CEYX-FORK] header note 11
BlockAllocator::Census VulkanMemoryAllocator::census() {
    ScopedMutexLock lock(&mutex);
    return (block_allocator != nullptr) ? block_allocator->census() : BlockAllocator::Census();
}

int VulkanMemoryAllocator::destroy(void *user_context) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Destroying allocator ("
                   << "user_context=" << user_context << ") ... \n";
#endif
    ScopedMutexLock lock(&mutex);  // [CEYX-FORK]
    if (block_allocator != nullptr) {
        BlockAllocator::destroy(user_context, block_allocator);
        block_allocator = nullptr;
    }
    region_count = 0;
    region_byte_count = 0;
    block_count = 0;
    block_byte_count = 0;
    return halide_error_code_success;
}

const VulkanMemoryConfig &
VulkanMemoryAllocator::default_config() {
    static VulkanMemoryConfig result;
    return result;
}

// --
int VulkanMemoryAllocator::lookup_requirements(void *user_context, size_t size, uint32_t usage_flags, VkMemoryRequirements *memory_requirements) {
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Looking up requirements ("
                   << "user_context=" << user_context << " "
                   << "size=" << (uint32_t)size << ", "
                   << "usage_flags=" << usage_flags << ") ... \n";
#endif
    VkBufferCreateInfo create_info = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,  // struct type
        nullptr,                               // struct extending this
        0,                                     // create flags
        size,                                  // buffer size (in bytes)
        usage_flags,                           // buffer usage flags
        VK_SHARING_MODE_EXCLUSIVE,             // sharing mode
        0, nullptr};

    // Create a buffer to determine alignment requirements
    VkBuffer buffer = VK_NULL_HANDLE;
    VkResult result = vkCreateBuffer(this->device, &create_info, this->alloc_callbacks, &buffer);
    if (result != VK_SUCCESS) {
#if defined(HL_VK_DEBUG_MEM)
        debug(nullptr) << "VulkanMemoryAllocator: Failed to create buffer to find requirements!\n\t"
                       << "vkCreateBuffer returned: " << vk_get_error_name(result) << "\n";
#endif
        error(user_context) << "VulkanRegionAllocator: Failed to create buffer to gather memory requirements!\n";
        return halide_error_code_device_malloc_failed;
    }

    vkGetBufferMemoryRequirements(this->device, buffer, memory_requirements);
    vkDestroyBuffer(this->device, buffer, this->alloc_callbacks);
    return halide_error_code_success;
}

int VulkanMemoryAllocator::conform_block_request(void *instance_ptr, MemoryRequest *request) {

    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Conforming block request ("
                   << "user_context=" << user_context << " "
                   << "request=" << (void *)(request) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to conform block request! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    VkMemoryRequirements memory_requirements = {0};
    uint32_t usage_flags = instance->select_memory_usage(user_context, request->properties);
    int error_code = instance->lookup_requirements(user_context, request->size, usage_flags, &memory_requirements);
    if (error_code != halide_error_code_success) {
        error(user_context) << "VulkanRegionAllocator: Failed to conform block request! Unable to lookup requirements!\n";
        return error_code;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Block allocated ("
                   << "size=" << (uint32_t)request->size << ", "
                   << "required_alignment=" << (uint32_t)memory_requirements.alignment << ", "
                   << "required_size=" << (uint32_t)memory_requirements.size << ", "
                   << "uniform_buffer_offset_alignment=" << (uint32_t)instance->physical_device_limits.minUniformBufferOffsetAlignment << ", "
                   << "storage_buffer_offset_alignment=" << (uint32_t)instance->physical_device_limits.minStorageBufferOffsetAlignment << ", "
                   << "dedicated=" << (request->dedicated ? "true" : "false") << ")\n";

    const MemoryRequest original_request = *request;
#endif

    request->properties.alignment = memory_requirements.alignment;
    conform_memory_request(request, memory_requirements.size, memory_requirements.alignment, instance->config.nearest_multiple);

#if defined(HL_VK_DEBUG_MEM)
    if ((request->size != original_request.size) || (request->alignment != original_request.alignment) || (request->offset != original_request.offset)) {
        debug(nullptr) << "VulkanMemoryAllocator: Adjusting request to match requirements (\n"
                       << "  size = " << (uint64_t)original_request.size << " => " << (uint64_t)request->size << ",\n"
                       << "  alignment = " << (uint64_t)original_request.alignment << " => " << (uint64_t)request->alignment << ",\n"
                       << "  offset = " << (uint64_t)original_request.offset << " => " << (uint64_t)request->offset << ",\n"
                       << "  required.size = " << (uint64_t)memory_requirements.size << ",\n"
                       << "  required.alignment = " << (uint64_t)memory_requirements.alignment << "\n)\n";
    }
#endif

    return halide_error_code_success;
}

int VulkanMemoryAllocator::allocate_block(void *instance_ptr, MemoryBlock *block) {
    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate block! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (block == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate block! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Allocating block ("
                   << "user_context=" << user_context << " "
                   << "block=" << (void *)(block) << " "
                   << "size=" << (uint64_t)block->size << ", "
                   << "dedicated=" << (block->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(block->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(block->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(block->properties.visibility) << ")\n";
#endif

    // [CEYX-FORK] The handle is a VulkanBlockMemory whose first member is the
    // VkDeviceMemory written below (header note 2).
    VulkanBlockMemory *block_memory = (VulkanBlockMemory *)vk_host_malloc(nullptr, sizeof(VulkanBlockMemory), 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, instance->alloc_callbacks);
    if (block_memory == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate block! Failed to allocate device memory handle!\n";
        return halide_error_code_out_of_memory;
    }
    memset(block_memory, 0, sizeof(VulkanBlockMemory));
    VkDeviceMemory *device_memory = &(block_memory->memory);

    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(instance->physical_device, &memory_properties);

    // [CEYX-FORK] header note 7. Candidate types in the order they are tried.
    // Host-visible requests: every host-visible type, best rank first (the
    // rule shared with the decode arena). Device-only requests: upstream
    // order, types with every preferred flag first, then any valid type.
    uint32_t required_flags = instance->required_flags_for_memory_properties(user_context, block->properties);
    uint32_t candidates[VK_MAX_MEMORY_TYPES];
    uint32_t candidate_count = 0;
    if ((required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
        const int unified_memory_model = __atomic_load_n(&vulkan_unified_memory_model, __ATOMIC_ACQUIRE);
        if (unified_memory_model < 0) {
            vk_host_free(nullptr, device_memory, instance->alloc_callbacks);
            error(user_context) << "VulkanMemoryAllocator: host-visible block of " << (uint64_t)block->size
                                << " bytes requested before halide_vulkan_set_unified_memory_model was called"
                                << " (expected the GPU capability record to be published first)\n";
            return halide_error_code_device_malloc_failed;
        }
        int candidate_ranks[VK_MAX_MEMORY_TYPES];
        for (uint32_t type_index = 0; type_index < memory_properties.memoryTypeCount; type_index++) {
            const int rank = vk_host_visible_memory_type_rank(memory_properties.memoryTypes[type_index].propertyFlags,
                                                              unified_memory_model != 0);
            if (rank < 0 || !instance->is_valid_memory_type_for_flags(user_context, &memory_properties, type_index, required_flags)) {
                continue;
            }
            // Insertion keeps equal ranks in type-index order.
            uint32_t position = candidate_count++;
            while (position > 0 && candidate_ranks[position - 1] < rank) {
                candidates[position] = candidates[position - 1];
                candidate_ranks[position] = candidate_ranks[position - 1];
                position--;
            }
            candidates[position] = type_index;
            candidate_ranks[position] = rank;
        }
    } else {
        uint32_t preferred_flags = instance->preferred_flags_for_memory_properties(user_context, block->properties);
        for (uint32_t type_index = 0; type_index < memory_properties.memoryTypeCount; type_index++) {
            if (instance->is_preferred_memory_type_for_flags(user_context, &memory_properties, type_index, preferred_flags, required_flags)) {
                candidates[candidate_count++] = type_index;
            }
        }
        for (uint32_t type_index = 0; type_index < memory_properties.memoryTypeCount; type_index++) {
            if (!instance->is_preferred_memory_type_for_flags(user_context, &memory_properties, type_index, preferred_flags, required_flags) &&
                instance->is_valid_memory_type_for_flags(user_context, &memory_properties, type_index, required_flags)) {
                candidates[candidate_count++] = type_index;
            }
        }
    }

    // Attempt to allocate device memory, trying each candidate type until successful
    uint32_t selected_type = invalid_memory_type;
    for (uint32_t candidate = 0; candidate < candidate_count; candidate++) {
        const uint32_t type_index = candidates[candidate];

        // Allocate memory
        VkMemoryAllocateInfo alloc_info = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,  // struct type
            nullptr,                                 // struct extending this
            block->size,                             // size of allocation in bytes
            type_index                               // memory type index from physical device
        };

        VkResult result = vkAllocateMemory(instance->device, &alloc_info, instance->alloc_callbacks, device_memory);
        if (result == VK_SUCCESS) {
            selected_type = type_index;
            break;
        }

#if defined(HL_VK_DEBUG_MEM)
        debug(user_context) << "VulkanMemoryAllocator: Allocation request was not successful (\n"
                            << "\tblock=" << (void *)(block) << "\n"
                            << "\ttype_index=" << type_index << "\n"
                            << "\tsize=" << (uint64_t)block->size << "\n"
                            << "\tdedicated=" << (block->dedicated ? "true" : "false") << "\n"
                            << "\tusage=" << halide_memory_usage_name(block->properties.usage) << "\n"
                            << "\tcaching=" << halide_memory_caching_name(block->properties.caching) << "\n"
                            << "\tvisibility=" << halide_memory_visibility_name(block->properties.visibility) << "\n"
                            << "\tblocks_allocated=" << (uint64_t)instance->blocks_allocated() << "\n"
                            << "\tbytes_allocated_for_blocks=" << (uint64_t)instance->bytes_allocated_for_blocks() << "\n"
                            << "\tregions_allocated=" << (uint64_t)instance->regions_allocated() << "\n"
                            << "\tbytes_allocated_for_regions=" << (uint64_t)instance->bytes_allocated_for_regions() << "\n)\n"
                            << "vkAllocateMemory returned: "
                            << vk_get_error_name(result) << "\n";
#endif
    }

    if (selected_type == invalid_memory_type) {
        vk_host_free(nullptr, device_memory, instance->alloc_callbacks);
        device_memory = VK_NULL_HANDLE;
        error(user_context) << "VulkanMemoryAllocator: Allocation failed for block (\n"
                            << "\tblock=" << (void *)(block) << "\n"
                            << "\tsize=" << (uint64_t)block->size << "\n"
                            << "\tdedicated=" << (block->dedicated ? "true" : "false") << "\n"
                            << "\tusage=" << halide_memory_usage_name(block->properties.usage) << "\n"
                            << "\tcaching=" << halide_memory_caching_name(block->properties.caching) << "\n"
                            << "\tvisibility=" << halide_memory_visibility_name(block->properties.visibility) << "\n"
                            << "\tblocks_allocated=" << (uint64_t)instance->blocks_allocated() << "\n"
                            << "\tbytes_allocated_for_blocks=" << (uint64_t)instance->bytes_allocated_for_blocks() << "\n"
                            << "\tregions_allocated=" << (uint64_t)instance->regions_allocated() << "\n"
                            << "\tbytes_allocated_for_regions=" << (uint64_t)instance->bytes_allocated_for_regions() << "\n)\n";
        return halide_error_code_device_malloc_failed;
    }

#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkAllocateMemory: Allocated memory for device region (" << (uint64_t)block->size << " bytes) ...\n";
#endif

    block->handle = (void *)device_memory;
    instance->block_byte_count += block->size;
    instance->block_count++;
    return halide_error_code_success;
}

int VulkanMemoryAllocator::deallocate_block(void *instance_ptr, MemoryBlock *block) {
    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Deallocating block ("
                   << "user_context=" << user_context << " "
                   << "block=" << (void *)(block) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanBlockAllocator: Unable to deallocate block! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (block == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to deallocate block! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanBlockAllocator: deallocating block ("
                   << "size=" << (uint32_t)block->size << ", "
                   << "dedicated=" << (block->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(block->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(block->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(block->properties.visibility) << ")\n";
#endif

    // Nothing to do if device memory was already freed
    if (block->handle == nullptr) {
        return halide_error_code_success;
    }

    VkDeviceMemory *device_memory = reinterpret_cast<VkDeviceMemory *>(block->handle);
    if (device_memory == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to deallocate block! Invalid device memory handle!\n";
        return halide_error_code_internal_error;
    }

    vkFreeMemory(instance->device, *device_memory, instance->alloc_callbacks);
#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkFreeMemory: Deallocated memory for device region (" << (uint64_t)block->size << " bytes) ...\n";
#endif

    if (instance->block_count > 0) {
        instance->block_count--;
    } else {
        error(nullptr) << "VulkanRegionAllocator: Block counter invalid ... resetting to zero!\n";
        instance->block_count = 0;
    }

    if (int64_t(instance->block_byte_count) - int64_t(block->size) >= 0) {
        instance->block_byte_count -= block->size;
    } else {
        error(nullptr) << "VulkanRegionAllocator: Block byte counter invalid ... resetting to zero!\n";
        instance->block_byte_count = 0;
    }

    block->handle = nullptr;
    vk_host_free(nullptr, device_memory, instance->alloc_callbacks);
    device_memory = nullptr;
    return halide_error_code_success;
}

size_t VulkanMemoryAllocator::blocks_allocated() const {
    return block_count;
}

size_t VulkanMemoryAllocator::bytes_allocated_for_blocks() const {
    return block_byte_count;
}

uint32_t VulkanMemoryAllocator::required_flags_for_memory_properties(
    void *user_context, MemoryProperties properties) const {

    uint32_t required_flags = 0;  //< must have in order to enable requested access
    switch (properties.visibility) {
    case MemoryVisibility::DeviceOnly:
        required_flags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        break;
    case MemoryVisibility::DeviceToHost:
        required_flags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    case MemoryVisibility::HostToDevice:
        required_flags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    case MemoryVisibility::DefaultVisibility:
    case MemoryVisibility::HostOnly:
        break;
    case MemoryVisibility::InvalidVisibility:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory visibility request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };
    return required_flags;
}

uint32_t VulkanMemoryAllocator::preferred_flags_for_memory_properties(
    void *user_context, MemoryProperties properties) const {

    uint32_t preferred_flags = 0;  //< preferred memory flags for requested access type
    switch (properties.visibility) {
    case MemoryVisibility::HostOnly:
        preferred_flags |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        break;
    case MemoryVisibility::DeviceToHost:
        preferred_flags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        break;
    case MemoryVisibility::HostToDevice:
    case MemoryVisibility::DefaultVisibility:
    case MemoryVisibility::DeviceOnly:
        break;
    case MemoryVisibility::InvalidVisibility:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory visibility request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };

    uint32_t required_flags = required_flags_for_memory_properties(user_context, properties);
    switch (properties.caching) {
    case MemoryCaching::CachedCoherent:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
        break;
    case MemoryCaching::UncachedCoherent:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        }
        break;
    case MemoryCaching::Cached:
        if (required_flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            preferred_flags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        }
        break;
    case MemoryCaching::Uncached:
    case MemoryCaching::DefaultCaching:
        break;
    case MemoryCaching::InvalidCaching:
    default:
        error(user_context) << "VulkanMemoryAllocator: Unable to convert type! Invalid memory caching request!\n\t"
                            << "caching=" << halide_memory_caching_name(properties.caching) << "\n";
        return invalid_memory_type;
    };
    return preferred_flags;
}

bool VulkanMemoryAllocator::is_valid_memory_type_for_heap(void *user_context,
                                                          VkPhysicalDeviceMemoryProperties *memory_properties,
                                                          uint32_t memory_type_index,
                                                          uint32_t heap_index) const {

    if (memory_type_index < memory_properties->memoryTypeCount) {
        if (memory_properties->memoryTypes[memory_type_index].heapIndex == heap_index) {
            return true;
        }
    }
    return false;
}

bool VulkanMemoryAllocator::is_valid_memory_type_for_flags(void *user_context,
                                                           VkPhysicalDeviceMemoryProperties *memory_properties,
                                                           uint32_t memory_type_index,
                                                           uint32_t required_flags) const {

    if (memory_type_index < memory_properties->memoryTypeCount) {
        const VkMemoryPropertyFlags property_flags = memory_properties->memoryTypes[memory_type_index].propertyFlags;
        if (required_flags) {
            if ((property_flags & required_flags) != required_flags) {
                return false;
            }
        }
        return true;
    }
    return false;
}

bool VulkanMemoryAllocator::is_preferred_memory_type_for_flags(void *user_context,
                                                               VkPhysicalDeviceMemoryProperties *memory_properties,
                                                               uint32_t memory_type_index,
                                                               uint32_t preferred_flags,
                                                               uint32_t required_flags) const {

    if (memory_type_index < memory_properties->memoryTypeCount) {
        const VkMemoryPropertyFlags property_flags = memory_properties->memoryTypes[memory_type_index].propertyFlags;
        if (required_flags) {
            if ((property_flags & required_flags) != required_flags) {
                return false;
            }
        }

        if (preferred_flags) {
            if ((property_flags & preferred_flags) != preferred_flags) {
                return false;
            }
        }
        return true;
    }
    return false;
}

// --

int VulkanMemoryAllocator::conform(void *user_context, MemoryRequest *request) {

    // NOTE: Vulkan will only allow us to bind device memory to a buffer if the memory requirements are met.
    // So now we have to check those (on every allocation) and potentially recreate the buffer if the requirements
    // don't match the requested VkBuffer's properties. Note that this is the internal storage for the driver,
    // whose size may be required to larger than our requested size (even though we will only ever touch the
    // size of the region we're managing as within our block)

    VkMemoryRequirements memory_requirements = {0};
    uint32_t usage_flags = select_memory_usage(user_context, request->properties);
    int error_code = lookup_requirements(user_context, request->size, usage_flags, &memory_requirements);
    if (error_code != halide_error_code_success) {
        error(user_context) << "VulkanRegionAllocator: Failed to conform block request! Unable to lookup requirements!\n";
        return error_code;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Buffer requirements ("
                   << "requested_size=" << (uint32_t)request->size << ", "
                   << "required_alignment=" << (uint32_t)memory_requirements.alignment << ", "
                   << "required_size=" << (uint32_t)memory_requirements.size << ")\n";
#endif

    // Enforce any alignment constraints reported by the device limits for each usage type
    if (usage_flags & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) {
        if ((request->alignment % this->physical_device_limits.minStorageBufferOffsetAlignment) != 0) {
            request->alignment = this->physical_device_limits.minStorageBufferOffsetAlignment;
        }
    } else if (usage_flags & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) {
        if ((request->alignment % this->physical_device_limits.minUniformBufferOffsetAlignment) != 0) {
            request->alignment = this->physical_device_limits.minUniformBufferOffsetAlignment;
        }
    }

#if defined(HL_VK_DEBUG_MEM)
    const MemoryRequest original_request = *request;
#endif

    conform_memory_request(request, memory_requirements.size, memory_requirements.alignment, config.nearest_multiple);

#if defined(HL_VK_DEBUG_MEM)
    if ((request->size != original_request.size) || (request->alignment != original_request.alignment) || (request->offset != original_request.offset)) {
        debug(nullptr) << "VulkanMemoryAllocator: Adjusting request to match requirements (\n"
                       << "  size = " << (uint64_t)original_request.size << " => " << (uint64_t)request->size << ",\n"
                       << "  alignment = " << (uint64_t)original_request.alignment << " => " << (uint64_t)request->alignment << ",\n"
                       << "  offset = " << (uint64_t)original_request.offset << " => " << (uint64_t)request->offset << ",\n"
                       << "  required.size = " << (uint64_t)memory_requirements.size << ",\n"
                       << "  required.alignment = " << (uint64_t)memory_requirements.alignment << "\n)\n";
    }
#endif

    return halide_error_code_success;
}

int VulkanMemoryAllocator::conform_region_request(void *instance_ptr, MemoryRequest *request) {

    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Conforming region request ("
                   << "user_context=" << user_context << " "
                   << "request=" << (void *)(request) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to conform region request! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanRegionAllocator: Conforming region request ("
                   << "size=" << (uint32_t)request->size << ", "
                   << "offset=" << (uint32_t)request->offset << ", "
                   << "dedicated=" << (request->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(request->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(request->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(request->properties.visibility) << ")\n";
#endif

    return instance->conform(user_context, request);
}

int VulkanMemoryAllocator::allocate_region(void *instance_ptr, MemoryRegion *region) {

    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Allocating region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to allocate region! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (region == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to allocate region! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanRegionAllocator: Allocating region ("
                   << "size=" << (uint32_t)region->allocation.size << ", "
                   << "offset=" << (uint32_t)region->allocation.offset << ", "
                   << "dedicated=" << (region->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(region->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(region->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(region->properties.visibility) << ")\n";
#endif

    uint32_t usage_flags = instance->select_memory_usage(user_context, region->properties);

    VkBufferCreateInfo create_info = {
        VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,  // struct type
        nullptr,                               // struct extending this
        0,                                     // create flags
        region->allocation.size,               // buffer size (in bytes)
        usage_flags,                           // buffer usage flags
        VK_SHARING_MODE_EXCLUSIVE,             // sharing mode
        0, nullptr};

    VkBuffer *buffer = (VkBuffer *)vk_host_malloc(nullptr, sizeof(VkBuffer), 0, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT, instance->alloc_callbacks);
    if (buffer == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to allocate region! Failed to allocate buffer handle!\n";
        return halide_error_code_out_of_memory;
    }

    VkResult result = vkCreateBuffer(instance->device, &create_info, instance->alloc_callbacks, buffer);
    if (result != VK_SUCCESS) {
        // Allocation failed ... collect unused regions and try again ...
        instance->collect(user_context);
        result = vkCreateBuffer(instance->device, &create_info, instance->alloc_callbacks, buffer);
    }
    if (result != VK_SUCCESS) {
        vk_host_free(nullptr, buffer, instance->alloc_callbacks);
        buffer = nullptr;
        error(user_context) << "VulkanRegionAllocator: Failed to create buffer!\n\t"
                            << "vkCreateBuffer returned: " << vk_get_error_name(result) << "\n";
        return halide_error_code_device_malloc_failed;
    }

    // NOTE: Vulkan will only allow us to bind device memory to a buffer if the memory requirements are met.
    // So now we have to check those (on every allocation) and potentially recreate the buffer if the requirements
    // don't match the requested VkBuffer's properties. Note that this is the internal storage for the driver,
    // whose size may be required to larger than our requested size (even though we will only ever touch the
    // size of the region we're managing as within our block)
    VkMemoryRequirements memory_requirements = {0};
    vkGetBufferMemoryRequirements(instance->device, *buffer, &memory_requirements);

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Buffer requirements ("
                   << "requested_size=" << (uint32_t)region->allocation.size << ", "
                   << "required_alignment=" << (uint32_t)memory_requirements.alignment << ", "
                   << "required_size=" << (uint32_t)memory_requirements.size << ")\n";
#endif

    if (memory_requirements.size > region->allocation.size) {
        vkDestroyBuffer(instance->device, *buffer, instance->alloc_callbacks);
#ifdef DEBUG_RUNTIME
        debug(nullptr) << "VulkanMemoryAllocator: Reallocating buffer to match required size ("
                       << (uint64_t)region->allocation.size << " => " << (uint64_t)memory_requirements.size << " bytes) ...\n";
#endif
        create_info.size = memory_requirements.size;
        VkResult result = vkCreateBuffer(instance->device, &create_info, instance->alloc_callbacks, buffer);
        if (result != VK_SUCCESS) {
            error(user_context) << "VulkanRegionAllocator: Failed to recreate buffer!\n\t"
                                << "vkCreateBuffer returned: " << vk_get_error_name(result) << "\n";
            return halide_error_code_device_malloc_failed;
        }
    }

#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkCreateBuffer: Created buffer for device region (" << (uint64_t)region->allocation.size << " bytes) ...\n";
#endif

    RegionAllocator *region_allocator = RegionAllocator::find_allocator(user_context, region);
    if (region_allocator == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate region! Invalid region allocator!\n";
        return halide_error_code_internal_error;
    }

    BlockResource *block_resource = region_allocator->block_resource();
    if (block_resource == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate region! Invalid block resource handle!\n";
        return halide_error_code_internal_error;
    }

    VkDeviceMemory *device_memory = reinterpret_cast<VkDeviceMemory *>(block_resource->memory.handle);
    if (device_memory == nullptr) {
        error(user_context) << "VulkanBlockAllocator: Unable to allocate region! Invalid device memory handle!\n";
        return halide_error_code_internal_error;
    }

    // Finally, bind buffer to the device memory
    result = vkBindBufferMemory(instance->device, *buffer, *device_memory, region->allocation.offset);
    if (result != VK_SUCCESS) {
        error(user_context) << "VulkanRegionAllocator: Failed to bind buffer!\n\t"
                            << "vkBindBufferMemory returned: " << vk_get_error_name(result) << "\n";
        return halide_error_code_generic_error;
    }

    region->handle = (void *)buffer;
    region->is_owner = true;
    instance->region_byte_count += region->allocation.size;
    instance->region_count++;
    return halide_error_code_success;
}

int VulkanMemoryAllocator::deallocate_region(void *instance_ptr, MemoryRegion *region) {
    VulkanMemoryAllocator *instance = reinterpret_cast<VulkanMemoryAllocator *>(instance_ptr);
    if (instance == nullptr) {
        return halide_error_code_success;
    }

    void *user_context = instance->owner_context;
#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanMemoryAllocator: Deallocating region ("
                   << "user_context=" << user_context << " "
                   << "region=" << (void *)(region) << ") ... \n";
#endif

    if ((instance->device == nullptr) || (instance->physical_device == nullptr)) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid device handle!\n";
        return halide_error_code_internal_error;
    }

    if (region == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid pointer!\n";
        return halide_error_code_internal_error;
    }

#if defined(HL_VK_DEBUG_MEM)
    debug(nullptr) << "VulkanRegionAllocator: Deallocating region ("
                   << "size=" << (uint32_t)region->allocation.size << ", "
                   << "offset=" << (uint32_t)region->allocation.offset << ", "
                   << "dedicated=" << (region->dedicated ? "true" : "false") << " "
                   << "usage=" << halide_memory_usage_name(region->properties.usage) << " "
                   << "caching=" << halide_memory_caching_name(region->properties.caching) << " "
                   << "visibility=" << halide_memory_visibility_name(region->properties.visibility) << ")\n";
#endif

    if (region->handle == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid handle!\n";
        return halide_error_code_internal_error;
    }

    VkBuffer *buffer = reinterpret_cast<VkBuffer *>(region->handle);
    if (buffer == nullptr) {
        error(user_context) << "VulkanRegionAllocator: Unable to deallocate region! Invalid buffer handle!\n";
        return halide_error_code_internal_error;
    }

    vkDestroyBuffer(instance->device, *buffer, instance->alloc_callbacks);
#ifdef DEBUG_RUNTIME
    debug(nullptr) << "vkDestroyBuffer: Destroyed buffer for device region (" << (uint64_t)region->allocation.size << " bytes) ...\n";
#endif
    halide_error_code_t error_code = halide_error_code_success;
    region->handle = nullptr;
    if (instance->region_count > 0) {
        instance->region_count--;
    } else {
        error(user_context) << "VulkanRegionAllocator: Region counter invalid ... resetting to zero!\n";
        instance->region_count = 0;
        error_code = halide_error_code_internal_error;
    }

    if (int64_t(instance->region_byte_count) - int64_t(region->allocation.size) >= 0) {
        instance->region_byte_count -= region->allocation.size;
    } else {
        error(user_context) << "VulkanRegionAllocator: Region byte counter invalid ... resetting to zero!\n";
        instance->region_byte_count = 0;
        error_code = halide_error_code_internal_error;
    }
    vk_host_free(nullptr, buffer, instance->alloc_callbacks);
    buffer = nullptr;
    return error_code;
}

size_t VulkanMemoryAllocator::regions_allocated() const {
    return region_count;
}

size_t VulkanMemoryAllocator::bytes_allocated_for_regions() const {
    return region_byte_count;
}

uint32_t VulkanMemoryAllocator::select_memory_usage(void *user_context, MemoryProperties properties) const {
    uint32_t result = 0;
    switch (properties.usage) {
    case MemoryUsage::UniformStorage:
        result |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        break;
    case MemoryUsage::DynamicStorage:
    case MemoryUsage::StaticStorage:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        break;
    case MemoryUsage::TransferSrc:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        break;
    case MemoryUsage::TransferDst:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        break;
    case MemoryUsage::TransferSrcDst:
        result |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        break;
    case MemoryUsage::DefaultUsage:
    case MemoryUsage::InvalidUsage:
    default:
        error(user_context) << "VulkanRegionAllocator: Unable to convert type! Invalid memory usage request!\n\t"
                            << "usage=" << halide_memory_usage_name(properties.usage) << "\n";
        return invalid_usage_flags;
    };

    if (result == invalid_usage_flags) {
        error(user_context) << "VulkanRegionAllocator: Failed to find appropriate memory usage for given properties:\n\t"
                            << "usage=" << halide_memory_usage_name(properties.usage) << " "
                            << "caching=" << halide_memory_caching_name(properties.caching) << " "
                            << "visibility=" << halide_memory_visibility_name(properties.visibility) << "\n";
        return invalid_usage_flags;
    }

    return result;
}

// --------------------------------------------------------------------------

namespace {

// --------------------------------------------------------------------------
// Halide System allocator for host allocations
void *vk_system_malloc(void *user_context, size_t size) {
    return malloc(size);
}

void vk_system_free(void *user_context, void *ptr) {
    free(ptr);
}

// Vulkan host-side allocation
void *vk_host_malloc(void *user_context, size_t size, size_t alignment, VkSystemAllocationScope scope, const VkAllocationCallbacks *callbacks) {
    if (callbacks) {
        return callbacks->pfnAllocation(user_context, size, alignment, scope);
    } else {
        return vk_system_malloc(user_context, size);
    }
}

void vk_host_free(void *user_context, void *ptr, const VkAllocationCallbacks *callbacks) {
    if (callbacks) {
        return callbacks->pfnFree(user_context, ptr);
    } else {
        return vk_system_free(user_context, ptr);
    }
}

VulkanMemoryAllocator *vk_create_memory_allocator(void *user_context,
                                                  VkDevice device,
                                                  VkPhysicalDevice physical_device,
                                                  const VkAllocationCallbacks *alloc_callbacks) {

    SystemMemoryAllocatorFns system_allocator = {vk_system_malloc, vk_system_free};
    VulkanMemoryConfig config = memory_allocator_config;

    // Parse the allocation config string (if specified).
    //
    // `HL_VK_ALLOC_CONFIG=N:N:N` will tell Halide to configure the Vulkan memory
    // allocator use the given constraints specified as three integer values
    // separated by a `:` or `;`. These values correspond to `minimum_block_size`,
    // `maximum_block_size` and `maximum_block_count`.
    //
    const char *alloc_config = vk_get_alloc_config_internal(user_context);
    if (!StringUtils::is_empty(alloc_config)) {
        StringTable alloc_config_values;
        alloc_config_values.parse(user_context, alloc_config, HL_VK_ENV_DELIM);
        if (alloc_config_values.size() > 0) {
            config.maximum_pool_size = atoi(alloc_config_values[0]) * 1024 * 1024;
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.maximum_pool_size << " for maximum pool size (in bytes)\n";
        }
        if (alloc_config_values.size() > 1) {
            config.minimum_block_size = atoi(alloc_config_values[1]) * 1024 * 1024;
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.minimum_block_size << " for minimum block size (in bytes)\n";
        }
        if (alloc_config_values.size() > 2) {
            config.maximum_block_size = atoi(alloc_config_values[2]) * 1024 * 1024;
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.maximum_block_size << " for maximum block size (in bytes)\n";
        }
        if (alloc_config_values.size() > 3) {
            config.maximum_block_count = atoi(alloc_config_values[3]);
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.maximum_block_count << " for maximum block count\n";
        }
        if (alloc_config_values.size() > 4) {
            config.nearest_multiple = atoi(alloc_config_values[4]);
            print(user_context) << "Vulkan: Configuring allocator with " << (uint32_t)config.nearest_multiple << " for nearest multiple\n";
        }
    }

    return VulkanMemoryAllocator::create(user_context,
                                         config, device, physical_device,
                                         system_allocator, alloc_callbacks);
}

int vk_destroy_memory_allocator(void *user_context, VulkanMemoryAllocator *allocator) {
    if (allocator != nullptr) {
        allocator->collect(user_context);
        VulkanMemoryAllocator::destroy(user_context, allocator);
        allocator = nullptr;
    }
    return halide_error_code_success;
}

// --------------------------------------------------------------------------

}  // namespace
}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

// --------------------------------------------------------------------------

extern "C" {

// --------------------------------------------------------------------------

WEAK void halide_vulkan_set_allocation_callbacks(const VkAllocationCallbacks *callbacks) {
    using namespace Halide::Runtime::Internal::Vulkan;
    ScopedSpinLock lock(&custom_allocation_callbacks_lock);
    custom_allocation_callbacks = callbacks;
}

WEAK const VkAllocationCallbacks *halide_vulkan_get_allocation_callbacks(void *user_context) {
    using namespace Halide::Runtime::Internal::Vulkan;
    ScopedSpinLock lock(&custom_allocation_callbacks_lock);
    return custom_allocation_callbacks;
}

// --------------------------------------------------------------------------

}  // extern "C"

#endif  // HALIDE_RUNTIME_VULKAN_MEMORY_H

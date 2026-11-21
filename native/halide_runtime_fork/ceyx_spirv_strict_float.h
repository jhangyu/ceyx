#ifndef CEYX_SPIRV_STRICT_FLOAT_H
#define CEYX_SPIRV_STRICT_FLOAT_H

// [CEYX-FORK] Load-time SPIR-V rewrite for IEEE-per-op float (experiment
// exp/vkstrict). Halide v22.1.0 CodeGen_Vulkan_Dev unstrictifies strict_float ops
// and emits no NoContraction and no float-controls execution modes, so the
// driver may fuse a*b+c or pick either rounding neighbour. Before
// vkCreateShaderModule this rewrite
//   - decorates every OpFAdd / OpFSub / OpFMul result with NoContraction;
//   - declares RoundingModeRTE, DenormPreserve and SignedZeroInfNanPreserve
//     (32-bit) on every entry point the device reports support for
//     (VkPhysicalDeviceFloatControlsProperties), with their capabilities and,
//     below SPIR-V 1.4, the SPV_KHR_float_controls extension.
// Env CEYX_VK_STRICT_SPIRV=0 loads the module unchanged (the red variant).
// Env CEYX_VK_SPIRV_DUMP=<dir> writes each loaded module to
// <dir>/module_<n>.spv and prints one [VkStrict] summary line to stderr.
// Include from vulkan_resources.h after dng_vk_pipeline_cache_persist.h
// (it reuses that header's fopen declaration).

namespace Halide {
namespace Runtime {
namespace Internal {
namespace Vulkan {

constexpr uint32_t kSpvOpExtension = 10;
constexpr uint32_t kSpvOpMemoryModel = 14;
constexpr uint32_t kSpvOpEntryPoint = 15;
constexpr uint32_t kSpvOpExecutionMode = 16;
constexpr uint32_t kSpvOpCapability = 17;
constexpr uint32_t kSpvOpFunction = 54;
constexpr uint32_t kSpvOpVariable = 59;
constexpr uint32_t kSpvOpDecorate = 71;
constexpr uint32_t kSpvOpFAdd = 129;
constexpr uint32_t kSpvOpFSub = 131;
constexpr uint32_t kSpvOpFMul = 133;
constexpr uint32_t kSpvOpFDiv = 136;
constexpr uint32_t kSpvOpExtInst = 12;
constexpr uint32_t kSpvOpExecutionModeId = 331;
constexpr uint32_t kSpvDecorationNoContraction = 42;
constexpr uint32_t kSpvModeDenormPreserve = 4459;
constexpr uint32_t kSpvModeSignedZeroInfNanPreserve = 4461;
constexpr uint32_t kSpvModeRoundingModeRTE = 4462;
constexpr uint32_t kSpvCapDenormPreserve = 4464;
constexpr uint32_t kSpvCapSignedZeroInfNanPreserve = 4466;
constexpr uint32_t kSpvCapRoundingModeRTE = 4467;
constexpr uint32_t kSpvVersion14 = 0x00010400;
constexpr uint32_t kSpvHeaderWords = 5;
constexpr uint32_t kFloatControlsWidth = 32;
// "SPV_KHR_float_controls" + NUL = 23 bytes = 6 words.
constexpr uint32_t kFloatControlsExtWords = 6;
constexpr int kMaxModes = 3;

WEAK int ceyx_vkstrict_module_counter = 0;

WEAK bool ceyx_vkstrict_enabled() {
    const char *v = getenv("CEYX_VK_STRICT_SPIRV");
    return !(v != nullptr && v[0] == '0' && v[1] == '\0');
}

WEAK bool ceyx_spv_types_section(uint32_t op) {
    // Types (OpTypeVoid..OpTypeForwardPointer), constants (OpConstantTrue..
    // OpSpecConstantOp), global OpVariable, or the first OpFunction.
    return (op >= 19 && op <= 39) || (op >= 41 && op <= 52) || op == kSpvOpVariable || op == kSpvOpFunction;
}

class CeyxVkStrictLogger : public StackPrinter<StringStreamPrinterType, 256> {
public:
    explicit CeyxVkStrictLogger(void *uc)
        : StackPrinter<StringStreamPrinterType, 256>(uc) {
        *this << "[VkStrict] ";
    }
    ~CeyxVkStrictLogger() {
        write(STDERR_FILENO, str(), size());
    }
};

// Returns a malloc'ed rewritten module (caller frees) and its size, or
// nullptr when the rewrite is off. A malformed module is an error.
WEAK uint32_t *ceyx_spirv_make_strict(void *user_context, VulkanMemoryAllocator *allocator,
                                      const uint32_t *words, size_t word_count, size_t *out_word_count,
                                      bool *failed) {
    *failed = false;
    const bool enabled = ceyx_vkstrict_enabled();
    const char *dump_dir = getenv("CEYX_VK_SPIRV_DUMP");
    if (!enabled && dump_dir == nullptr) {
        return nullptr;
    }
    if (word_count < kSpvHeaderWords || words[0] != 0x07230203u) {
        error(user_context) << "Vulkan: [VkStrict] expected SPIR-V magic 0x07230203, got word0=" << (word_count ? words[0] : 0)
                            << " words=" << (uint64_t)word_count << "\n";
        *failed = true;
        return nullptr;
    }

    // Device float-controls support decides which modes are declared.
    bool rte = false, denorm = false, szinp = false;
    if (enabled) {
        if (vkGetPhysicalDeviceProperties2 == nullptr) {
            error(user_context) << "Vulkan: [VkStrict] vkGetPhysicalDeviceProperties2 is unavailable; cannot read float controls\n";
            *failed = true;
            return nullptr;
        }
        VkPhysicalDeviceFloatControlsProperties fc = {};
        fc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES;
        VkPhysicalDeviceProperties2 p2 = {};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &fc;
        vkGetPhysicalDeviceProperties2(allocator->current_physical_device(), &p2);
        rte = fc.shaderRoundingModeRTEFloat32 == VK_TRUE;
        denorm = fc.shaderDenormPreserveFloat32 == VK_TRUE;
        szinp = fc.shaderSignedZeroInfNanPreserveFloat32 == VK_TRUE;
    }

    // Pass 1: section boundaries, entry points, float op results.
    size_t cap_end = kSpvHeaderWords, modes_end = 0, types_begin = 0;
    bool seen_memory_model = false, has_ext = false;
    bool has_cap_rte = false, has_cap_denorm = false, has_cap_szinp = false;
    int entry_points = 0, fadd = 0, fsub = 0, fmul = 0, fdiv = 0, ext_inst = 0;
    for (size_t at = kSpvHeaderWords; at < word_count;) {
        const uint32_t count = words[at] >> 16, op = words[at] & 0xffffu;
        if (count == 0 || at + count > word_count) {
            error(user_context) << "Vulkan: [VkStrict] malformed instruction at word " << (uint64_t)at << " op=" << op
                                << " count=" << count << " module words=" << (uint64_t)word_count << "\n";
            *failed = true;
            return nullptr;
        }
        if (op == kSpvOpCapability) {
            cap_end = at + count;
            has_cap_rte |= words[at + 1] == kSpvCapRoundingModeRTE;
            has_cap_denorm |= words[at + 1] == kSpvCapDenormPreserve;
            has_cap_szinp |= words[at + 1] == kSpvCapSignedZeroInfNanPreserve;
        } else if (op == kSpvOpExtension) {
            has_ext |= memcmp(&words[at + 1], "SPV_KHR_float_controls", 23) == 0;
        } else if (op == kSpvOpMemoryModel) {
            seen_memory_model = true;
            modes_end = at + count;
        } else if (op == kSpvOpEntryPoint || op == kSpvOpExecutionMode || op == kSpvOpExecutionModeId) {
            entry_points += op == kSpvOpEntryPoint;
            modes_end = at + count;
        } else if (types_begin == 0 && ceyx_spv_types_section(op)) {
            types_begin = at;
        }
        fadd += op == kSpvOpFAdd;
        fsub += op == kSpvOpFSub;
        fmul += op == kSpvOpFMul;
        fdiv += op == kSpvOpFDiv;
        ext_inst += op == kSpvOpExtInst;
        at += count;
    }
    if (!seen_memory_model || types_begin == 0 || entry_points == 0) {
        error(user_context) << "Vulkan: [VkStrict] expected OpMemoryModel, an entry point and a types section; got memory_model="
                            << seen_memory_model << " entries=" << entry_points << " types_begin=" << (uint64_t)types_begin << "\n";
        *failed = true;
        return nullptr;
    }

    const uint32_t modes[kMaxModes] = {kSpvModeRoundingModeRTE, kSpvModeDenormPreserve, kSpvModeSignedZeroInfNanPreserve};
    const uint32_t caps[kMaxModes] = {kSpvCapRoundingModeRTE, kSpvCapDenormPreserve, kSpvCapSignedZeroInfNanPreserve};
    const bool want[kMaxModes] = {enabled && rte, enabled && denorm, enabled && szinp};
    const bool have_cap[kMaxModes] = {has_cap_rte, has_cap_denorm, has_cap_szinp};
    int mode_count = 0, new_caps = 0;
    for (int m = 0; m < kMaxModes; m++) {
        mode_count += want[m];
        new_caps += want[m] && !have_cap[m];
    }
    const bool add_ext = mode_count > 0 && !has_ext && words[1] < kSpvVersion14;
    const int decorations = enabled ? (fadd + fsub + fmul) : 0;
    const size_t extra = (size_t)new_caps * 2 + (add_ext ? 1 + kFloatControlsExtWords : 0) +
                         (size_t)entry_points * mode_count * 4 + (size_t)decorations * 3;
    uint32_t *out = (uint32_t *)malloc((word_count + extra) * sizeof(uint32_t));
    if (out == nullptr) {
        error(user_context) << "Vulkan: [VkStrict] out of memory for " << (uint64_t)(word_count + extra) << " words\n";
        *failed = true;
        return nullptr;
    }

    // Pass 2: copy sections, inserting at the three boundaries.
    size_t n = 0;
    auto copy = [&](size_t from, size_t to) {
        memcpy(out + n, words + from, (to - from) * sizeof(uint32_t));
        n += to - from;
    };
    copy(0, cap_end);
    for (int m = 0; m < kMaxModes; m++) {
        if (want[m] && !have_cap[m]) {
            out[n++] = (2u << 16) | kSpvOpCapability;
            out[n++] = caps[m];
        }
    }
    if (add_ext) {
        out[n++] = ((1u + kFloatControlsExtWords) << 16) | kSpvOpExtension;
        memset(out + n, 0, kFloatControlsExtWords * sizeof(uint32_t));
        memcpy(out + n, "SPV_KHR_float_controls", 23);
        n += kFloatControlsExtWords;
    }
    copy(cap_end, modes_end);
    for (size_t at = kSpvHeaderWords; at < modes_end; at += words[at] >> 16) {
        if ((words[at] & 0xffffu) != kSpvOpEntryPoint) {
            continue;
        }
        for (int m = 0; m < kMaxModes; m++) {
            if (want[m]) {
                out[n++] = (4u << 16) | kSpvOpExecutionMode;
                out[n++] = words[at + 2];  // entry point id
                out[n++] = modes[m];
                out[n++] = kFloatControlsWidth;
            }
        }
    }
    copy(modes_end, types_begin);
    if (enabled) {
        for (size_t at = types_begin; at < word_count; at += words[at] >> 16) {
            const uint32_t op = words[at] & 0xffffu;
            if (op == kSpvOpFAdd || op == kSpvOpFSub || op == kSpvOpFMul) {
                out[n++] = (3u << 16) | kSpvOpDecorate;
                out[n++] = words[at + 2];  // result id
                out[n++] = kSpvDecorationNoContraction;
            }
        }
    }
    copy(types_begin, word_count);
    *out_word_count = n;

    if (dump_dir != nullptr) {
        const int index = __atomic_fetch_add(&ceyx_vkstrict_module_counter, 1, __ATOMIC_SEQ_CST);
        char path[768];
        const size_t len = strlen(dump_dir);
        bool written = false;
        if (len + 32 < sizeof(path)) {
            memcpy(path, dump_dir, len);
            char *p = path + len;
            const char *prefix = "/module_";
            memcpy(p, prefix, 8);
            p += 8;
            char digits[12];
            int d = 0;
            for (int v = index; d == 0 || v > 0; v /= 10) {
                digits[d++] = (char)('0' + v % 10);
            }
            while (d > 0) {
                *p++ = digits[--d];
            }
            memcpy(p, ".spv", 5);
            void *f = fopen(path, "wb");
            if (f != nullptr) {
                written = fwrite(out, sizeof(uint32_t), n, f) == n;
                written = (fclose(f) == 0) && written;
            }
        }
        if (!written) {
            error(user_context) << "Vulkan: [VkStrict] could not write module dump under " << dump_dir << "\n";
            free(out);
            *failed = true;
            return nullptr;
        }
        CeyxVkStrictLogger(user_context) << "module=" << index << " enabled=" << enabled << " spirv_version=" << words[1]
                                         << " entries=" << entry_points << " fadd=" << fadd << " fsub=" << fsub
                                         << " fmul=" << fmul << " fdiv=" << fdiv << " ext_inst=" << ext_inst
                                         << " no_contraction=" << decorations << " rte=" << want[0] << " denorm=" << want[1]
                                         << " szinp=" << want[2] << "\n";
        CeyxVkStrictLogger(user_context) << "module=" << index << " words=" << (uint64_t)n << " file=" << path << "\n";
    }
    if (!enabled) {
        free(out);
        return nullptr;
    }
    return out;
}

}  // namespace Vulkan
}  // namespace Internal
}  // namespace Runtime
}  // namespace Halide

#endif  // CEYX_SPIRV_STRICT_FLOAT_H

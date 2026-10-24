// LibRawFrontendContext coverage: one processor, open_file + unpack, borrowed
// view, backend observability, and recycle lifecycle. Both backends running on
// one file is covered by test_libraw_adapter.
//
// Usage: --manifest <path>. Missing corpus files are SKIPped by name; a
// present file that misbehaves is a FAIL.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "libraw_frontend.h"
#include "raw_test_support.h"
#include "test_report.h"

namespace {

int checked = 0;

void report(const char* name, const char* id, bool ok, const char* detail) {
    const std::string full_name = id ? std::string(id) + " " + name : std::string(name);
    test_report::report("LibRawFrontend", full_name.c_str(), ok, detail);
}

using Sample = raw_test_support::RawManifestSample;
using raw_test_support::fileExists;

std::vector<Sample> loadManifest(const char* path) {
    return raw_test_support::loadRawManifest(path);
}

// Unpacks running at the same time; see the lane comment in main().
constexpr int kConcurrentUnpacks = 2;

// What the corpus checks read from one sample's context, captured on the
// unpacking thread so the context can close there.
struct UnpackOutcome {
    const Sample* sample = nullptr;
    bool file_missing = false;
    RawErrorCode rc = kRawSuccess;
    const char* backend = "";
    RawFrontend frontend = kRawFrontendLibRaw;
    double raw_unpack_ms = 0.0;
    uint32_t vendor_curve_applied = 0;
    int64_t row_stride_bytes = 0;
    int64_t raw_repack_bytes = 0;
    uint32_t width = 0;
    bool open_after_double_recycle = true;
};

void unpackAndObserve(UnpackOutcome& outcome) {
    LibRawFrontendContext ctx;
    outcome.rc = ctx.open_and_unpack(outcome.sample->path.c_str());
    const RawDecodeDiagnostics& d = ctx.diagnostics();
    const RawPlaneView& v = ctx.raw_view().plane;
    outcome.backend = raw_backend_name(d.unpack_backend);
    outcome.frontend = d.frontend;
    outcome.raw_unpack_ms = d.raw_unpack_ms;
    outcome.vendor_curve_applied = ctx.raw_view().vendor_curve_applied;
    outcome.row_stride_bytes = v.row_stride_bytes;
    outcome.raw_repack_bytes = d.raw_repack_bytes;
    outcome.width = v.width;
    // recycle() must be idempotent and must close the view.
    ctx.recycle();
    ctx.recycle();
    outcome.open_after_double_recycle = ctx.is_open();
}

// Round-3 review finding F2: the frontend used to accept ANY non-null
// raw_image. LibRaw aliases raw_image onto the 4-component imgdata.image for
// the sRAW / legacy decoders (third_party/libraw/src/decoders/unpack.cpp:436,
// raw_pitch = width*8), producing a borrowed view whose stride implies 8 bytes
// per pixel while the view claims 2 — and raw_validate_gpu_input cannot catch
// it, because an over-large stride passes every stride rule.
//
// No in-repo corpus file uses a legacy decoder, so the gate is covered as a
// truth table over LibRaw's own allocation predicate (unpack.cpp:382). Cases
// marked [F2] are the ones that the pre-fix `raw_image != nullptr` logic gets
// wrong; the rest pin down what must keep being accepted.
void checkAcceptanceGate() {
    // Distinct, non-null addresses standing in for LibRaw's buffers.
    unsigned short store_a = 0, store_b = 0;
    const void* const kAllocA = &store_a;
    const void* const kAllocB = &store_b;
    const uint32_t kBayerFilters = 0x94949494u;   // RGGB
    const uint32_t kXTransFilters = 9u;

    struct Case {
        const char* id;
        const void* raw_alloc;
        const void* raw_image;
        uint32_t filters;
        uint32_t colors;
        bool expect_accept;
    };

    const Case cases[] = {
        // Accepted: LibRaw's own Bayer branch (unpack.cpp:392-398).
        {"gate-bayer-own-store", kAllocA, kAllocA, kBayerFilters, 3, true},
        {"gate-xtrans-own-store", kAllocA, kAllocA, kXTransFilters, 3, true},
        // Accepted: monochrome (colors == 1) is the second half of :382.
        {"gate-monochrome", kAllocA, kAllocA, 0, 1, true},
        // Accepted: RawSpeed3 assigns raw_image = rs3ret.pixeldata and leaves
        // raw_alloc null (unpack.cpp:189). Also the phase-one reuse path
        // (src/utils/phaseone_processing.cpp:35-37). Must NOT be rejected.
        {"gate-rawspeed3-no-alloc", nullptr, kAllocA, kBayerFilters, 3, true},
        // [F2] sRAW / legacy: raw_alloc = 0 and raw_image aliases the
        // 4-component imgdata.image (unpack.cpp:429-437).
        {"gate-sraw-alias-3color", nullptr, kAllocA, 0, 3, false},
        {"gate-legacy-alias-4color", nullptr, kAllocA, 0, 4, false},
        // [F2] a raw store exists but raw_image is not it: color3/color4/float
        // allocations that leave a stale raw_image pointer behind.
        {"gate-alloc-image-mismatch", kAllocB, kAllocA, kBayerFilters, 3, false},
        // Pre-existing behaviour: nothing decoded into raw_image.
        {"gate-null-raw-image", kAllocA, nullptr, kBayerFilters, 3, false},
    };

    for (const Case& c : cases) {
        const bool got = raw_frontend_pixels_live_in_raw_image(
            c.raw_alloc, c.raw_image, c.filters, c.colors);
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "alloc=%s image=%s filters=0x%x colors=%u -> accept=%d want=%d",
                      c.raw_alloc ? "set" : "null", c.raw_image ? "set" : "null",
                      c.filters, c.colors, got ? 1 : 0, c.expect_accept ? 1 : 0);
        report("", c.id, got == c.expect_accept, detail);
    }
}

// Round 2 Task 2.4, acceptance bullet 1: synthetic identity curve -> flag 0;
// one perturbed entry -> flag 1. Pure function, no LibRaw instance needed.
void checkVendorCurveGate() {
    static uint16_t identity[8];
    for (uint16_t i = 0; i < 8; ++i) identity[i] = i;
    {
        const bool got = raw_frontend_vendor_curve_applied(identity, 8);
        report("vendor-curve-identity", nullptr, got == false,
               got ? "flag=1 want=0" : "flag=0 want=0");
    }
    {
        static uint16_t perturbed[8];
        for (uint16_t i = 0; i < 8; ++i) perturbed[i] = i;
        perturbed[5] = 999;  // one perturbed entry
        const bool got = raw_frontend_vendor_curve_applied(perturbed, 8);
        report("vendor-curve-perturbed", nullptr, got == true,
               got ? "flag=1 want=1" : "flag=0 want=1");
    }
    {
        // Null curve: nothing to detect, must not crash.
        const bool got = raw_frontend_vendor_curve_applied(nullptr, 8);
        report("vendor-curve-null", nullptr, got == false,
               got ? "flag=1 want=0" : "flag=0 want=0");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const char* manifest = "native/tests/raw_corpus_manifest.json";
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--manifest") == 0) manifest = argv[i + 1];
    }

    // Corpus-independent: the F2 acceptance gate truth table.
    checkAcceptanceGate();
    checkVendorCurveGate();

    const std::vector<Sample> samples = loadManifest(manifest);
    if (samples.empty()) {
        std::printf("[LibRawFrontend] FAIL manifest %s yielded no samples\n", manifest);
        return 1;
    }

    // One entry per routing class, in manifest order. Missing files are
    // reported as skips in that same order.
    std::vector<UnpackOutcome> outcomes;
    std::set<std::string> routing_classes_seen;
    for (const Sample& s : samples) {
        if (!fileExists(s.path)) {
            UnpackOutcome missing;
            missing.sample = &s;
            missing.file_missing = true;
            outcomes.push_back(missing);
            continue;
        }
        if (s.id.rfind("malformed_", 0) == 0) continue;  // Task 13 owns these
        // Backend routing is decided per camera body: a second sample of the
        // same (camera, backend, layout) adds an unpack and no routing case.
        // Its pixels stay covered by test_raw_end_to_end's hash gate.
        const std::string routing_class =
            s.camera + "|" + s.expect_backend + "|" + s.expect_layout;
        if (!routing_classes_seen.insert(routing_class).second) continue;
        if (s.expect_error != "kRawSuccess" && s.expect_error != "kRawErrLayoutUnsupported") continue;
        UnpackOutcome pending;
        pending.sample = &s;
        outcomes.push_back(pending);
    }

    // The unpacks are the whole cost of this case. Each LibRaw decoder of the
    // compressed formats keeps only part of the machine busy (its stream
    // splits into at most a handful of strips, or an ordered tile chain), so
    // two unpacks at a time fill it; more than two made every unpack slower.
    // Every check reads only its own sample's context, which never crosses
    // threads; the reports below stay on this thread, in manifest order.
    std::atomic<size_t> next_outcome{0};
    auto unpack_lane = [&outcomes, &next_outcome]() {
        for (size_t index; (index = next_outcome.fetch_add(1)) < outcomes.size();) {
            if (!outcomes[index].file_missing) unpackAndObserve(outcomes[index]);
        }
    };
    std::vector<std::thread> lanes;
    for (int lane = 1; lane < kConcurrentUnpacks; ++lane) lanes.emplace_back(unpack_lane);
    unpack_lane();
    for (std::thread& lane : lanes) lane.join();

    // The borrowed-view and recycle checks run on the first Bayer context the
    // corpus loop opens, so they cost no extra unpack.
    bool bayer_lifecycle_checked = false;
    for (const UnpackOutcome& o : outcomes) {
        const Sample& s = *o.sample;
        if (o.file_missing) {
            test_report::reportSkip("LibRawFrontend", s.id.c_str(), "missing-file");
            continue;
        }
        char detail[256];
        // Both expected outcomes must UNPACK successfully; layout rejection happens later.
        std::snprintf(detail, sizeof(detail),
                      "backend=%s pitch=%lld want_backend=%s rc=%s",
                      o.backend, static_cast<long long>(o.row_stride_bytes),
                      s.expect_backend.c_str(), raw_error_name(o.rc));
        const bool ok = (o.rc == kRawSuccess) &&
                        (s.expect_backend.empty() || s.expect_backend == o.backend);
        report("", s.id.c_str(), ok, detail);
        ++checked;

        if (o.rc == kRawSuccess) {
            report("frontend-is-libraw", s.id.c_str(),
                   o.frontend == kRawFrontendLibRaw, "frontend=libraw");
            report("unpack-timed", s.id.c_str(), o.raw_unpack_ms > 0.0,
                   "raw_unpack_ms>0");
        }

        // Round 2 Task 2.4: census the vendor-curve flag for every
        // successfully-unpacked corpus file (acceptance bullet: census
        // line per id in route_census.md / round2_vendor_curve.md).
        if (o.rc == kRawSuccess) {
            std::printf("[VendorCurveCensus] id=%s vendor_curve_applied=%u\n",
                        s.id.c_str(), o.vendor_curve_applied);
        }

        if (s.expect_layout == "bayer2x2" && o.rc == kRawSuccess &&
            !bayer_lifecycle_checked) {
            bayer_lifecycle_checked = true;
            // Borrowed view: no repack, and the stride is LibRaw's raw_pitch verbatim.
            std::snprintf(detail, sizeof(detail),
                          "%s repack_bytes=%lld stride=%lld width=%u", s.id.c_str(),
                          static_cast<long long>(o.raw_repack_bytes),
                          static_cast<long long>(o.row_stride_bytes), o.width);
            report("borrowed-view no-repack", nullptr,
                   o.raw_repack_bytes == 0 &&
                       o.row_stride_bytes >= static_cast<int64_t>(o.width) * 2,
                   detail);

            // recycle() must be idempotent and must close the view.
            report("recycle-idempotent", nullptr, !o.open_after_double_recycle,
                   "is_open=false");
        }
    }
    if (!bayer_lifecycle_checked) {
        test_report::reportSkip("LibRawFrontend", "borrowed-view/recycle",
                                "no-bayer-sample");
    }

    {
        // P19: X3F pixels land in rawdata.color3_image, never rawdata.raw_image
        // (third_party/libraw/src/x3f/x3f_parse_process.cpp:588-640). This
        // truth table is the whole acceptance rule, and it needs no sample file
        // -- which is the point, because this checkout has no .x3f.
        int dummy_alloc = 0;
        int dummy = 0;
        void* alloc = &dummy_alloc;
        void* other = &dummy;   // any distinct address

        const struct {
            const char* name;
            const void* raw_alloc;
            const void* color3;
            uint32_t filters;
            uint32_t colors;
            bool want;
        } cases[] = {
            {"x3f_normal",          alloc,   alloc,   0u, 3u, true},
            {"null_color3",         alloc,   nullptr, 0u, 3u, false},
            {"alloc_elsewhere",     other,   alloc,   0u, 3u, false},
            {"no_alloc_recorded",   nullptr, alloc,   0u, 3u, true},
            {"cfa_contradiction",   alloc,   alloc,   9u, 3u, false},
            {"bayer_contradiction", alloc,   alloc,   0x94949494u, 3u, false},
            {"four_components",     alloc,   alloc,   0u, 4u, false},
            {"one_component",       alloc,   alloc,   0u, 1u, false},
        };

        for (const auto& c : cases) {
            const bool got = raw_frontend_pixels_live_in_color3_image(
                c.raw_alloc, c.color3, c.filters, c.colors);
            char detail[160];
            std::snprintf(detail, sizeof(detail), "case=%s got=%d want=%d",
                          c.name, static_cast<int>(got), static_cast<int>(c.want));
            report("color3-predicate-truth-table", nullptr, got == c.want, detail);
        }
    }

    if (checked == 0) {
        report("corpus-present", nullptr, false, "no corpus files were present");
    }
    return test_report::finish("LibRawFrontend");
}

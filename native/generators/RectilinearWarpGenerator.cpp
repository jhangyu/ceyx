#include "Halide.h"
#include "dng_halide_utils.h"

using namespace Halide;

// The standalone warps of the GPU opcode chain, both SDK lens models:
// WarpRectilinear (an OpcodeList3 that is not a sole WarpRectilinear, and
// every WarpRectilinear in OpcodeList1/2) and WarpFisheye (every list). A sole
// WarpRectilinear in OpcodeList3 is fused into Stage3 by DngDemosaicWarp; all
// use the one exact warp expression (build_exact_warp_expr), so the output
// equals the DNG SDK's Apply.
class RectilinearWarp : public Halide::Generator<RectilinearWarp> {
public:
    // The SDK's radial ratio: rectilinear (define_exact_warp, warp_mode picks
    // the GetSrcPixelPosition branch) or fisheye (define_exact_fisheye_warp,
    // always the radial-only branch; warp_mode is then unused).
    GeneratorParam<WarpLensModel> lens{"lens", WarpLensModel::kRectilinear,
                                       {{"rectilinear", WarpLensModel::kRectilinear},
                                        {"fisheye", WarpLensModel::kFisheye}}};
    // 3: interleaved RGB (x, y, c). 1: the 2-D one-plane image (x, y) of the
    // chain; the SDK warps its single plane with plane 0's coefficients.
    GeneratorParam<int> planes{"planes", ceyx_exact_warp::kChannels};
    // The image's pixel range: 65535, or 255 for an 8-bit image widened into
    // the chain's uint16 storage (the SDK loads and stores with the range).
    GeneratorParam<int> pixel_range{"pixel_range", static_cast<int>(kSdkPixelRange16)};
    // uint16, or float32 for a float image (the SDK warps its floats as they
    // are and stores the pinned result unchanged; pixel_range is then unused).
    GeneratorParam<Type> pixel{"pixel", UInt(16)};
    Input<Buffer<>> src{"src"};                 // type and dimensions: configure()
    // Argument words: ceyx_exact_warp in include/dng_warp_halide.h.
    Input<Buffer<uint32_t>> params{"params", 1};
    Input<int32_t> warp_mode{"warp_mode"};
    Input<int32_t> origin_x{"origin_x"};          // SDK bounds.l
    Input<int32_t> origin_y{"origin_y"};          // SDK bounds.t
    Input<Buffer<uint32_t>> row_terms{"row_terms", 2};  // word, buffer row
    Input<Buffer<uint32_t>> col_terms{"col_terms", 2};  // word, buffer column
    Input<Buffer<int32_t>> tile_bounds{"tile_bounds", 3};  // bound(4), tile_x, tile_y

    Output<Buffer<>> dst{"dst"};
    Func src_clamped{"src_clamped"};
    Func one_plane_warp{"one_plane_warp"};  // planes == 1: the warp of plane 0
    ExactWarpSharedTerms shared_terms;
    ExactFisheyeTerms fisheye_terms;  // lens == fisheye only

    void configure() {
        if (planes != 1 && planes != ceyx_exact_warp::kChannels) {
            throw CompileError("rectilinear_warp planes must be 1 or " +
                               std::to_string(ceyx_exact_warp::kChannels) + ", got " +
                               std::to_string(static_cast<int>(planes)));
        }
        if (pixel_range != static_cast<int>(kSdkPixelRange8) && pixel_range != static_cast<int>(kSdkPixelRange16)) {
            throw CompileError("rectilinear_warp pixel_range must be " + std::to_string(kSdkPixelRange8) +
                               " or " + std::to_string(kSdkPixelRange16) + ", got " +
                               std::to_string(static_cast<int>(pixel_range)));
        }
        const Type type = pixel;
        if (type != UInt(16) && type != Float(32)) {
            std::ostringstream message;
            message << "rectilinear_warp pixel must be uint16 or float32, got " << type;
            throw CompileError(message.str());
        }
        const int dimensions = planes == 1 ? 2 : 3;
        src.set_dimensions(dimensions);
        dst.set_dimensions(dimensions);
        src.set_type(type);
        dst.set_type(type);
    }

    void generate() {
        Var x("x"), y("y"), c("c");
        const bool rgb = planes == ceyx_exact_warp::kChannels;

        // Stage3 RGB interleaved buffers; a one-plane buffer keeps the
        // default dense x stride.
        if (rgb) {
            src.dim(0).set_stride(3);
            src.dim(2).set_bounds(0, 3);
            src.dim(2).set_stride(1);
        }
        tile_bounds.dim(0).set_bounds(0, 4);
        if (rgb) {
            dst.dim(0).set_stride(3);
            dst.dim(2).set_bounds(0, 3);
            dst.dim(2).set_stride(1);
        }

        // Clamps to the bounds of the buffer passed in (the SDK's edge_repeat
        // read): the host passes either the whole frame or a row band that
        // contains every tap of the output tile and reaches the frame edge
        // wherever a tap does, so the clamp is exact.
        Expr clamped_x = clamp(x, src.dim(0).min(), src.dim(0).min() + src.dim(0).extent() - 1);
        Expr clamped_y = clamp(y, src.dim(1).min(), src.dim(1).min() + src.dim(1).extent() - 1);
        const Type type = pixel;
        // uint16 samples widen to int32; float samples are carried as their bits.
        auto widen = [&](Expr sample) {
            return type == Float(32) ? reinterpret(UInt(32), sample) : cast<int32_t>(sample);
        };
        if (rgb) {
            src_clamped(x, y, c) = widen(src(clamped_x, clamped_y, clamp(c, 0, src.dim(2).extent() - 1)));
        } else {
            src_clamped(x, y, c) = widen(src(clamped_x, clamped_y));
        }

        ExactWarpBindings in;
        in.param = [&](Expr word) { return params(word); };
        in.row = [&](int word, Expr row) { return row_terms(word, row); };
        in.col = [&](int word, Expr column) { return col_terms(word, column); };
        // The host already clamps the tile indices into the grid; the clamp here only
        // gives Halide the bound of tile_bounds dims 1 and 2.
        in.tile_bounds = [&](int kind, Expr tx, Expr ty) {
            return tile_bounds(kind, clamp(tx, 0, tile_bounds.dim(1).extent() - 1),
                               clamp(ty, 0, tile_bounds.dim(2).extent() - 1));
        };
        in.mode = warp_mode;
        in.origin_x = origin_x;
        in.origin_y = origin_y;
        in.pixel_range = static_cast<uint32_t>(static_cast<int>(pixel_range));
        in.pixel = type;
        in.sample = [&](Expr sx, Expr sy, Expr sc) { return src_clamped(sx, sy, sc); };
        auto define_warp = [&](Func output) {
            if (lens == WarpLensModel::kFisheye) {
                define_exact_fisheye_warp(output, x, y, c, in, shared_terms, fisheye_terms);
            } else {
                define_exact_warp(output, x, y, c, in, shared_terms);
            }
        };
        if (rgb) {
            define_warp(dst);
        } else {
            // Plane 0's parameter block (the host propagates plane 0 to every
            // block, as the SDK's PropagateToAllPlanes does).
            define_warp(one_plane_warp);
            dst(x, y) = one_plane_warp(x, y, 0);
        }
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c");
        const bool rgb = planes == ceyx_exact_warp::kChannels;
        const bool fisheye = lens == WarpLensModel::kFisheye;

        if (get_target().has_gpu_feature() && fisheye) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            // GuardWithIf: an image may be smaller than one tile (the SDK
            // accepts any size), where the default ShiftInwards tail would
            // write outside the output buffer.
            // The channel loop is NOT unrolled, same rule and reason as the
            // rectilinear RGB schedule below: three unrolled copies of the
            // per-channel ratio and the exact-warp resample made the 3-plane
            // fisheye module 321k SPIR-V words (4.9 s first pipeline compile
            // on Adreno, 2026-11-22). Same bytes either way.
            if (rgb) {
                dst.bound(c, 0, 3)
                   .reorder(c, x, y)
                   .gpu_tile(x, y, xo, yo, xi, yi, 8, 8, TailStrategy::GuardWithIf);
            } else {
                dst.gpu_tile(x, y, xo, yo, xi, yi, 8, 8, TailStrategy::GuardWithIf);
            }
            // Once per pixel for all planes, in the thread's registers.
            fisheye_terms.radius.compute_at(dst, xi);
            fisheye_terms.angle.compute_at(dst, xi);
            shared_terms.clip_window.compute_at(dst, xi);
            // Each channel's tap in that channel's iteration.
            shared_terms.tap.compute_at(dst, rgb ? c : xi);
        } else if (get_target().has_gpu_feature()) {
            Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
            if (rgb) {
                // The 3-plane uint16 archive predates the tail-strategy rule
                // and keeps its schedule (ShiftInwards: an image smaller than
                // one tile would be written out of bounds; open defect in the
                // OL2 parking lot, kept so the archive's statement stays
                // unchanged); the float archive guards its tail.
                const TailStrategy tail = pixel == UInt(16) ? TailStrategy::Auto : TailStrategy::GuardWithIf;
                // The channel loop is NOT unrolled (the fused kernels'
                // rule, RawBayerFusedRenderGenerator.cpp schedule_source):
                // three unrolled copies of the exact-warp body made this the
                // largest SPIR-V module of the library (137k words); its
                // first pipeline compile cost 0.78 s on Mali and 0.96 s on
                // Adreno, against 0.24 s and 0.31 s with the loop (cold
                // VkPipelineCache, 2026-11-22). Same bytes either way.
                dst.bound(c, 0, 3)
                   .reorder(c, x, y)
                   .gpu_tile(x, y, xo, yo, xi, yi, 8, 8, tail);
            } else {
                // GuardWithIf: a one-plane image may be smaller than one tile
                // (the SDK accepts any size; it then runs as a single tile),
                // where the default ShiftInwards tail would write before the
                // output buffer.
                dst.gpu_tile(x, y, xo, yo, xi, yi, 8, 8, TailStrategy::GuardWithIf);
            }
            // Once per pixel for all three channels, in the thread's registers.
            shared_terms.radius_squared.compute_at(dst, xi);
            shared_terms.tangential_sums.compute_at(dst, xi);
            shared_terms.clip_window.compute_at(dst, xi);
            // The packed first taps: fast path, then the real64 branch.
            // RGB: each channel's first tap in that channel's iteration.
            if (rgb) {
                schedule_exact_warp_tap(shared_terms, LoopLevel(dst, c));
            } else {
                schedule_exact_warp_tap(shared_terms, LoopLevel(dst, xi));
            }
        } else {
            Var yo("yo"), yi("yi");
            if (rgb) {
                dst.bound(c, 0, 3)
                   .reorder(c, x, y)
                   .split(y, yo, yi, 32)
                   .parallel(yo)
                   .vectorize(x, 4);
            } else {
                dst.split(y, yo, yi, 32)
                   .parallel(yo)
                   .vectorize(x, 4);
            }
            if (fisheye) {
                shared_terms.tap.compute_at(dst, yi);
            } else {
                schedule_exact_warp_tap(shared_terms, LoopLevel(dst, yi));
            }
        }
        // Loop partitioning would search the exact-arithmetic expression for
        // boundary conditions; it finds none worth splitting and does not
        // finish in minutes.
        dst.never_partition_all();
        // One kernel per SDK branch (GetSrcPixelPosition), chosen at run time;
        // the fisheye has only the radial branch.
        if (!fisheye) {
            dst.specialize(warp_mode == ceyx_exact_warp::kModeRadial);
            dst.specialize(warp_mode == ceyx_exact_warp::kModeTangential);
        }
    }
};

HALIDE_REGISTER_GENERATOR(RectilinearWarp, rectilinear_warp)

// GPU opcode family kernel: MapTable, MapPolynomial (OL3_GPU_DESIGN.md 3.4, 3.5).
// pixel=uint16 (8- and 16-bit images): both opcodes are a pure function of
// (plane, 16-bit value): the host builds the 65536-entry table with the SDK's
// own code (MapTable: the opcode's table; MapPolynomial: the SDK opcode applied
// to a ramp image), so the kernel is an exact gather on the pixels the opcode's
// area spec selects and copies every other pixel. src and dst are the same
// buffer (in place), so every loop split uses GuardWithIf: the default
// ShiftInwards would apply the table twice to the pixels of the overlapping
// tail tile.
//
// pixel=uint32 (32-bit integer Stage 1; MapTable only, the SDK refuses
// MapPolynomial there) and pixel=float32 (float images): the SDK's MapTable
// buffer is ttShort for every image type (dng_misc_opcodes.cpp
// BufferPixelType), and the in-place task converts every sample of the
// modified rectangle (all planes, pitch-skipped pixels included) image ->
// uint16 -> image (dng_opcodes.cpp dng_inplace_opcode_task):
//   uint32: v -> v & 0xFFFF (low 16 bits) -> zero-extended;
//   float32: x -> q = (uint16) (Pin_Overrange (x) * 65535 + 0.5f) -> q / 65535
//            through the SDK's load table (`u16_to_f32`).
// Target pixels take table[q] instead of q. Pixels outside the rectangle keep
// their value. float32 MapPolynomial runs on the image's own floats
// (BufferPixelType: scale 1 for a float image), per pixel, in the SDK's
// ProcessArea order (`mode`, `degree`, `coefficients` = fCoefficient32), with
// the integer-emulated IEEE operations of sdk_f32_exact.h.
#include "Halide.h"
#include "dng_halide_utils.h"
#include "dng_area_spec_expr.h"
#include "dng_opcode_planes.h"

using namespace Halide;

namespace {

constexpr int kLutEntries = 65536;
constexpr uint32_t kLow16Bits = 0xFFFF;
constexpr int kMaxPolynomialDegree = 8;  // dng_opcode_MapPolynomial::kMaxDegree

// `mode` of the float32 instance (host: dng_opcode_gpu_lut.cpp).
enum FloatMode : int32_t {
    kModeTable = 0,         // MapTable
    kModeConstant = 1,      // MapPolynomial degree 0: Pin_real32 (0, c0, 1)
    kModeScale = 2,         // degree 1, c0 == 0, c1 > 0: Min_real32 (c1 * x, 1)
    kModeHorner = 3,        // degree 1..4: c0 + x * (c1 + x * (...)), pinned
    kModePowerSeries = 4,   // degree >= 5: y += c[j] * xx, xx *= x, pinned
};

}  // namespace

class DngOpcodeLut16Generator : public Generator<DngOpcodeLut16Generator> {
public:
    GeneratorParam<int> planes{"planes", 3};  // 3: x, y, c interleaved; 1: 2-D x, y
    GeneratorParam<Type> pixel{"pixel", UInt(16)};  // uint16 | float32 | uint32 (dng_opcode_planes.h)
    Input<Buffer<>> src{"src"};
    Input<Buffer<uint16_t, 1>> lut{"lut"};   // 65536 entries
    Input<int32_t> top{"top"};
    Input<int32_t> left{"left"};
    Input<int32_t> bottom{"bottom"};
    Input<int32_t> right{"right"};
    Input<int32_t> plane_begin{"plane_begin"};
    Input<int32_t> plane_end{"plane_end"};
    Input<int32_t> row_pitch{"row_pitch"};
    Input<int32_t> col_pitch{"col_pitch"};
    Output<Buffer<>> dst{"dst"};

    // float32 only (configure).
    Input<Buffer<uint32_t, 1>> *u16_to_f32 = nullptr;    // the SDK's 16-bit load, 65536 float bits
    Input<Buffer<uint32_t, 1>> *coefficients = nullptr;  // fCoefficient32 bits, kMaxPolynomialDegree + 1
    Input<int32_t> *mode = nullptr;                      // FloatMode
    Input<int32_t> *degree = nullptr;                    // MapPolynomial degree

    void configure() {
        ceyx_planes::set_layout(planes, pixel, src, dst);
        if (pixel == Float(32)) {
            u16_to_f32 = add_input<Buffer<uint32_t, 1>>("u16_to_f32");
            coefficients = add_input<Buffer<uint32_t, 1>>("coefficients");
            mode = add_input<int32_t>("mode");
            degree = add_input<int32_t>("degree");
        }
    }

    void generate() {
        Var x("x"), y("y"), c("c");
        ceyx_planes::constrain_layout(src, planes);
        ceyx_planes::constrain_layout(dst, planes);
        lut.dim(0).set_bounds(0, kLutEntries);

        ceyx_area::AreaSpecInputs area{top,         left,      bottom,    right,
                                       plane_begin, plane_end, row_pitch, col_pitch};
        Expr in = ceyx_planes::pixel_at(src, planes, x, y, c);
        Expr target = ceyx_area::area_target(area, x, y, ceyx_planes::plane_coordinate(planes, c));
        if (pixel == UInt(16)) {
            ceyx_planes::define_pixel(dst, planes, x, y, c, select(target, lut(cast<int32_t>(in)), in));
            return;
        }
        // The modified rectangle: every sample in it goes through the uint16 buffer.
        Expr in_rectangle = y >= top && y < bottom && x >= left && x < right;
        if (pixel == UInt(32)) {
            Expr low = in & ceyx_f32::u32(kLow16Bits);
            Expr mapped = cast<uint32_t>(lut(cast<int32_t>(low)));
            ceyx_planes::define_pixel(dst, planes, x, y, c,
                                      select(in_rectangle, select(target, mapped, low), in));
            return;
        }
        using namespace ceyx_f32;
        u16_to_f32->dim(0).set_bounds(0, kLutEntries);
        coefficients->dim(0).set_bounds(0, kMaxPolynomialDegree + 1);
        Expr bits = reinterpret(UInt(32), in);

        // MapTable: the uint16 buffer round trip.
        Expr quantized = cast<int32_t>(f32_to_u16_sdk_store(bits));
        Expr table_value = (*u16_to_f32)(cast<int32_t>(select(target, lut(quantized), cast<uint16_t>(quantized))));

        // MapPolynomial: one loop for both SDK evaluation orders, each step
        // a + b * c (one rounded multiply, one rounded add):
        //   Horner, k = 0 .. degree-1:  y = c[degree-1-k] + x * y   (start y = c[degree])
        //   power series, j = 1 .. degree: y = y + c[j] * xx, xx = xx * x   (start y = c0, xx = x)
        Expr d = clamp(*degree, 0, kMaxPolynomialDegree);
        Expr horner = *mode == kModeHorner;
        Func polynomial("polynomial");
        polynomial(x, y, c) = Tuple(select(horner, (*coefficients)(d), (*coefficients)(0)), bits);
        RDom k(0, d, "k");
        Expr sum = polynomial(x, y, c)[0], power = polynomial(x, y, c)[1];
        Expr coefficient = (*coefficients)(clamp(select(horner, d - 1 - k, k + 1), 0, kMaxPolynomialDegree));
        polynomial(x, y, c) = Tuple(f32_add(select(horner, coefficient, sum),
                                            f32_mul(select(horner, bits, coefficient), select(horner, sum, power))),
                                    select(horner, power, f32_mul(power, bits)));
        polynomial_ = polynomial;

        Expr c0 = (*coefficients)(0), c1 = (*coefficients)(1);
        Expr one = u32(kOne);
        // A one-plane buffer has no c dimension: its loop is polynomial(x, y, 0).
        Expr evaluated = polynomial(x, y, ceyx_planes::plane_coordinate(planes, c))[0];
        Expr polynomial_value = select(*mode == kModeConstant, f32_pin_sdk(u32(0), c0, one),
                                       *mode == kModeScale, f32_min_sdk(f32_mul(c1, bits), one),
                                       f32_pin_sdk(u32(0), evaluated, one));
        Expr result = select(*mode == kModeTable, select(in_rectangle, table_value, bits),
                             select(target, polynomial_value, bits));
        ceyx_planes::define_pixel(dst, planes, x, y, c, reinterpret(Float(32), result));
    }

    void schedule() {
        widen_narrow_scalar_kernel_arguments(get_pipeline());
        Var x("x"), y("y"), c("c"), xo("xo"), yo("yo"), xi("xi"), yi("yi");
        const bool rgb = planes == ceyx_planes::kRgbPlanes;
        if (get_target().has_gpu_feature()) {
            if (rgb) dst.bound(c, 0, ceyx_planes::kRgbPlanes).reorder(c, x, y);
            dst.gpu_tile(x, y, xo, yo, xi, yi, 16, 16, TailStrategy::GuardWithIf);
            if (rgb) dst.unroll(c);
            // Per pixel, in the thread's registers.
            if (polynomial_.defined()) polynomial_.compute_at(dst, rgb ? c : xi);
        } else {
            Var yo2("yo2"), yi2("yi2");
            if (rgb) dst.bound(c, 0, ceyx_planes::kRgbPlanes).reorder(c, x, y);
            dst.split(y, yo2, yi2, 64, TailStrategy::GuardWithIf)
               .parallel(yo2)
               .vectorize(x, 16, TailStrategy::GuardWithIf);
            if (rgb) dst.unroll(c);
            if (polynomial_.defined()) polynomial_.compute_at(dst, rgb ? c : x);
        }
    }

private:
    Func polynomial_;  // float32 MapPolynomial loop (undefined for the other pixel types)
};

HALIDE_REGISTER_GENERATOR(DngOpcodeLut16Generator, dng_opcode_lut16)

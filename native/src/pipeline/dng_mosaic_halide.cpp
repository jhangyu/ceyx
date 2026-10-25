#include <cstddef>
#include <cstdint>

#include "HalideBuffer.h"
#include "dng_demosaic_bilinear.h"

namespace {

using Halide::Runtime::Buffer;

// CFA phase normalization: red_x / red_y are the column / row parity of the
// red CFA site. Anything outside {0,1} is a caller bug; clamp to the RGGB
// default rather than feeding an out-of-range value into the kernel.
inline int normalizePhase(int v) {
    return (v == 1) ? 1 : 0;
}

bool runDemosaicBilinearAot(const uint16_t* input,
                            int width,
                            int height,
                            uint16_t* output,
                            int red_x,
                            int red_y) {
    if (!input || !output || width <= 0 || height <= 0) {
        return false;
    }

    Buffer<uint16_t> src_buf(const_cast<uint16_t*>(input), width, height);
    Buffer<uint16_t> dst_buf =
        Buffer<uint16_t>::make_interleaved(output, width, height, 3);
    src_buf.set_host_dirty();
    dst_buf.set_host_dirty(false);

    const int result = dng_demosaic_bilinear(src_buf.raw_buffer(),
                                             normalizePhase(red_x),
                                             normalizePhase(red_y),
                                             width, height,
                                             dst_buf.raw_buffer());
    if (result != 0) {
        return false;
    }
    if (dst_buf.copy_to_host() != 0) {
        return false;
    }

    return true;
}

}  // namespace

extern "C" int demosaic_bilinear_halide_aot(const uint16_t* input,
                                             int width,
                                             int height,
                                             uint16_t* output,
                                             int red_x,
                                             int red_y) {
    return runDemosaicBilinearAot(input, width, height, output, red_x, red_y) ? 1 : 0;
}

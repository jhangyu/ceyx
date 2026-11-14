// Stage 2 OpcodeList2 GPU bridge.
//
// Currently only handles dngOpcode_MapPolynomial (opcodeID = 8). The bridge
// is plugged into dng_opcode_list::Apply() before SDK opcode dispatch; if it
// returns true the caller MUST skip the SDK fallback path because the image
// has already been updated in-place by the Halide kernel.
//
// Stage 2 image is normally copied back into host-resident uint16
// (dng_simple_image, ttShort). The production lossy pipeline can opt into a
// narrow device-resident handoff after the batched RGB MapPolynomial path.

#pragma once

#include <cstdint>
#include "ceyx_ffi_export.h"

struct halide_buffer_t;

// Forward declarations to avoid pulling DNG SDK headers into bridge clients.
class dng_host;
class dng_image;
class dng_negative;
class dng_opcode;
class dng_opcode_list;

// Returns true if the opcode was handled on GPU (host MUST skip SDK Apply).
// Returns false to fall through to SDK handling only when the opcode shape is
// unsupported or the route is disabled. GPU dispatch failure sets the
// halide_stage2_ol2_dispatch_failed() flag and returns false; caller must check.
CEYX_FFI_EXPORT bool halide_try_dispatch_opcode2(dng_host &host,
                                 dng_opcode &opcode,
                                 dng_image &image);

// Returns the number of consecutive Stage2 opcodes handled on GPU. Currently
// returns 3 for the batched RGB MapPolynomial fast path, or 0 when the batch
// shape is unsupported. GPU dispatch failure sets the
// halide_stage2_ol2_dispatch_failed() flag and returns 0; caller must check.
CEYX_FFI_EXPORT uint32_t halide_try_dispatch_opcode2_batch(dng_host &host,
                                           dng_negative &negative,
                                           dng_opcode_list &list,
                                           uint32_t start_index,
                                           dng_image &image);

struct Stage2Opcode2DeviceHandoff {
    halide_buffer_t *device_buffer = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t planes = 0;
    uint32_t pixel_range = 0;
};

// Pipeline-only guard: when enabled, the batched MapPolynomial path leaves its
// output device-resident and records a handoff buffer instead of copying back
// into the SDK Stage2 image — only when those three opcodes end OpcodeList2
// and cover the whole image, so the buffer IS the complete Stage2. The host
// Stage2 image is then stale; the caller must render Stage4 from the buffer.
//
// All of this state is per-decode now,
// carried on the DecodeContext reached through `host`. A plain dng_host has no
// context, so these become no-ops / "no handoff available" for harness callers
// — the same behaviour those callers got before, since they never published a
// handoff either.
void halide_stage2_ol2_set_device_handoff_enabled(dng_host &host, bool enabled);
void halide_stage2_ol2_clear_device_handoff(dng_host &host);
bool halide_stage2_ol2_get_device_handoff(dng_host &host,
                                          Stage2Opcode2DeviceHandoff &out);

// M-6: Query/clear the OL2 GPU dispatch failure flag.  Replaces the old
// DngOl2DispatchError throw-as-control-flow path.  When a GPU dispatch fails,
// the dispatch functions set this flag and return normally (0 for batch, false
// for single); the caller (SDK opcode loop + pipeline) checks and acts on it.
//
// The flag is per-decode, carried on the
// DecodeContext reached through `host`. It used to be a process-global pair,
// so under a shared decode lock one decode's clear could land between another
// decode's set and check — returning success with the MapPolynomial colour
// correction never applied.
CEYX_FFI_EXPORT bool halide_stage2_ol2_dispatch_failed(dng_host &host);
void halide_stage2_ol2_clear_dispatch_failure(dng_host &host);

// Lazy actual-size prewarm for the batched 3-plane polynomial kernel.
// Fires a dummy dispatch at (width x height) if that dimension pair has not
// been warmed yet in this process. Safe to call concurrently; uses an internal
// mutex-protected set keyed by (width << 32 | height). No-op when
// DNG_STAGE2_OL2_PREWARM=0 or DNG_STAGE2_OL2_HALIDE=0.
//
// Takes the host: besides the Metal warm-up it pre-grows the
// poly3 scratch, which is now per-decode state on the host's DecodeContext.
// Returns the warm-up dispatch's kernel or copy rc (0 = success or no-op).
int halide_prewarm_polynomial3_for_size(dng_host &host, int width, int height);

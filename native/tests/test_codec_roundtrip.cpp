// WebP and JPEG XL round-trip and still-decode-dispatcher gate, driven
// through the PUBLIC C ABI only -- an internal-function test would prove
// nothing about what Dart actually calls. Shared helpers (check, MakeSource,
// Psnr, Opts, MakeExif, WriteFile) live in codec_test_support.h, used by
// test_codec_heif.cpp too.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "ceyx_encode_api.h"
#include "ceyx_still_api.h"
#include "codec_test_support.h"
#include "test_output_directory.h"

static std::string g_output_directory;

static std::string OutputPath(const char *name) {
  return g_output_directory + "/" + name;
}


// Deliberately NOT libwebp's own demux reader: a mux bug shared by libwebp's
// writer and reader would be invisible to a same-library check. Walks the RIFF
// container: 12-byte "RIFF....WEBP" header, then (fourcc, u32 size, payload,
// pad-to-even) chunks until the fourcc is "EXIF".
static bool ReadEmbeddedExif(const uint8_t *buf, size_t len,
                             std::vector<uint8_t> *outp) {
  if (len < 12 || std::memcmp(buf, "RIFF", 4) != 0 ||
      std::memcmp(buf + 8, "WEBP", 4) != 0) {
    return false;
  }
  size_t off = 12;
  while (off + 8 <= len) {
    const uint8_t *fourcc = buf + off;
    const uint32_t size = static_cast<uint32_t>(buf[off + 4]) |
                          (static_cast<uint32_t>(buf[off + 5]) << 8) |
                          (static_cast<uint32_t>(buf[off + 6]) << 16) |
                          (static_cast<uint32_t>(buf[off + 7]) << 24);
    const size_t payload = off + 8;
    if (size > len || payload + size > len) return false;
    if (std::memcmp(fourcc, "EXIF", 4) == 0) {
      outp->assign(buf + payload, buf + payload + size);
      return true;
    }
    off = payload + size + (size & 1);
  }
  return false;
}

// Lossless is BYTE-EXACT, not PSNR. A lossless codec that loses one byte is
// broken, and a 60 dB PSNR threshold would happily pass it.
static void LosslessRoundTrip(int32_t format, const char *label, const char *path) {
  const int w = 64, h = 48;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(0, /*lossless=*/true);

  uint8_t *buf = nullptr;
  size_t len = 0;
  check_eq(ceyx_encode_rgba8(format, src.data(), w, h, &opts, nullptr, &buf, &len),
           kCeyxEncodeSuccess, (std::string(label) + " lossless encode").c_str());
  if (!buf) return;
  WriteFile(path, buf, len);
  ceyx_encode_free(buf);

  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(path, kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, (std::string(label) + " lossless decode").c_str());
  if (out.error_code != kCeyxStillSuccess || !out.rgba) return;

  check_eq(static_cast<int32_t>(out.rgba_len), w * h * 4,
           (std::string(label) + " lossless rgba_len").c_str());
  const bool exact = out.rgba_len == static_cast<int64_t>(src.size()) &&
                     std::memcmp(src.data(), out.rgba, src.size()) == 0;
  check(exact, (std::string(label) + " lossless is BYTE-EXACT incl. alpha").c_str());
  if (!exact) {
    // Name the first divergence: "not byte-exact" alone does not distinguish a
    // one-pixel bug from a channel-order bug.
    for (size_t i = 0; i < src.size(); ++i) {
      if (src[i] != out.rgba[i]) {
        std::printf("     first diff at byte %zu (px %zu ch %zu): src=%u got=%u\n",
                    i, i / 4, i % 4, src[i], out.rgba[i]);
        break;
      }
    }
  }
  ceyx_still_release(&out);
}

// EXIF must survive, and the file must STILL DECODE afterwards: a mux step
// that corrupts the container is the realistic failure mode, and an
// EXIF-only assertion would not see it.
static void ExifRoundTrip(int32_t format, const char *label, const char *path) {
  const int w = 32, h = 32;
  const std::vector<uint8_t> src = MakeSource(w, h);
  const std::vector<uint8_t> exif = MakeExif();
  CeyxEncodeOptions opts = Opts(90, false);
  CeyxEncodeMetadata meta;
  std::memset(&meta, 0, sizeof(meta));
  meta.struct_size = sizeof(meta);
  meta.exif = exif.data();
  meta.exif_len = exif.size();

  uint8_t *buf = nullptr;
  size_t len = 0;
  check_eq(ceyx_encode_rgba8(format, src.data(), w, h, &opts, &meta, &buf, &len),
           kCeyxEncodeSuccess, (std::string(label) + " exif encode").c_str());
  if (!buf) return;
  WriteFile(path, buf, len);

  // Independent read-back: locate the EXIF payload in the produced container
  // and compare it to what went in.
  std::vector<uint8_t> got;
  const bool found = ReadEmbeddedExif(buf, len, &got);
  check(found, (std::string(label) + " EXIF chunk present").c_str());
  check(found && got.size() >= exif.size() &&
        std::memcmp(got.data(), exif.data(), exif.size()) == 0,
        (std::string(label) + " EXIF bytes survive round-trip").c_str());
  ceyx_encode_free(buf);

  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(path, kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess,
           (std::string(label) + " still decodes AFTER exif embed").c_str());
  ceyx_still_release(&out);
}

static void NoMetadataCase(const char *path) {
  const int w = 16, h = 16;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(90, false);
  uint8_t *buf = nullptr;
  size_t len = 0;
  check_eq(ceyx_encode_rgba8(kCeyxFormatWebp, src.data(), w, h, &opts, nullptr,
                             &buf, &len),
           kCeyxEncodeSuccess, "webp meta=NULL encode");
  if (!buf) return;
  std::vector<uint8_t> got;
  check(!ReadEmbeddedExif(buf, len, &got), "meta=NULL produces NO exif chunk");
  WriteFile(path, buf, len);
  ceyx_encode_free(buf);
  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(path, kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, "meta=NULL file still decodes");
  ceyx_still_release(&out);
}

// Content sniffing must not depend on the extension: Halcyon routes by
// extension but passes kCeyxFormatUnknown, so a mislabelled file must work.
static void SniffCase(const char *webp_path, const char *renamed) {
  std::rename(webp_path, renamed);
  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(renamed, kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, "sniff: .bin containing WebP decodes");
  ceyx_still_release(&out);
}

// max_dim is a REQUEST, not a guarantee (ceyx_still_api.h). The test asserts
// the caller-visible contract: the long edge is capped and the result is read
// back, never assumed.
static void SizedDecodeCase(const char *path) {
  const int w = 200, h = 100;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(90, false);
  uint8_t *buf = nullptr;
  size_t len = 0;
  if (ceyx_encode_rgba8(kCeyxFormatWebp, src.data(), w, h, &opts, nullptr,
                        &buf, &len) != kCeyxEncodeSuccess) return;
  WriteFile(path, buf, len);
  ceyx_encode_free(buf);

  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(path, kCeyxFormatWebp, 50, &out),
           kCeyxStillSuccess, "sized decode rc");
  check(out.width <= 50 && out.height <= 50, "sized decode caps the long edge");
  check(out.rgba_len == static_cast<int64_t>(out.width) * out.height * 4,
        "sized decode rgba_len matches its OWN reported extent");
  ceyx_still_release(&out);
}

// Lossy fidelity, for parity with the HEIF harness.
static void LossyRoundTrip(int32_t format, const char *label, const char *path) {
  const int w = 64, h = 48;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(90, false);

  uint8_t *buf = nullptr;
  size_t len = 0;
  check_eq(ceyx_encode_rgba8(format, src.data(), w, h, &opts, nullptr, &buf, &len),
           kCeyxEncodeSuccess, (std::string(label) + " lossy encode").c_str());
  if (!buf) return;
  WriteFile(path, buf, len);
  ceyx_encode_free(buf);

  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(path, kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, (std::string(label) + " lossy decode").c_str());
  if (out.error_code != kCeyxStillSuccess || !out.rgba) return;
  check_eq(static_cast<int32_t>(out.width), w,
           (std::string(label) + " lossy width").c_str());
  check_eq(static_cast<int32_t>(out.height), h,
           (std::string(label) + " lossy height").c_str());
  const double psnr = Psnr(src.data(), out.rgba,
                           out.rgba_len == static_cast<int64_t>(src.size())
                               ? src.size() : 0);
  std::printf("     %s lossy PSNR = %.2f dB\n", label, psnr);
  check(out.rgba_len == static_cast<int64_t>(src.size()) && psnr >= 35.0,
        (std::string(label) + " lossy PSNR >= 35 dB @ q90").c_str());
  ceyx_still_release(&out);
}

// A second release on an already-released struct must be a no-op, not a
// double free. Run under -fsanitize=address to make that assertion real.
static void DoubleReleaseCase(const char *path) {
  CeyxStillResult out;
  std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(path, kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, "double-release: decode");
  ceyx_still_release(&out);
  ceyx_still_release(&out);   // must be a no-op
  check(out.rgba == nullptr && out.rgba_len == 0,
        "double release leaves the struct zeroed");
  ceyx_still_release(nullptr);  // NULL-safe
}

// B1 (round-2 review, still_ffi_api.cpp SniffFormat): scan compatible_brands
// when the major brand isn't directly recognised.
//
// IMPORTANT, stated honestly: in THIS codebase the Heic and Avif arms of both
// ceyx_still_probe and ceyx_still_decode_rgba call the exact same
// heifProbePrimary()/heifDecodePrimaryRgba function -- `format` is not read inside that
// branch at all (only ceyx_heif_encode_impl's ENCODE path branches on it, to
// pick the HEVC vs AV1 encoder). And the pre-fix SniffFormat's fallback for
// ANY unrecognised ftyp major brand was `return kCeyxFormatHeic`, never
// kCeyxFormatUnknown -- so for a real, fully-payloaded ISO-BMFF file, decode
// already succeeded before this fix regardless of which family it landed in.
// That means the "hint-less decode fails" symptom described for B1 does not
// reproduce as a black-box-observable failure against this codebase, and no
// RED assertion is possible at the ceyx_still_probe/decode return-code level
// for a fully valid file -- confirmed by hand: git-show of the pre-fix
// SniffFormat (commit caade3c) has the same `return kCeyxFormatHeic;`
// catch-all this build already had.
//
// What this test DOES verify, and is a genuine regression guard: a file
// whose major brand is a real, spec-legal brand this build does not match
// directly ("avio", "mif2" -- both used by real AVIF/HEIC image-sequence
// files in the wild) but whose compatible_brands correctly lists "avif" or
// "heic" still decodes successfully end-to-end via hint-less sniffing, byte-
// identical to a normally-labelled file. This guards against a FUTURE
// regression where the Heic/Avif catch-all is removed (since it is no longer
// load-bearing for correctness once the compatible_brands scan is trusted)
// and only the scan is left to do the routing.
static void FtypCompatibleBrandSniffCase(const char *avif_path,
                                         const char *heic_path) {
  const int w = 24, h = 24;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(90, false);

  auto encode_and_patch = [&](int32_t format, const char *path,
                              const char *unrecognised_major) -> bool {
    uint8_t *buf = nullptr;
    size_t len = 0;
    if (ceyx_encode_rgba8(format, src.data(), w, h, &opts, nullptr, &buf, &len) !=
        kCeyxEncodeSuccess) {
      return false;
    }
    // Real libheif output: [0..4) box_size BE, [4..8) "ftyp",
    // [8..12) major_brand, [12..16) minor_version, [16..) compatible_brands
    // (already contains "mif1 avif miaf" / "mif1 heic miaf" per libheif's
    // own writer -- verified by inspection of a real encoded file's first 32
    // bytes). Overwriting ONLY the major_brand bytes with a brand this
    // build's direct-match lists do NOT contain forces routing through the
    // compatible_brands scan path added by this fix, while leaving the box
    // size and every other byte (including the actual compressed image data)
    // untouched.
    check(len > 16 && !std::memcmp(buf + 4, "ftyp", 4),
          "encoded output has a real ftyp box to patch");
    std::memcpy(buf + 8, unrecognised_major, 4);
    WriteFile(path, buf, len);
    ceyx_encode_free(buf);
    return true;
  };

  if (encode_and_patch(kCeyxFormatAvif, avif_path, "avio")) {
    CeyxStillResult out;
    std::memset(&out, 0, sizeof(out));
    check_eq(ceyx_still_decode_rgba(avif_path, kCeyxFormatUnknown, 0, &out),
             kCeyxStillSuccess,
             "ftyp major=avio (unrecognised) compatible=avif still sniffs+decodes");
    ceyx_still_release(&out);
  }
  if (encode_and_patch(kCeyxFormatHeic, heic_path, "mif2")) {
    CeyxStillResult out;
    std::memset(&out, 0, sizeof(out));
    check_eq(ceyx_still_decode_rgba(heic_path, kCeyxFormatUnknown, 0, &out),
             kCeyxStillSuccess,
             "ftyp major=mif2 (unrecognised) compatible=heic still sniffs+decodes");
    ceyx_still_release(&out);
  }
}

// EXIF is read back with a reader that is NOT libjxl's encoder. libjxl's Exif
// box takes a 4-byte big-endian TIFF-header-offset PREFIX before the payload;
// omit it and the file encodes, decodes, and carries EXIF that no reader can
// find. A same-library check would not see that. So: parse the ISO-BMFF box
// chain by hand, find the "Exif" box, skip its 4-byte offset field, compare.
//
// This parser is not just trusted to "look right" -- ReadJxlExifBoxRejectsUnprefixedPayload
// below is a negative control proving it actually rejects an unprefixed
// payload rather than trivially passing: if the 4-byte prefix is omitted, the
// first 4 bytes of a real EXIF payload are the TIFF header itself
// ("II*\0" = 0x49492A00 or "MM\0*" = 0x4D4D002A), which this parser reads AS
// tiff_off. Either encoding puts `start` (payload + 4 + tiff_off) at or past
// the end of a small box, so the `start >= p + box_size` bounds check rejects it -- it does
// not accidentally read 0 and pass.
static bool ReadJxlExifBox(const uint8_t *data, size_t n,
                           std::vector<uint8_t> *out) {
  size_t p = 0;
  while (p + 8 <= n) {
    const uint32_t box_size = (uint32_t(data[p]) << 24) | (uint32_t(data[p+1]) << 16) |
                              (uint32_t(data[p+2]) << 8) | uint32_t(data[p+3]);
    const char *type = reinterpret_cast<const char *>(data + p + 4);
    if (box_size < 8 || p + box_size > n) return false;
    if (!std::memcmp(type, "Exif", 4)) {
      // Payload = 4-byte big-endian tiff-header offset, then the EXIF block.
      if (box_size < 12) return false;
      const size_t payload = p + 8;
      const uint32_t tiff_off = (uint32_t(data[payload]) << 24) |
                                (uint32_t(data[payload+1]) << 16) |
                                (uint32_t(data[payload+2]) << 8) |
                                uint32_t(data[payload+3]);
      const size_t start = payload + 4 + tiff_off;
      if (start >= p + box_size) return false;
      out->assign(data + start, data + p + box_size);
      return true;
    }
    p += box_size;
  }
  return false;
}

// The negative control the block comment above refers to: an Exif box whose
// payload is the raw TIFF header with NO 4-byte offset prefix. If
// ReadJxlExifBox trivially trusted its input it would return true with a
// garbage 4-byte-truncated "payload" (the first 4 bytes of the real TIFF
// header consumed as a bogus offset); it must instead reject it.
static void ReadJxlExifBoxRejectsUnprefixedPayload() {
  const uint8_t tiff_le[4] = {0x49, 0x49, 0x2A, 0x00};  // "II*\0", little-endian TIFF
  std::vector<uint8_t> box;
  const uint32_t box_size = 8 + 4;  // header + unprefixed 4-byte payload
  box.push_back(uint8_t(box_size >> 24));
  box.push_back(uint8_t(box_size >> 16));
  box.push_back(uint8_t(box_size >> 8));
  box.push_back(uint8_t(box_size));
  box.insert(box.end(), {'E', 'x', 'i', 'f'});
  box.insert(box.end(), tiff_le, tiff_le + 4);

  std::vector<uint8_t> out;
  check(!ReadJxlExifBox(box.data(), box.size(), &out),
        "ReadJxlExifBox rejects an Exif box with no offset prefix");
}

static void JxlLossless() {
  const int w = 64, h = 48;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(0, /*lossless=*/true);
  uint8_t *buf = nullptr; size_t len = 0;
  check_eq(ceyx_encode_rgba8(kCeyxFormatJxl, src.data(), w, h, &opts, nullptr, &buf, &len),
           kCeyxEncodeSuccess, "jxl lossless encode");
  if (!buf) return;
  WriteFile(OutputPath("rt_jxl_ll.jxl").c_str(), buf, len);
  ceyx_encode_free(buf);

  CeyxStillResult out; std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(OutputPath("rt_jxl_ll.jxl").c_str(), kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, "jxl lossless decode");
  if (out.error_code != kCeyxStillSuccess || !out.rgba) return;
  check(out.rgba_len == static_cast<int64_t>(src.size()) &&
        std::memcmp(src.data(), out.rgba, src.size()) == 0,
        "jxl lossless is BYTE-EXACT incl. alpha");
  ceyx_still_release(&out);
}

static void JxlLossy() {
  // Lossy PSNR, same shape as the other two harnesses, format kCeyxFormatJxl.
  const int w = 256, h = 192;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(90, /*lossless=*/false);
  uint8_t *buf = nullptr; size_t len = 0;
  check_eq(ceyx_encode_rgba8(kCeyxFormatJxl, src.data(), w, h, &opts, nullptr, &buf, &len),
           kCeyxEncodeSuccess, "jxl lossy encode q90");
  if (!buf) return;
  WriteFile(OutputPath("rt_jxl_q90.jxl").c_str(), buf, len);
  ceyx_encode_free(buf);

  CeyxStillResult out; std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(OutputPath("rt_jxl_q90.jxl").c_str(), kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, "jxl lossy decode q90");
  if (out.error_code != kCeyxStillSuccess || !out.rgba) return;
  check(out.rgba_len == static_cast<int64_t>(src.size()), "jxl lossy rgba_len matches source");
  if (out.rgba_len == static_cast<int64_t>(src.size())) {
    const double psnr = Psnr(src.data(), out.rgba, src.size());
    std::printf("     jxl lossy q90 PSNR = %.2f dB\n", psnr);
    check(psnr >= 35.0, "jxl lossy PSNR >= 35 dB at quality 90");
  }
  ceyx_still_release(&out);
}

static void JxlExif() {
  const int w = 32, h = 32;
  const std::vector<uint8_t> src = MakeSource(w, h);
  const std::vector<uint8_t> exif = MakeExif();
  CeyxEncodeOptions opts = Opts(90, false);
  CeyxEncodeMetadata meta; std::memset(&meta, 0, sizeof(meta));
  meta.struct_size = sizeof(meta);
  meta.exif = exif.data(); meta.exif_len = exif.size();

  uint8_t *buf = nullptr; size_t len = 0;
  check_eq(ceyx_encode_rgba8(kCeyxFormatJxl, src.data(), w, h, &opts, &meta, &buf, &len),
           kCeyxEncodeSuccess, "jxl exif encode");
  if (!buf) return;
  std::vector<uint8_t> got;
  const bool found = ReadJxlExifBox(buf, len, &got);
  check(found, "jxl Exif box found by an INDEPENDENT parser");
  check(found && got.size() >= exif.size() &&
        std::memcmp(got.data(), exif.data(), exif.size()) == 0,
        "jxl EXIF bytes survive with the correct tiff-offset prefix");
  WriteFile(OutputPath("rt_jxl_exif.jxl").c_str(), buf, len);
  ceyx_encode_free(buf);

  CeyxStillResult out; std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(OutputPath("rt_jxl_exif.jxl").c_str(), kCeyxFormatUnknown, 0, &out),
           kCeyxStillSuccess, "jxl still decodes AFTER exif embed");
  ceyx_still_release(&out);
}

// The probe must NOT decode pixels: it runs before every preview. A probe that
// silently full-decodes is correct-looking and ruinous on a 4000x3000 file.
static void JxlProbeIsCheap() {
  const int w = 4000, h = 3000;
  const std::vector<uint8_t> src = MakeSource(w, h);
  CeyxEncodeOptions opts = Opts(0, true);
  uint8_t *buf = nullptr; size_t len = 0;
  if (ceyx_encode_rgba8(kCeyxFormatJxl, src.data(), w, h, &opts, nullptr, &buf, &len)
      != kCeyxEncodeSuccess) { check(false, "jxl large encode for probe test"); return; }
  WriteFile(OutputPath("rt_jxl_big.jxl").c_str(), buf, len);
  ceyx_encode_free(buf);

  uint32_t pw = 0, ph = 0; int32_t po = 0;
  const clock_t t0 = std::clock();
  check_eq(ceyx_still_probe(OutputPath("rt_jxl_big.jxl").c_str(), kCeyxFormatJxl, &pw, &ph, &po),
           kCeyxStillSuccess, "jxl probe rc");
  const double ms = 1000.0 * double(std::clock() - t0) / CLOCKS_PER_SEC;
  check_eq(static_cast<int32_t>(pw), w, "jxl probe width");
  check_eq(static_cast<int32_t>(ph), h, "jxl probe height");
  std::printf("     jxl probe took %.1f ms\n", ms);
  // Wall time is a PROXY for "did not decode pixels" -- named as such rather
  // than pretending it measures allocation. A full 12 MP decode cannot finish
  // in 50 ms; a header parse cannot exceed it.
  check(ms < 50.0, "jxl probe is header-only (proxy: < 50 ms)");
}

static void JxlSizedDecode() {
  uint32_t pw = 0, ph = 0; int32_t po = 0;
  (void)ceyx_still_probe(OutputPath("rt_jxl_big.jxl").c_str(), kCeyxFormatJxl, &pw, &ph, &po);
  CeyxStillResult out; std::memset(&out, 0, sizeof(out));
  check_eq(ceyx_still_decode_rgba(OutputPath("rt_jxl_big.jxl").c_str(), kCeyxFormatJxl, 512, &out),
           kCeyxStillSuccess, "jxl sized decode rc");
  check(out.width <= 512 && out.height <= 512, "jxl sized decode caps long edge");
  // 4000x3000 -> long edge 512 means 512x384; allow one pixel of rounding.
  check(std::abs(int(out.height) - 384) <= 1, "jxl sized decode preserves aspect");
  check(out.rgba_len == static_cast<int64_t>(out.width) * out.height * 4,
        "jxl sized rgba_len matches its own extent");
  ceyx_still_release(&out);
}


int main(int argc, char **argv) {
  g_output_directory = resolveTestOutputDirectory(argc > 1 ? argv[1] : nullptr, "test_codec_roundtrip");
  const std::string &d = g_output_directory;
  check_eq(ceyx_encode_supports(kCeyxFormatWebp), 1, "supports WebP encode");
  check_eq(ceyx_still_decode_supports(kCeyxFormatWebp), 1, "supports WebP decode");

  LosslessRoundTrip(kCeyxFormatWebp, "webp", (d + "/rt_webp_ll.webp").c_str());
  ExifRoundTrip(kCeyxFormatWebp, "webp", (d + "/rt_webp_exif.webp").c_str());
  NoMetadataCase((d + "/rt_webp_nometa.webp").c_str());
  SizedDecodeCase((d + "/rt_webp_sized.webp").c_str());
  DoubleReleaseCase((d + "/rt_webp_sized.webp").c_str());
  LossyRoundTrip(kCeyxFormatWebp, "webp", (d + "/rt_webp_lossy.webp").c_str());
  SniffCase((d + "/rt_webp_nometa.webp").c_str(), (d + "/rt_sniff.bin").c_str());
  FtypCompatibleBrandSniffCase((d + "/rt_ftyp_avio.bin").c_str(),
                               (d + "/rt_ftyp_mif2.bin").c_str());

  check_eq(ceyx_encode_supports(kCeyxFormatJxl), 1, "supports JXL encode");
  check_eq(ceyx_still_decode_supports(kCeyxFormatJxl), 1, "supports JXL decode");
  ReadJxlExifBoxRejectsUnprefixedPayload();
  JxlLossless();
  JxlLossy();
  JxlExif();
  JxlProbeIsCheap();
  JxlSizedDecode();

  std::printf(g_failures == 0 ? "CODEC_ROUNDTRIP_OK\n"
                              : "CODEC_ROUNDTRIP_FAILED (%d)\n", g_failures);
  return g_failures == 0 ? 0 : 1;
}

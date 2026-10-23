// Shared helpers of the codec harnesses (test_codec_roundtrip.cpp,
// test_codec_heif.cpp): one definition, so the harnesses cannot drift in what
// "PSNR" or "the source image" means.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "ceyx_encode_api.h"

inline int g_failures = 0;

inline void check(bool ok, const char *what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}

inline void check_eq(int32_t got, int32_t want, const char *what) {
  if (got != want) {
    std::printf("FAIL %s: got %d, want %d\n", what, got, want);
    ++g_failures;
  } else {
    std::printf("ok   %s == %d\n", what, got);
  }
}

// A deterministic gradient with a non-trivial alpha ramp: a flat colour would
// round-trip through a broken chroma path unnoticed.
inline std::vector<uint8_t> MakeSource(int w, int h) {
  std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4);
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      uint8_t *p = &rgba[(static_cast<size_t>(y) * w + x) * 4];
      p[0] = static_cast<uint8_t>((x * 255) / (w - 1));
      p[1] = static_cast<uint8_t>((y * 255) / (h - 1));
      p[2] = static_cast<uint8_t>(((x + y) * 255) / (w + h - 2));
      p[3] = static_cast<uint8_t>(255 - (x * 128) / (w - 1));
    }
  }
  return rgba;
}

// PSNR over every byte, alpha included.
inline double Psnr(const uint8_t *a, const uint8_t *b, size_t n) {
  double se = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
    se += d * d;
  }
  const double mse = se / static_cast<double>(n);
  if (mse == 0.0) return 1000.0;
  return 10.0 * std::log10((255.0 * 255.0) / mse);
}

inline CeyxEncodeOptions Opts(int quality, bool lossless) {
  CeyxEncodeOptions o;
  std::memset(&o, 0, sizeof(o));
  o.struct_size = sizeof(o);
  o.quality = quality;
  o.lossless = lossless ? 1 : 0;
  o.effort = 0;
  return o;
}

// A minimal but real little-endian TIFF/EXIF block: header + one IFD entry
// (Make = "CEYX"). Small enough to inline, structured enough that a reader
// which does not actually parse it will not accidentally pass.
inline std::vector<uint8_t> MakeExif() {
  std::vector<uint8_t> e = {
      'I','I', 0x2A,0x00,            // little-endian TIFF magic
      0x08,0x00,0x00,0x00,           // offset to IFD0
      0x01,0x00,                     // 1 entry
      0x0F,0x01,                     // tag 0x010F = Make
      0x02,0x00,                     // type ASCII
      0x05,0x00,0x00,0x00,           // count 5
      0x1A,0x00,0x00,0x00,           // value offset
      0x00,0x00,0x00,0x00,           // next IFD = 0
      'C','E','Y','X','\0'
  };
  return e;
}

inline void WriteFile(const char *path, const uint8_t *p, size_t n) {
  FILE *f = std::fopen(path, "wb");
  if (!f) {
    check(false, "WriteFile fopen");
    return;
  }
  const size_t wrote = std::fwrite(p, 1, n, f);
  std::fclose(f);
  if (wrote != n) check(false, "WriteFile short write");
}

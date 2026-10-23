/// Dart mirror of `CeyxImageFormat` (native/include/ceyx_encode_api.h).
/// Values are append-only and are never reused.
///
/// This is the container format for ENCODE; it is NOT the decode pixel
/// layout, which is [CeyxOutputFormat] below. The two live one screen apart
/// and are both `Ceyx*Format`, so each names the other.
enum CeyxImageFormat {
  unknown(0),
  jpeg(1),
  webp(2),
  heic(3),
  avif(4),
  jxl(5);

  const CeyxImageFormat(this.value);

  /// The int32 the C ABI expects.
  final int value;
}

/// Dart mirror of `enum CeyxOutputFormat` (native/include/raw_ffi_api.h).
///
/// The pixel layout a DECODE produces. It is NOT the encode container
/// format, which is [CeyxImageFormat] above.
///
/// FROZEN contract. The kernel arms, the converter, the binding and the
/// host-app seam all consume this shape; a consumer that needs it changed
/// stops and reports rather than editing it.
///
/// ADDITIVE: [rgba8] is the historical behaviour and remains ceyx's default.
/// Halcyon overrides the default to [yuv420] on its own side;
/// ceyx does not change its default for other consumers.
///
/// Values are append-only and are never renumbered — they cross the FFI
/// boundary as the `int32_t output_format` argument.
enum CeyxOutputFormat {
  /// 4 B/px interleaved RGBA8. `kCeyxOutputFormatRgba8`.
  rgba8(0),

  /// Planar 4:2:0, about 1.5 B/px. Single contiguous allocation, plane
  /// order Y, Cb, Cr, row stride == plane width, each plane starting at a
  /// 256-byte-aligned offset ([ceyxYuv420PlaneOffsets]). Chroma planes are
  /// `ceil(w/2) x ceil(h/2)`. `kCeyxOutputFormatYuv420`.
  yuv420(1);

  const CeyxOutputFormat(this.value);

  /// The int32 the C ABI expects.
  final int value;
}

/// Bytes a decode of [width] x [height] in [format] occupies.
///
/// Dart mirror of `ceyx_output_format_byte_count` (raw_ffi_api.h) and part of
/// the frozen contract, not a convenience: slot sizing and the binding
/// call THIS function. A caller that open-codes the arithmetic is a
/// defect by contract.
///
/// * [CeyxOutputFormat.rgba8]: `w*h*4`
/// * [CeyxOutputFormat.yuv420]: `align(Cr offset + ceil(w/2) * ceil(h/2))`,
///   see [ceyxYuv420PlaneOffsets]
///
/// Throws [ArgumentError] for a non-positive extent, so an under-allocation
/// can never be produced silently — under yuv420 an under-allocation is a
/// heap overrun, not a miscount.
int ceyxOutputFormatByteCount(CeyxOutputFormat format, int width, int height) {
  switch (format) {
    case CeyxOutputFormat.rgba8:
      _checkExtent(width, height);
      return width * height * 4;
    case CeyxOutputFormat.yuv420:
      final offsets = ceyxYuv420PlaneOffsets(width, height);
      return _alignYuv420Plane(offsets[2] + _chromaBytes(width, height));
  }
}

/// Byte offsets of the Y, Cb and Cr planes of a yuv420 decode of [width] x
/// [height]: Y at 0, Cb at `align(w*h)`, Cr at `align(Cb + ceil(w/2) *
/// ceil(h/2))`, where `align` rounds up to 256 bytes so the GPU binds every
/// plane in place. Dart mirror of `ceyx::yuv420_plane_layout`
/// (ceyx_output_format_size.h). Throws [ArgumentError] for a non-positive
/// extent.
List<int> ceyxYuv420PlaneOffsets(int width, int height) {
  _checkExtent(width, height);
  final cb = _alignYuv420Plane(width * height);
  return [0, cb, _alignYuv420Plane(cb + _chromaBytes(width, height))];
}

void _checkExtent(int width, int height) {
  if (width <= 0 || height <= 0) {
    throw ArgumentError('extent must be positive, got ${width}x$height');
  }
}

int _chromaBytes(int width, int height) =>
    ((width + 1) ~/ 2) * ((height + 1) ~/ 2);

int _alignYuv420Plane(int bytes) => (bytes + 255) ~/ 256 * 256;

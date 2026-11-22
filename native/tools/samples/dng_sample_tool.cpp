// dng_sample_tool - Phase 24 sample tool (verification tool, never run by CI).
//
//   dng_sample_tool convert --in SRC.dng|SRC.raf --out DST.dng --format u16|f16|f24|f32|u32
//                           --compression none|deflate [--drop-opcodelist3]
//     Reads the 8/16-bit Stage 1 image of SRC with the Adobe DNG SDK, rescales it and
//     writes DST with dng_image_writer::WriteDNG. A SRC ending in .raf is an X-Trans RAF:
//     the LibRaw frontend (LibRawFrontendContext + LibRawGpuInputAdapter, the route the
//     RAF decode uses) supplies the uint16 mosaic, the 6x6 pattern, black, white, the
//     colour matrix and the as-shot neutral; the 36-entry pattern is printed to stdout.
//     A RAF that is not X-Trans, or has no colour data, exits non-zero.
//     Format u16 writes the source samples unchanged. Per plane (black B, white W, source
//     bit depth n = 8 or 16):
//       float  value / W      BlackLevel B / W   WhiteLevel 1
//       u32    value << (32-n) BlackLevel B << (32-n)   WhiteLevel W << (32-n)
//     16/24-bit float files hold the value rounded by the SDK writer (RawFloatBitDepth).
//     The source must have one uniform BlackLevel per plane, no black deltas and no
//     LinearizationTable. Output is deterministic (same inputs, same bytes).
//
//   dng_sample_tool verify FILE.dng [FILE.dng ...]
//     SDK reader, Stage 2, Stage 3 (BuildStage3Image) and SDK render (sRGB, 8-bit) per
//     file. Prints one "[verify] <path> status=<ok|black|error> nonzero_pct=<x>" line.
//     rc 0 only when every file completes and more than 1 % of its RGB bytes are non-zero.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <dng_camera_profile.h>
#include <dng_color_space.h>
#include <dng_exceptions.h>
#include <dng_file_stream.h>
#include <dng_host.h>
#include <dng_image.h>
#include <dng_image_writer.h>
#include <dng_info.h>
#include <dng_linearization_info.h>
#include <dng_negative.h>
#include <dng_opcode_list.h>
#include <dng_pixel_buffer.h>
#include <dng_render.h>
#include <dng_tag_values.h>
#include <dng_utils.h>

#include "libraw_frontend.h"
#include "libraw_gpu_input_adapter.h"

namespace {

constexpr uint32_t kRowsPerBand = 256;
constexpr double kMinimumNonZeroPercent = 1.0;
constexpr uint32_t kXTransPatternSide = 6;
constexpr uint32_t kXTransPatternCount = kXTransPatternSide * kXTransPatternSide;
constexpr uint32_t kRgbColorCount = 3;
constexpr size_t kReasonCapacity = 256;
constexpr const char *kRafExtension = ".raf";

[[noreturn]] void fail(const std::string &message) {
  std::fprintf(stderr, "dng_sample_tool: %s\n", message.c_str());
  std::exit(2);
}

struct ParsedNegative {
  std::unique_ptr<dng_file_stream> stream;
  dng_info info;
  AutoPtr<dng_negative> negative;
};

// Same parse sequence as the pipeline: Stage 1 pixels are read, no opcode list runs.
void parseNegative(dng_host &host, const std::string &path, ParsedNegative &parsed) {
  parsed.stream = std::make_unique<dng_file_stream>(path.c_str());
  parsed.info.Parse(host, *parsed.stream);
  parsed.info.PostParse(host);
  if (!parsed.info.IsValidDNG() || parsed.info.fMainIndex >= parsed.info.fIFDCount)
    fail("not a valid DNG: " + path);
  parsed.negative.Reset(host.Make_dng_negative());
  parsed.negative->Parse(host, *parsed.stream, parsed.info);
  parsed.negative->PostParse(host, *parsed.stream, parsed.info);
  parsed.negative->ReadStage1Image(host, *parsed.stream, parsed.info);
}

dng_pixel_buffer interleavedBuffer(const dng_rect &area, uint32_t planes, uint32_t pixel_type,
                                   uint32_t pixel_size, void *data) {
  dng_pixel_buffer buffer;
  buffer.fArea = area;
  buffer.fPlane = 0;
  buffer.fPlanes = planes;
  buffer.fPixelType = pixel_type;
  buffer.fPixelSize = pixel_size;
  buffer.fData = data;
  buffer.fRowStep = static_cast<int32>(area.W() * planes);
  buffer.fColStep = static_cast<int32>(planes);
  buffer.fPlaneStep = 1;
  return buffer;
}

struct Options {
  std::string input;
  std::string output;
  std::string format;
  std::string compression;
  bool drop_opcode_list3 = false;
};

std::string requireValue(int argc, char **argv, int &index) {
  if (index + 1 >= argc) fail(std::string("missing value after ") + argv[index]);
  return argv[++index];
}

Options parseConvertOptions(int argc, char **argv) {
  Options options;
  for (int index = 2; index < argc; ++index) {
    const std::string flag = argv[index];
    if (flag == "--in") options.input = requireValue(argc, argv, index);
    else if (flag == "--out") options.output = requireValue(argc, argv, index);
    else if (flag == "--format") options.format = requireValue(argc, argv, index);
    else if (flag == "--compression") options.compression = requireValue(argc, argv, index);
    else if (flag == "--drop-opcodelist3") options.drop_opcode_list3 = true;
    else fail("unknown convert flag: " + flag);
  }
  if (options.input.empty() || options.output.empty()) fail("convert needs --in and --out");
  if (options.format != "u16" && options.format != "f16" && options.format != "f24" &&
      options.format != "f32" && options.format != "u32")
    fail("--format must be u16, f16, f24, f32 or u32, got '" + options.format + "'");
  if (options.compression != "none" && options.compression != "deflate")
    fail("--compression must be none or deflate, got '" + options.compression + "'");
  return options;
}

struct PlaneLevels {
  double black = 0.0;
  uint32_t white = 0;
};

// One uniform black per plane; anything else the rescale cannot carry exactly.
std::vector<PlaneLevels> readLevels(const dng_negative &negative, uint32_t planes) {
  const dng_linearization_info *linearization = negative.GetLinearizationInfo();
  if (linearization == nullptr) fail("source has no linearization info");
  if (linearization->fLinearizationTable.Get() != nullptr)
    fail("source has a LinearizationTable; the converter carries black/white levels only");
  if (linearization->RowBlackCount() != 0 || linearization->ColumnBlackCount() != 0)
    fail("source has black level deltas; the converter carries uniform black levels only");
  std::vector<PlaneLevels> levels(planes);
  for (uint32_t plane = 0; plane < planes; ++plane) {
    const double first = linearization->BlackLevel(0, 0, plane).As_real64();
    for (uint32_t row = 0; row < linearization->fBlackLevelRepeatRows; ++row)
      for (uint32_t column = 0; column < linearization->fBlackLevelRepeatCols; ++column)
        if (linearization->BlackLevel(row, column, plane).As_real64() != first)
          fail("source BlackLevel differs inside plane " + std::to_string(plane));
    levels[plane].black = first;
    levels[plane].white = negative.WhiteLevel(plane);
    if (levels[plane].white == 0) fail("source WhiteLevel is 0");
  }
  return levels;
}

bool isRafPath(const std::string &path) {
  const size_t length = std::strlen(kRafExtension);
  if (path.size() < length) return false;
  for (size_t index = 0; index < length; ++index)
    if (std::tolower(static_cast<unsigned char>(path[path.size() - length + index])) != kRafExtension[index])
      return false;
  return true;
}

// SDK colour key of one RAF CFA site; FujiGreen is green.
uint32_t sdkColorKey(RawColorKey key) {
  switch (key) {
    case kRawColorKeyRed: return colorKeyRed;
    case kRawColorKeyGreen:
    case kRawColorKeyFujiGreen: return colorKeyGreen;
    case kRawColorKeyBlue: return colorKeyBlue;
    default: fail("RAF CFA colour key " + std::to_string(static_cast<int>(key)) + " is not R, G or B");
  }
}

// Builds the negative of an X-Trans RAF: Stage 1 = the full raw plane (u16), the plane the
// RAF decode hands to the GPU, so xtrans_abs is the pattern at plane (0, 0).
void buildNegativeFromRaf(dng_host &host, const std::string &path, ParsedNegative &parsed) {
  LibRawFrontendContext context;
  const RawErrorCode open_code = context.open_and_unpack(path.c_str());
  if (open_code != kRawSuccess)
    fail("LibRaw could not open " + path + ", error code " + std::to_string(static_cast<int>(open_code)));
  const LibRawRawView &view = context.raw_view();
  if (view.filters != 9 || view.xtrans_pattern == nullptr)
    fail("expected an X-Trans RAF (LibRaw filters 9 with a 6x6 pattern), got filters " +
         std::to_string(view.filters) + " for " + path);
  if (view.raw_color != 0)
    fail("LibRaw has no colour data for the camera of " + path + " (raw_color " +
         std::to_string(view.raw_color) + ")");

  LibRawGpuInputAdapter adapter;
  RawGpuInput input;
  RawDevelopParams develop;
  char reason[kReasonCapacity] = {0};
  const RawErrorCode adapter_code = adapter.build(context, &input, &develop, reason, sizeof(reason));
  if (adapter_code != kRawSuccess) fail("LibRaw adapter rejected " + path + ": " + reason);

  std::printf("[xtrans_abs] %s", path.c_str());
  for (uint32_t index = 0; index < kXTransPatternCount; ++index)
    std::printf(" %d", static_cast<int>(static_cast<unsigned char>(view.xtrans_pattern[index])));
  std::printf("\n");

  const dng_rect bounds(0, 0, static_cast<int32>(view.raw_height), static_cast<int32>(view.raw_width));
  AutoPtr<dng_image> image(host.Make_dng_image(bounds, 1, ttShort));
  std::vector<uint16_t> row(view.raw_width);
  for (uint32_t y = 0; y < view.raw_height; ++y) {
    const unsigned char *source = static_cast<const unsigned char *>(view.plane.data) +
                                  static_cast<int64_t>(y) * view.plane.row_stride_bytes;
    for (uint32_t x = 0; x < view.raw_width; ++x)
      std::memcpy(&row[x], source + static_cast<int64_t>(x) * view.plane.pixel_stride_bytes, sizeof(uint16_t));
    const dng_rect band(static_cast<int32>(y), 0, static_cast<int32>(y) + 1, static_cast<int32>(view.raw_width));
    dng_pixel_buffer buffer = interleavedBuffer(band, 1, ttShort, sizeof(uint16_t), row.data());
    image->Put(buffer);
  }

  parsed.negative.Reset(host.Make_dng_negative());
  dng_negative &negative = *parsed.negative;
  negative.SetColorChannels(kRgbColorCount);
  negative.SetColorKeys(colorKeyRed, colorKeyGreen, colorKeyBlue);
  // The SDK knows the standard Fuji 6x6 pattern at 36 phases: pick the phase equal to the
  // RAF pattern, otherwise fail rather than write a different pattern.
  bool phase_found = false;
  for (uint32_t phase = 0; phase < kXTransPatternCount && !phase_found; ++phase) {
    negative.SetFujiMosaic6x6(phase);
    phase_found = true;
    for (uint32_t index = 0; index < kXTransPatternCount && phase_found; ++index)
      phase_found = negative.GetMosaicInfo()->fCFAPattern[index / kXTransPatternSide][index % kXTransPatternSide] ==
                    sdkColorKey(input.layout.cfa_pattern[index]);
  }
  if (!phase_found) fail("the RAF X-Trans pattern is not a phase of the standard Fuji 6x6 pattern: " + path);

  // One uniform black level: the converter carries no per-site black pattern.
  const float black = input.black.values[0];
  for (uint32_t index = 0; index < input.black.repeat_width * input.black.repeat_height; ++index)
    if (input.black.values[index] != black)
      fail("RAF black level differs between CFA sites (" + std::to_string(input.black.values[index]) +
           " vs " + std::to_string(black) + "): " + path);
  negative.SetActiveArea(bounds);
  negative.SetBlackLevel(black, -1);
  negative.SetWhiteLevel(static_cast<uint32>(input.white_level[0]), -1);
  negative.SetDefaultCropSize(view.visible_width, view.visible_height);
  negative.SetDefaultCropOrigin(view.visible_left, view.visible_top);

  dng_vector neutral(kRgbColorCount);
  for (uint32_t channel = 0; channel < kRgbColorCount; ++channel)
    neutral[channel] = input.as_shot_neutral[channel];
  negative.SetCameraNeutral(neutral);

  // ColorMatrix1 is XYZ -> camera: LibRaw cam_xyz rows 0..2 (4x3, row = camera channel).
  dng_matrix matrix(kRgbColorCount, kRgbColorCount);
  for (uint32_t r = 0; r < kRgbColorCount; ++r)
    for (uint32_t c = 0; c < kRgbColorCount; ++c) matrix[r][c] = view.cam_xyz[r * kRgbColorCount + c];
  AutoPtr<dng_camera_profile> profile(new dng_camera_profile);
  profile->SetName("Ceyx LibRaw");
  profile->SetColorMatrix1(matrix);
  profile->SetCalibrationIlluminant1(lsD65);
  negative.AddProfile(profile);

  negative.SetStage1Image(image);
}

int writeConverted(dng_host &host, dng_negative &negative, const Options &options) {
  negative.ClearRawImageDigest();
  if (options.drop_opcode_list3) negative.OpcodeList3().Clear();
  dng_file_stream output(options.output.c_str(), true);
  dng_image_writer writer;
  writer.WriteDNG(host, output, negative, nullptr, dngVersion_Current, options.compression == "none");
  output.Flush();
  std::printf("[convert] %s -> %s format=%s compression=%s drop_ol3=%d\n", options.input.c_str(),
              options.output.c_str(), options.format.c_str(), options.compression.c_str(),
              options.drop_opcode_list3 ? 1 : 0);
  return 0;
}

int convert(const Options &options) {
  dng_host host;
  ParsedNegative parsed;
  if (isRafPath(options.input)) buildNegativeFromRaf(host, options.input, parsed);
  else parseNegative(host, options.input, parsed);
  if (options.format == "u16") {
    if (parsed.negative->Stage1Image()->PixelType() != ttShort)
      fail("--format u16 needs a 16 bit integer source: " + options.input);
    return writeConverted(host, *parsed.negative, options);
  }
  dng_negative &negative = *parsed.negative;
  const dng_image &source = *negative.Stage1Image();
  const uint32_t source_type = source.PixelType();
  if (source_type != ttByte && source_type != ttShort)
    fail("source Stage 1 must be 8 or 16 bit integer, pixel type " + std::to_string(source_type));
  const uint32_t source_bits = source_type == ttByte ? 8 : 16;
  const dng_rect bounds = source.Bounds();
  const uint32_t planes = source.Planes();
  const std::vector<PlaneLevels> levels = readLevels(negative, planes);

  const bool to_float = options.format != "u32";
  const uint32_t shift = 32 - source_bits;
  const uint32_t target_type = to_float ? ttFloat : ttLong;
  AutoPtr<dng_image> target(host.Make_dng_image(bounds, planes, target_type));

  for (int32 top = bounds.t; top < bounds.b; top += kRowsPerBand) {
    const dng_rect band(top, bounds.l, std::min<int32>(top + kRowsPerBand, bounds.b), bounds.r);
    const size_t count = static_cast<size_t>(band.W()) * band.H() * planes;
    std::vector<uint16_t> input16(source_type == ttShort ? count : 0);
    std::vector<uint8_t> input8(source_type == ttByte ? count : 0);
    void *input_data = source_type == ttShort ? static_cast<void *>(input16.data())
                                              : static_cast<void *>(input8.data());
    dng_pixel_buffer input_buffer = interleavedBuffer(band, planes, source_type, source_bits / 8, input_data);
    source.Get(input_buffer);
    std::vector<float> output_float(to_float ? count : 0);
    std::vector<uint32_t> output_long(to_float ? 0 : count);
    for (size_t index = 0; index < count; ++index) {
      const uint32_t value = source_type == ttShort ? input16[index] : input8[index];
      const uint32_t plane = static_cast<uint32_t>(index % planes);
      if (to_float)
        output_float[index] = static_cast<float>(static_cast<double>(value) / levels[plane].white);
      else
        output_long[index] = value << shift;
    }
    void *output_data = to_float ? static_cast<void *>(output_float.data())
                                 : static_cast<void *>(output_long.data());
    dng_pixel_buffer output_buffer = interleavedBuffer(band, planes, target_type, 4, output_data);
    target->Put(output_buffer);
  }

  negative.SetStage1Image(target);
  for (uint32_t plane = 0; plane < planes; ++plane) {
    if (to_float) {
      negative.SetBlackLevel(levels[plane].black / levels[plane].white, static_cast<int32>(plane));
      negative.SetWhiteLevel(1, static_cast<int32>(plane));
    } else {
      negative.SetBlackLevel(levels[plane].black * (1ull << shift), static_cast<int32>(plane));
      negative.SetWhiteLevel(levels[plane].white << shift, static_cast<int32>(plane));
    }
  }
  if (to_float) negative.SetRawFloatBitDepth(options.format == "f16" ? 16 : options.format == "f24" ? 24 : 32);
  return writeConverted(host, negative, options);
}

// Returns the percentage of non-zero bytes of the SDK sRGB 8-bit render of `path`.
double renderNonZeroPercent(const std::string &path) {
  dng_host host;
  ParsedNegative parsed;
  parseNegative(host, path, parsed);
  dng_negative &negative = *parsed.negative;
  negative.BuildStage2Image(host);
  negative.BuildStage3Image(host);
  dng_render renderer(host, negative);
  renderer.SetFinalSpace(dng_space_sRGB::Get());
  renderer.SetFinalPixelType(ttByte);
  AutoPtr<dng_image> rendered(renderer.Render());
  if (rendered.Get() == nullptr) fail("SDK render returned no image: " + path);
  const dng_rect bounds = rendered->Bounds();
  std::vector<uint8_t> bytes(static_cast<size_t>(bounds.W()) * bounds.H() * 3);
  dng_pixel_buffer buffer = interleavedBuffer(bounds, 3, ttByte, 1, bytes.data());
  rendered->Get(buffer);
  const size_t nonzero = static_cast<size_t>(std::count_if(bytes.begin(), bytes.end(), [](uint8_t b) { return b != 0; }));
  return 100.0 * static_cast<double>(nonzero) / static_cast<double>(bytes.size());
}

int verify(int argc, char **argv) {
  if (argc < 3) fail("verify needs at least one file");
  int failures = 0;
  for (int index = 2; index < argc; ++index) {
    const std::string path = argv[index];
    try {
      const double percent = renderNonZeroPercent(path);
      const bool ok = percent > kMinimumNonZeroPercent;
      std::printf("[verify] %s status=%s nonzero_pct=%.3f\n", path.c_str(), ok ? "ok" : "black", percent);
      if (!ok) ++failures;
    } catch (const dng_exception &error) {
      std::printf("[verify] %s status=error dng_error=%d\n", path.c_str(), static_cast<int>(error.ErrorCode()));
      ++failures;
    }
  }
  std::printf("[verify] files=%d failures=%d\n", argc - 2, failures);
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2) fail("usage: dng_sample_tool convert|verify ...");
  const std::string mode = argv[1];
  try {
    if (mode == "convert") return convert(parseConvertOptions(argc, argv));
    if (mode == "verify") return verify(argc, argv);
  } catch (const dng_exception &error) {
    std::fprintf(stderr, "dng_sample_tool: SDK error %d\n", static_cast<int>(error.ErrorCode()));
    return 1;
  }
  fail("unknown mode: " + mode);
}

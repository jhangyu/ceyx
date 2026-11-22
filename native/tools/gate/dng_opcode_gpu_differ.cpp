// dng_opcode_gpu_differ.cpp -- per-sample "GPU opcode chain output equals Adobe
// DNG SDK output" differ. Opt-in tool: built on demand, never run by CI and not
// a test case (user decision 2026-11-22). Shared by every session that moves an
// opcode list to the GPU; the manifest `list` field selects the list.
//
//   parse <dng> [list]             SDK parse (list 1|2|3, default 1): print that list's
//                                  opcodes and parameters, the pre-opcode image hash,
//                                  and spool_equal=yes|no (the SDK's
//                                  dng_opcode_list::Spool of the parsed list vs
//                                  the bytes stored in the file).
//   run <manifest.json|dng>...     per sample: SDK side = per-opcode AboutToApply +
//                                  Apply on a copy of the pre-image at its native
//                                  pixel type (list 1: Stage 1; list 2: Stage 2 built
//                                  with OpcodeList2 cleared; list 3: the image the
//                                  decode hands to the OpcodeList3 chain, via
//                                  dng_opcode_gpu_capture_pre_opcode3); GPU side =
//                                  dng_opcode_gpu_run_list_on_image. One line per
//                                  sample and a final SUMMARY line.
//   options: --thread-check        also run the SDK side a second time at the default
//                                  thread count and once with one thread; report
//                                  sdk_repeat_equal=yes|no (run-to-run randomness)
//                                  and thread_equal=yes|no (1 thread vs N threads)
//                                  per sample.
//   stage2 <manifest.json|dng>...  per sample (any list; the list field is ignored, no poke):
//                                  device Stage 2 (dng_stage2_device_build: seed upload,
//                                  OpcodeList1, linearize, OpcodeList2 on the GPU) against the
//                                  SDK Stage 2 (BuildStage2Image, the file's own OpcodeList2
//                                  applied by the SDK), bit for bit.
//                                  The GPU side applies the opcode lists itself. One line per
//                                  sample (bounds, hashes, differ, device-to-host copies and
//                                  bytes, seed fields, error codes) and a final SUMMARY line.
//   selftest                       built-in red/green checks of the comparison
//                                  (float sign of zero and NaN payloads).
//
// Image hash: FNV-1a 64 over the samples in row-major, pixel-interleaved order,
// each sample as little-endian bytes of the image's native pixel type
// (ttByte / ttSByte 1, ttShort / ttSShort 2, ttLong / ttSLong / ttFloat 4 bytes;
// the SDK has no half-float pixel type: 16-bit float data is a ttShort or
// ttFloat image). Samples are compared as raw bit patterns (uint32), never by
// value: float signed zero and NaN payloads count as differences.
//
// Manifest: a JSON array of objects (or {"samples": [...]}); read per object:
// `file` (relative to the manifest), `list` (1, 2 or 3, default 1),
// `expect` or `expected` ("ok" | "expected_error" | "skipped"), `poke` (file
// relative to the manifest: lines `x y plane value`, absolute image coordinates,
// `#` comments; applied to the pre-image before both sides). Other fields are ignored.
//
// Build: cmake --build native/build --target dng_opcode_gpu_differ
// Run:   ./native/build/dng_opcode_gpu_differ run <manifest.json>
//        exit 0 = SUMMARY errors=0 differ0=<ok rows> blind=0, else 1.
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dng_exceptions.h>
#include <dng_file_stream.h>
#include <dng_host.h>
#include <dng_ifd.h>
#include <dng_image.h>
#include <dng_info.h>
#include <dng_memory_stream.h>
#include <dng_negative.h>
#include <dng_opcode_list.h>
#include <dng_opcodes.h>
#include <dng_pixel_buffer.h>
#include <dng_tag_values.h>

#include "concurrent_dng_host.h"
#include "dng_halide_device.h"
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_harness.h"

namespace {

constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;  // FNV-1a 64 standard offset basis
constexpr uint64_t kFnvPrime = 0x100000001b3ull;
constexpr size_t kMaxParameterBytesPrinted = 64;
constexpr uint32_t kFirstSupportedList = 1;
constexpr uint32_t kLastSupportedList = 3;

struct Sample {
  std::string file;
  uint32_t list = 1;
  std::string expect = "ok";
  std::string expect_stage2;  // empty = the stage2 mode uses `expect`
  std::string poke;  // empty = none
};

// ---------------------------------------------------------------- manifest --

// A flat scanner for the manifest subset: objects whose top-level values are
// strings or numbers; nested values are skipped by bracket depth.
class ManifestScanner {
 public:
  explicit ManifestScanner(const std::string &text) : text_(text) {}

  std::vector<Sample> samples() {
    const size_t array_begin = text_.find('[');
    if (array_begin == std::string::npos) fail("no '[' array found");
    position_ = array_begin + 1;
    std::vector<Sample> result;
    while (true) {
      skipSeparators();
      if (position_ >= text_.size()) fail("unterminated array");
      if (text_[position_] == ']') return result;
      if (text_[position_] != '{') fail("expected '{' at offset " + std::to_string(position_));
      result.push_back(object());
    }
  }

 private:
  [[noreturn]] void fail(const std::string &what) const {
    std::fprintf(stderr, "manifest: %s\n", what.c_str());
    std::exit(2);
  }

  void skipSeparators() {
    while (position_ < text_.size() && (std::isspace(static_cast<unsigned char>(text_[position_])) ||
                                        text_[position_] == ','))
      ++position_;
  }

  std::string stringValue() {
    ++position_;  // opening quote
    std::string value;
    while (position_ < text_.size() && text_[position_] != '"') {
      if (text_[position_] == '\\' && position_ + 1 < text_.size()) ++position_;
      value += text_[position_++];
    }
    ++position_;  // closing quote
    return value;
  }

  void skipNested() {
    int depth = 0;
    do {
      const char c = text_[position_];
      if (c == '"') {
        stringValue();
        continue;
      }
      if (c == '{' || c == '[') ++depth;
      if (c == '}' || c == ']') --depth;
      ++position_;
    } while (depth > 0 && position_ < text_.size());
  }

  Sample object() {
    ++position_;  // '{'
    Sample sample;
    while (true) {
      skipSeparators();
      if (position_ >= text_.size()) fail("unterminated object");
      if (text_[position_] == '}') {
        ++position_;
        return sample;
      }
      if (text_[position_] != '"') fail("expected key at offset " + std::to_string(position_));
      const std::string key = stringValue();
      skipSeparators();
      if (text_[position_] != ':') fail("expected ':' after key " + key);
      ++position_;
      skipSeparators();
      const char first = text_[position_];
      if (first == '{' || first == '[') {
        skipNested();
      } else if (first == '"') {
        const std::string value = stringValue();
        if (key == "file") sample.file = value;
        if (key == "expect" || key == "expected") sample.expect = value;
        if (key == "expect_stage2") sample.expect_stage2 = value;
        if (key == "poke") sample.poke = value;
      } else {
        const size_t begin = position_;
        while (position_ < text_.size() && text_[position_] != ',' && text_[position_] != '}' &&
               !std::isspace(static_cast<unsigned char>(text_[position_])))
          ++position_;
        if (key == "list") sample.list = static_cast<uint32_t>(std::stoul(text_.substr(begin, position_ - begin)));
      }
    }
  }

  const std::string &text_;
  size_t position_ = 0;
};

std::string directoryOf(const std::string &path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

bool endsWith(const std::string &text, const std::string &suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::vector<Sample> loadSamples(int argc, char **argv, int first) {
  std::vector<Sample> samples;
  for (int i = first; i < argc; ++i) {
    const std::string argument = argv[i];
    if (!endsWith(argument, ".json")) {
      samples.push_back(Sample{argument, 1, "ok", ""});
      continue;
    }
    std::ifstream stream(argument, std::ios::binary);
    if (!stream) {
      std::fprintf(stderr, "cannot read manifest %s\n", argument.c_str());
      std::exit(2);
    }
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    for (Sample sample : ManifestScanner(text).samples()) {
      const bool absolute = !sample.file.empty() && (sample.file[0] == '/' || sample.file.find(':') != std::string::npos);
      if (!absolute) sample.file = directoryOf(argument) + sample.file;
      if (!sample.poke.empty() && sample.poke[0] != '/' && sample.poke.find(':') == std::string::npos)
        sample.poke = directoryOf(argument) + sample.poke;
      samples.push_back(sample);
    }
  }
  return samples;
}

// ------------------------------------------------------------------ images --

struct Pixels {
  dng_rect bounds;
  uint32_t planes = 0;
  uint32_t pixel_type = 0;
  std::vector<uint32_t> values;  // raw sample bits, row-major, pixel-interleaved
};

uint32_t bytesPerSample(uint32_t pixel_type) {
  switch (pixel_type) {
    case ttByte:
    case ttSByte: return 1;
    case ttShort:
    case ttSShort: return 2;
    case ttLong:
    case ttSLong:
    case ttFloat: return 4;
    default:
      std::fprintf(stderr, "unsupported pixel type %u\n", pixel_type);
      std::exit(2);
  }
}

// Densely interleaved descriptor over `data` (one buffer layout for Get and Put).
dng_pixel_buffer interleavedBuffer(const dng_rect &bounds, uint32_t planes, uint32_t pixel_type, void *data) {
  dng_pixel_buffer buffer;
  buffer.fArea = bounds;
  buffer.fPlane = 0;
  buffer.fPlanes = planes;
  buffer.fPixelType = pixel_type;
  buffer.fPixelSize = bytesPerSample(pixel_type);
  buffer.fData = data;
  buffer.fRowStep = static_cast<int32>(bounds.W() * planes);
  buffer.fColStep = static_cast<int32>(planes);
  buffer.fPlaneStep = 1;
  return buffer;
}

Pixels readPixels(const dng_image &image) {
  Pixels pixels;
  pixels.bounds = image.Bounds();
  pixels.planes = image.Planes();
  pixels.pixel_type = image.PixelType();
  const uint32_t sample_bytes = bytesPerSample(pixels.pixel_type);
  const size_t count = static_cast<size_t>(pixels.bounds.W()) * pixels.bounds.H() * pixels.planes;
  std::vector<uint8_t> raw(count * sample_bytes);
  dng_pixel_buffer buffer = interleavedBuffer(pixels.bounds, pixels.planes, pixels.pixel_type, raw.data());
  image.Get(buffer);
  pixels.values.resize(count);
  for (size_t i = 0; i < count; ++i) {
    uint32_t value = 0;
    std::memcpy(&value, raw.data() + i * sample_bytes, sample_bytes);  // little-endian host
    pixels.values[i] = value;
  }
  return pixels;
}

// `hash_type` is the pixel type whose byte width serialises each sample, so the
// SDK result and a widened GPU result hash over the same byte layout.
uint64_t hashPixels(const Pixels &pixels, uint32_t hash_type) {
  const uint32_t sample_bytes = bytesPerSample(hash_type);
  uint64_t hash = kFnvOffsetBasis;
  for (const uint32_t value : pixels.values) {
    for (uint32_t byte = 0; byte < sample_bytes; ++byte) {
      hash ^= (value >> (8 * byte)) & 0xFF;
      hash *= kFnvPrime;
    }
  }
  return hash;
}

std::string boundsText(const dng_rect &bounds) {
  char text[96];
  std::snprintf(text, sizeof(text), "%d,%d,%d,%d", bounds.t, bounds.l, bounds.b, bounds.r);
  return text;
}

// -------------------------------------------------------------- SDK access --

struct ParsedNegative {
  std::unique_ptr<dng_file_stream> stream;
  dng_info info;
  AutoPtr<dng_negative> negative;
  uint32_t list_count[kLastSupportedList + 1] = {};   // stored byte count per list number
  uint64_t list_offset[kLastSupportedList + 1] = {};  // stored file offset per list number
};

// Mirrors parseDngFile (dng_pipeline.cpp): Stage-1 pixels are read, no opcode list runs.
void parseNegative(dng_host &host, const std::string &path, ParsedNegative &parsed) {
  parsed.stream = std::make_unique<dng_file_stream>(path.c_str());
  parsed.info.Parse(host, *parsed.stream);
  parsed.info.PostParse(host);
  if (!parsed.info.IsValidDNG() || parsed.info.fMainIndex >= parsed.info.fIFDCount)
    ThrowBadFormat("not a valid DNG");
  parsed.negative.Reset(host.Make_dng_negative());
  parsed.negative->Parse(host, *parsed.stream, parsed.info);
  parsed.negative->PostParse(host, *parsed.stream, parsed.info);
  const dng_ifd &mainIfd = *parsed.info.fIFD[parsed.info.fMainIndex];
  parsed.list_count[1] = mainIfd.fOpcodeList1Count;
  parsed.list_offset[1] = mainIfd.fOpcodeList1Offset;
  parsed.list_count[2] = mainIfd.fOpcodeList2Count;
  parsed.list_offset[2] = mainIfd.fOpcodeList2Offset;
  parsed.list_count[3] = mainIfd.fOpcodeList3Count;
  parsed.list_offset[3] = mainIfd.fOpcodeList3Offset;
  parsed.negative->ReadStage1Image(host, *parsed.stream, parsed.info);
}

std::string errorText(const dng_exception &error) {
  return "dng_error_" + std::to_string(error.ErrorCode());
}

std::string hex16(uint64_t value) {
  char text[20];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
  return text;
}

// ------------------------------------------------------------------- parse --

std::string parametersHex(dng_host &host, const dng_opcode &opcode) {
  dng_memory_stream stream(host.Allocator());
  stream.SetBigEndian();
  opcode.PutData(stream);
  const uint64_t length = stream.Length();
  AutoPtr<dng_memory_block> block(stream.AsMemoryBlock(host.Allocator()));
  const uint8_t *bytes = block->Buffer_uint8();
  std::string text = "bytes=" + std::to_string(length) + " data=";
  const size_t shown = static_cast<size_t>(std::min<uint64_t>(length, kMaxParameterBytesPrinted));
  for (size_t i = 0; i < shown; ++i) {
    char byte[4];
    std::snprintf(byte, sizeof(byte), "%02x", bytes[i]);
    text += byte;
  }
  if (shown < length) text += "...";
  return text;
}

// FixBadPixelsConstant data: byte count u32 (8), constant u32, bayer phase u32 (SDK dng_bad_pixels.cpp:85).
std::string decodedParameters(dng_host &host, const dng_opcode &opcode) {
  if (opcode.OpcodeID() != dngOpcode_FixBadPixelsConstant) return std::string();
  dng_memory_stream stream(host.Allocator());
  stream.SetBigEndian();
  opcode.PutData(stream);
  stream.SetReadPosition(0);
  stream.Get_uint32();  // byte count
  const uint32_t constant = stream.Get_uint32();
  const uint32_t phase = stream.Get_uint32();
  char text[96];
  std::snprintf(text, sizeof(text), " constant=%u bayer_phase=%u,%u", constant, phase >> 1, phase & 1);
  return text;
}

dng_opcode_list &listFor(dng_negative &negative, uint32_t list_number);
Pixels preImagePixels(const std::string &path, uint32_t list_number);

bool spoolEqualsFile(dng_host &host, ParsedNegative &parsed, uint32_t list_number) {
  const dng_opcode_list &list = listFor(*parsed.negative, list_number);
  const uint32_t stored_count = parsed.list_count[list_number];
  if (list.IsEmpty()) return stored_count == 0;
  AutoPtr<dng_memory_block> spool;
  try {
    spool.Reset(list.Spool(host));
  } catch (const dng_exception &) {
    return false;
  }
  if (!spool.Get() || spool->LogicalSize() != stored_count) return false;
  std::vector<uint8_t> stored(stored_count);
  parsed.stream->SetReadPosition(parsed.list_offset[list_number]);
  parsed.stream->Get(stored.data(), stored_count);
  return std::memcmp(stored.data(), spool->Buffer(), stored.size()) == 0;
}

int parseMode(const std::string &path, uint32_t list_number) {
  ConcurrentDngHost host;
  ParsedNegative parsed;
  try {
    parseNegative(host, path, parsed);
  } catch (const dng_exception &error) {
    std::printf("parse %s err=%s\n", path.c_str(), errorText(error).c_str());
    return 1;
  }
  const dng_opcode_list &list = listFor(*parsed.negative, list_number);
  Pixels pre;
  try {
    pre = preImagePixels(path, list_number);
  } catch (const dng_exception &error) {
    std::printf("parse %s list=%u pre_image_err=%s\nspool_equal=error\n", path.c_str(), list_number,
                errorText(error).c_str());
    return 1;
  }
  std::printf("parse %s list=%u opcodes=%u %ux%u planes=%u pixel_type=%u pre=%s\n", path.c_str(), list_number,
              list.Count(), static_cast<unsigned>(pre.bounds.W()), static_cast<unsigned>(pre.bounds.H()),
              pre.planes, pre.pixel_type, hex16(hashPixels(pre, pre.pixel_type)).c_str());
  for (uint32_t i = 0; i < list.Count(); ++i) {
    const dng_opcode &opcode = list.Entry(i);
    std::printf("  opcode %u id=%u name=%s version=0x%08x flags=0x%x %s%s\n", i, opcode.OpcodeID(),
                dng_opcode_gpu_name(opcode.OpcodeID()), opcode.MinVersion(), opcode.Flags(),
                parametersHex(host, opcode).c_str(), decodedParameters(host, opcode).c_str());
  }
  std::printf("spool_equal=%s\n", spoolEqualsFile(host, parsed, list_number) ? "yes" : "no");
  return 0;
}

// --------------------------------------------------------------------- run --

struct SideResult {
  bool ok = false;
  std::string error;  // empty when ok
  Pixels pixels;
};

dng_opcode_list &listFor(dng_negative &negative, uint32_t list_number) {
  switch (list_number) {
    case 1: return negative.OpcodeList1();
    case 2: return negative.OpcodeList2();
    case 3: return negative.OpcodeList3();
    default:
      std::fprintf(stderr, "list %u not supported\n", list_number);
      std::exit(2);
  }
}

// The image the list under test starts from, as host pixels. List 1: Stage 1.
// List 2: Stage 2 built from a parse whose OpcodeList2 is cleared. List 3: the
// image the decode hands to the OpcodeList3 chain.
Pixels preImagePixels(const std::string &path, uint32_t list_number) {
  ConcurrentDngHost host;
  ParsedNegative parsed;
  parseNegative(host, path, parsed);
  if (list_number == 1) return readPixels(*parsed.negative->Stage1Image());
  if (list_number == 2) parsed.negative->OpcodeList2().Clear();
  parsed.negative->BuildStage2Image(host);
  if (list_number == 2) return readPixels(*parsed.negative->Stage2Image());
  AutoPtr<dng_image> captured;
  if (!dng_opcode_gpu_capture_pre_opcode3(host, *parsed.negative, captured))
    ThrowProgramError("capture_pre_opcode3 failed");
  return readPixels(*captured);
}

// Inclusive integer range a poke value may take for an integer pixel type (a value that
// the image copy would truncate makes the sample "changed" without any opcode effect).
void pokeValueRange(uint32_t pixel_type, int64_t &low, int64_t &high) {
  switch (pixel_type) {
    case ttByte: low = 0; high = 0xFF; return;
    case ttSByte: low = -0x80; high = 0x7F; return;
    case ttShort: low = 0; high = 0xFFFF; return;
    case ttSShort: low = -0x8000; high = 0x7FFF; return;
    case ttLong: low = 0; high = 0xFFFFFFFFll; return;
    case ttSLong: low = -0x80000000ll; high = 0x7FFFFFFFll; return;
    default:
      std::fprintf(stderr, "poke: unsupported pixel type %u\n", pixel_type);
      std::exit(2);
  }
}

bool pokeValueFits(uint32_t pixel_type, int64_t value) {
  int64_t low, high;
  pokeValueRange(pixel_type, low, high);
  return value >= low && value <= high;
}

std::string pokeRangeText(uint32_t pixel_type) {
  if (pixel_type == ttFloat) return "a finite float";
  int64_t low, high;
  pokeValueRange(pixel_type, low, high);
  return std::to_string(low) + ".." + std::to_string(high);
}

// Poke file: `x y plane value` per line (absolute image coordinates; the value
// is a decimal float for a ttFloat pre-image).
size_t applyPoke(const std::string &path, Pixels &pixels) {
  std::ifstream stream(path);
  if (!stream) {
    std::fprintf(stderr, "cannot read poke file %s\n", path.c_str());
    std::exit(2);
  }
  size_t count = 0;
  std::string line;
  while (std::getline(stream, line)) {
    if (line.empty() || line[0] == '#') continue;
    long x, y, plane, value = 0;
    float float_value = 0.0f;
    const bool is_float = pixels.pixel_type == ttFloat;
    const int fields = is_float ? std::sscanf(line.c_str(), "%ld %ld %ld %f", &x, &y, &plane, &float_value)
                                : std::sscanf(line.c_str(), "%ld %ld %ld %ld", &x, &y, &plane, &value);
    if (fields != 4) {
      std::fprintf(stderr, "poke %s: bad line '%s' (expected: x y plane value)\n", path.c_str(), line.c_str());
      std::exit(2);
    }
    if (x < pixels.bounds.l || x >= pixels.bounds.r || y < pixels.bounds.t || y >= pixels.bounds.b ||
        plane < 0 || plane >= static_cast<long>(pixels.planes)) {
      std::fprintf(stderr, "poke %s: '%s' outside bounds %s planes=%u\n", path.c_str(), line.c_str(),
                   boundsText(pixels.bounds).c_str(), pixels.planes);
      std::exit(2);
    }
    if (is_float ? !std::isfinite(float_value) : !pokeValueFits(pixels.pixel_type, value)) {
      std::fprintf(stderr, "poke %s: '%s' value out of range for pixel_type=%u (expected %s, got %s)\n",
                   path.c_str(), line.c_str(), pixels.pixel_type, pokeRangeText(pixels.pixel_type).c_str(),
                   (is_float ? std::to_string(float_value) : std::to_string(value)).c_str());
      std::exit(2);
    }
    const size_t index =
        (static_cast<size_t>(y - pixels.bounds.t) * pixels.bounds.W() + (x - pixels.bounds.l)) * pixels.planes + plane;
    if (is_float)
      std::memcpy(&pixels.values[index], &float_value, sizeof(float));
    else
      pixels.values[index] = static_cast<uint32_t>(value);
    ++count;
  }
  return count;
}

// Builds a host image of `pixel_type` from the pre-image samples (values copied as-is).
void imageFrom(dng_host &host, const Pixels &pixels, uint32_t pixel_type, AutoPtr<dng_image> &image) {
  image.Reset(host.Make_dng_image(pixels.bounds, pixels.planes, pixel_type));
  const uint32_t sample_bytes = bytesPerSample(pixel_type);
  std::vector<uint8_t> data(pixels.values.size() * sample_bytes);
  for (size_t i = 0; i < pixels.values.size(); ++i)
    std::memcpy(data.data() + i * sample_bytes, &pixels.values[i], sample_bytes);  // little-endian host
  dng_pixel_buffer buffer = interleavedBuffer(pixels.bounds, pixels.planes, pixel_type, data.data());
  image->Put(buffer);
}

std::string opcodeLabel(const dng_opcode_list &list, uint32_t index) {
  if (index >= list.Count()) return "result_read";
  return "opcode" + std::to_string(index) + "_" + dng_opcode_gpu_name(list.Entry(index).OpcodeID());
}

SideResult runSdk(const std::string &path, uint32_t list_number, uint32_t thread_count, const Pixels &pre) {
  SideResult result;
  ConcurrentDngHost host(thread_count);
  ParsedNegative parsed;
  parseNegative(host, path, parsed);
  AutoPtr<dng_image> image;
  imageFrom(host, pre, pre.pixel_type, image);
  // Same loop as dng_opcode_list::Apply, kept here so a failure names its opcode and so the
  // Stage-2 GPU hook inside dng_opcode_list::Apply (list 2) is bypassed: the SDK CPU result
  // is the reference.
  dng_opcode_list &list = listFor(*parsed.negative, list_number);
  uint32_t index = 0;
  try {
    for (; index < list.Count(); ++index) {
      dng_opcode &opcode = list.Entry(index);
      if (opcode.AboutToApply(host, *parsed.negative)) opcode.Apply(host, *parsed.negative, image);
    }
    result.pixels = readPixels(*image);
    result.ok = true;
  } catch (const dng_exception &error) {
    result.error = errorText(error) + "@" + opcodeLabel(list, index);
  }
  return result;
}

// True when the GPU run of `list` on the widened input fails (false return or exception).
bool gpuRunFails(dng_host &host, dng_negative &negative, const dng_opcode_list &list,
                 const dng_image &input) {
  AutoPtr<dng_image> output;
  DngOpcodeGpuRunStats ignored;
  try {
    return !dng_opcode_gpu_run_list_on_image(host, negative, list, input, output, &ignored);
  } catch (const dng_exception &) {
    return true;
  }
}

// The library reports a failing step only on stderr, so the first failing opcode is found
// again by running the list prefixes (spooled bytes cut after opcode k) on fresh parses:
// the first prefix that fails ends in the failing opcode. Failure path only.
std::string failingGpuOpcodeLabel(const std::string &path, uint32_t list_number, const dng_image &input) {
  ConcurrentDngHost host;
  ParsedNegative parsed;
  parseNegative(host, path, parsed);
  const dng_opcode_list &full = listFor(*parsed.negative, list_number);
  AutoPtr<dng_memory_block> spool;
  try {
    spool.Reset(full.Spool(host));
  } catch (const dng_exception &) {
    return "opcode_unknown";
  }
  if (!spool.Get()) return "opcode_unknown";
  const uint8_t *bytes = spool->Buffer_uint8();
  const uint32_t size = spool->LogicalSize();
  std::vector<uint32_t> ends;  // byte offset after each opcode's entry
  {
    dng_stream walker(bytes, size);
    walker.SetBigEndian();
    const uint32_t count = walker.Get_uint32();
    for (uint32_t i = 0; i < count; ++i) {
      AutoPtr<dng_opcode> opcode(host.Make_dng_opcode(walker.Get_uint32(), walker));
      ends.push_back(static_cast<uint32_t>(walker.Position()));
    }
  }
  for (uint32_t k = 0; k < ends.size(); ++k) {
    std::vector<uint8_t> prefix(bytes, bytes + ends[k]);
    const uint32_t prefix_count = k + 1;
    for (int byte = 0; byte < 4; ++byte) prefix[byte] = static_cast<uint8_t>(prefix_count >> (8 * (3 - byte)));
    dng_stream stream(prefix.data(), static_cast<uint32_t>(prefix.size()));
    stream.SetBigEndian();
    dng_opcode_list prefix_list(list_number);
    prefix_list.Parse(host, stream, static_cast<uint32_t>(prefix.size()), 0);
    ParsedNegative fresh;
    parseNegative(host, path, fresh);
    if (gpuRunFails(host, *fresh.negative, prefix_list, input)) return opcodeLabel(prefix_list, k);
  }
  return "opcode_unknown";
}

SideResult runGpu(const std::string &path, uint32_t list_number, const Pixels &pre, DngOpcodeGpuRunStats &stats) {
  SideResult result;
  ConcurrentDngHost host;
  ParsedNegative parsed;  // a second parse: opcode objects keep state after Apply
  parseNegative(host, path, parsed);
  // The harness upload (dng_opcode_gpu_upload) widens 8-bit and refuses other pixel types.
  AutoPtr<dng_image> input;
  imageFrom(host, pre, pre.pixel_type, input);  // the pre-image (poked, list 2/3) in its own type
  AutoPtr<dng_image> output;
  try {
    if (!dng_opcode_gpu_run_list_on_image(host, *parsed.negative, listFor(*parsed.negative, list_number),
                                          *input, output, &stats)) {
      result.error = "gpu_run_failed@" + failingGpuOpcodeLabel(path, list_number, *input);
      return result;
    }
    result.pixels = readPixels(*output);
    result.ok = true;
  } catch (const dng_exception &error) {
    result.error = errorText(error) + "@" + failingGpuOpcodeLabel(path, list_number, *input);
  }
  return result;
}

struct Comparison {
  uint64_t changed = 0;
  uint64_t differ = 0;
  // Differing float32 samples that match an INVARIANTS "Metal float32 linearization" case:
  // SDK subnormal -> GPU +-0, SDK NaN -> GPU canonical NaN. differ - these = unexplained.
  uint64_t subnormal_flushed = 0;
  uint64_t nan_canonical = 0;
  std::string first = "-";
  std::string first_unexplained_bits = "-";  // float32 only: "sdk/gpu" hex of the first unexplained sample
};

constexpr uint32_t kFloatExponentMask = 0x7f800000u;
constexpr uint32_t kFloatMantissaMask = 0x007fffffu;
constexpr uint32_t kFloatCanonicalNan = 0x7fc00000u;

Comparison compare(const Pixels &pre, const SideResult &sdk, const SideResult &gpu) {
  Comparison comparison;
  const Pixels &reference = sdk.pixels;
  if (reference.bounds == pre.bounds && reference.planes == pre.planes) {
    for (size_t i = 0; i < reference.values.size(); ++i)
      if (reference.values[i] != pre.values[i]) ++comparison.changed;
  } else {
    comparison.changed = reference.values.size();  // bounds or planes changed
  }
  if (reference.bounds != gpu.pixels.bounds || reference.planes != gpu.pixels.planes) {
    comparison.differ = std::max<uint64_t>(1, std::max(reference.values.size(), gpu.pixels.values.size()));
    return comparison;
  }
  const uint32_t width = static_cast<uint32_t>(reference.bounds.W());
  for (size_t i = 0; i < reference.values.size(); ++i) {
    if (reference.values[i] == gpu.pixels.values[i]) continue;
    if (reference.pixel_type == ttFloat) {
      const uint32_t want = reference.values[i], got = gpu.pixels.values[i];
      const bool want_subnormal = (want & kFloatExponentMask) == 0 && (want & kFloatMantissaMask) != 0;
      const bool want_nan = (want & kFloatExponentMask) == kFloatExponentMask && (want & kFloatMantissaMask) != 0;
      const bool flushed = want_subnormal && (got & ~0x80000000u) == 0;
      const bool canonical = want_nan && got == kFloatCanonicalNan;
      if (flushed) ++comparison.subnormal_flushed;
      if (canonical) ++comparison.nan_canonical;
      if (!flushed && !canonical && comparison.first_unexplained_bits == "-") {
        char bits[24];
        std::snprintf(bits, sizeof(bits), "%08x/%08x", want, got);
        comparison.first_unexplained_bits = bits;
      }
    }
    if (comparison.differ++ == 0) {
      const size_t pixel = i / reference.planes;
      char text[64];
      std::snprintf(text, sizeof(text), "%zu,%zu,%zu", pixel % width, pixel / width, i % reference.planes);
      comparison.first = text;
    }
  }
  return comparison;
}

// Bit-for-bit equality of two SDK runs (outcome, error text, bounds, raw sample bits).
bool sameResult(const SideResult &a, const SideResult &b) {
  return a.ok == b.ok && a.error == b.error &&
         (!a.ok || (a.pixels.bounds == b.pixels.bounds && a.pixels.planes == b.pixels.planes &&
                    a.pixels.values == b.pixels.values));
}

struct Totals {
  int samples = 0;
  int parsed = 0;
  int errors = 0;
  int differ0 = 0;
  uint64_t d2h_total = 0;
  int blind = 0;
};

std::string errorOrNone(const SideResult &side) { return side.ok ? "none" : side.error; }

void runSample(const Sample &sample, bool thread_check, Totals &totals) {
  ++totals.samples;
  const char *name = sample.file.c_str();
  if (sample.expect == "skipped") {
    std::printf("%s list=%u expect=skipped skipped\n", name, sample.list);
    ++totals.parsed;
    return;
  }
  if (sample.list < kFirstSupportedList || sample.list > kLastSupportedList) {
    std::printf("%s list=%u error=unsupported_list\n", name, sample.list);
    ++totals.errors;
    return;
  }
  Pixels pre;
  size_t poked = 0;
  SideResult sdk;
  SideResult gpu;
  DngOpcodeGpuRunStats stats;
  try {
    pre = preImagePixels(sample.file, sample.list);
    if (!sample.poke.empty()) poked = applyPoke(sample.poke, pre);
    ++totals.parsed;
    sdk = runSdk(sample.file, sample.list, 0, pre);
    gpu = runGpu(sample.file, sample.list, pre, stats);
  } catch (const dng_exception &error) {
    std::printf("%s list=%u error=parse_%s\n", name, sample.list, errorText(error).c_str());
    ++totals.errors;
    return;
  }
  totals.d2h_total += stats.device_to_host_copies;

  std::string thread_equal;
  if (thread_check) {
    const SideResult repeat = runSdk(sample.file, sample.list, 0, pre);
    const SideResult single = runSdk(sample.file, sample.list, 1, pre);
    thread_equal = std::string(" sdk_repeat_equal=") + (sameResult(repeat, sdk) ? "yes" : "no") +
                   " thread_equal=" + (sameResult(single, sdk) ? "yes" : "no");
  }

  const bool expect_error = sample.expect == "expected_error";
  std::printf("%s list=%u %ux%u planes=%u pixel_type=%u expect=%s", name, sample.list,
              static_cast<unsigned>(pre.bounds.W()), static_cast<unsigned>(pre.bounds.H()), pre.planes,
              pre.pixel_type, sample.expect.c_str());
  if (sdk.ok && gpu.ok) {
    const Comparison comparison = compare(pre, sdk, gpu);
    std::printf(" bounds_ref=%s bounds_gpu=%s pre=%s sdk=%s gpu=%s changed=%llu differ=%llu first=%s d2h=%llu",
                boundsText(sdk.pixels.bounds).c_str(), boundsText(gpu.pixels.bounds).c_str(),
                hex16(hashPixels(pre, pre.pixel_type)).c_str(),
                hex16(hashPixels(sdk.pixels, sdk.pixels.pixel_type)).c_str(),
                hex16(hashPixels(gpu.pixels, sdk.pixels.pixel_type)).c_str(),
                static_cast<unsigned long long>(comparison.changed),
                static_cast<unsigned long long>(comparison.differ), comparison.first.c_str(),
                static_cast<unsigned long long>(stats.device_to_host_copies));
    if (poked) std::printf(" poked=%zu", poked);
    const bool bounds_equal = sdk.pixels.bounds == gpu.pixels.bounds;
    const bool pass = !expect_error && comparison.differ == 0 && bounds_equal;
    if (expect_error) {
      ++totals.errors;
    } else if (pass) {
      ++totals.differ0;
      if (comparison.changed == 0) ++totals.blind;
    } else {
      ++totals.errors;
    }
  } else {
    std::printf(" pre=%s", hex16(hashPixels(pre, pre.pixel_type)).c_str());
    if (sdk.ok)
      std::printf(" bounds_ref=%s sdk=%s", boundsText(sdk.pixels.bounds).c_str(),
                  hex16(hashPixels(sdk.pixels, sdk.pixels.pixel_type)).c_str());
    if (gpu.ok)
      std::printf(" bounds_gpu=%s gpu=%s", boundsText(gpu.pixels.bounds).c_str(),
                  hex16(hashPixels(gpu.pixels, sdk.ok ? sdk.pixels.pixel_type : gpu.pixels.pixel_type)).c_str());
    std::printf(" d2h=%llu", static_cast<unsigned long long>(stats.device_to_host_copies));
    const bool same_error = !sdk.ok && !gpu.ok && sdk.error == gpu.error;
    if (!(expect_error && same_error)) ++totals.errors;
  }
  std::printf(" err_sdk=%s err_gpu=%s%s\n", errorOrNone(sdk).c_str(), errorOrNone(gpu).c_str(),
              thread_equal.c_str());
}

int runMode(int argc, char **argv) {
  bool thread_check = false;
  int first_input = 2;
  if (argc > 2 && std::strcmp(argv[2], "--thread-check") == 0) {
    thread_check = true;
    first_input = 3;
  }
  const std::vector<Sample> samples = loadSamples(argc, argv, first_input);
  if (samples.empty()) {
    std::fprintf(stderr, "run: no samples given\n");
    return 2;
  }
  Totals totals;
  for (const Sample &sample : samples) {
    runSample(sample, thread_check, totals);
    std::fflush(stdout);
  }
  std::printf("SUMMARY samples=%d parsed=%d errors=%d differ0=%d d2h_total=%llu blind=%d\n", totals.samples,
              totals.parsed, totals.errors, totals.differ0, static_cast<unsigned long long>(totals.d2h_total),
              totals.blind);
  std::fflush(stdout);
  return totals.errors == 0 && totals.blind == 0 ? 0 : 1;
}

// ------------------------------------------------------------------ stage2 --

// SDK Stage 2: OpcodeList1, linearization, active-area crop, OpcodeList2.
SideResult stage2Sdk(const std::string &path) {
  SideResult result;
  ConcurrentDngHost host;
  ParsedNegative parsed;
  try {
    parseNegative(host, path, parsed);
    parsed.negative->BuildStage2Image(host);
    result.pixels = readPixels(*parsed.negative->Stage2Image());
    result.ok = true;
  } catch (const dng_exception &error) {
    result.error = errorText(error);
  }
  return result;
}

SideResult stage2Gpu(const std::string &path, DngStage2DeviceBuildInfo &info) {
  SideResult result;
  ConcurrentDngHost host;
  ParsedNegative parsed;
  try {
    parseNegative(host, path, parsed);
    AutoPtr<dng_image> output;
    if (!dng_stage2_device_build(host, *parsed.negative, output, &info)) {
      result.error = "gpu_stage2_failed";
      return result;
    }
    result.pixels = readPixels(*output);
    result.ok = true;
  } catch (const dng_exception &error) {
    result.error = errorText(error);
  }
  return result;
}

void stage2Sample(const Sample &sample, Totals &totals) {
  ++totals.samples;
  const std::string &expect = sample.expect_stage2.empty() ? sample.expect : sample.expect_stage2;
  const char *name = sample.file.c_str();
  if (expect == "skipped") {
    std::printf("%s stage2 expect=skipped skipped\n", name);
    ++totals.parsed;
    return;
  }
  if (!sample.poke.empty()) {
    std::printf("%s stage2 error=poke_unsupported\n", name);
    ++totals.errors;
    return;
  }
  ++totals.parsed;
  DngStage2DeviceBuildInfo info;
  const SideResult sdk = stage2Sdk(sample.file);
  const SideResult gpu = stage2Gpu(sample.file, info);
  const unsigned long long copies = info.transfers.device_to_host_copies;
  totals.d2h_total += info.transfers.device_to_host_copies;
  std::printf("%s stage2 expect=%s", name, expect.c_str());
  bool pass = false;
  if (sdk.ok && gpu.ok) {
    const Comparison comparison = compare(sdk.pixels, sdk, gpu);
    const bool types_equal = sdk.pixels.pixel_type == gpu.pixels.pixel_type;
    pass = expect != "expected_error" && comparison.differ == 0 && types_equal &&
           sdk.pixels.bounds == gpu.pixels.bounds;
    std::printf(" planes=%u pixel_type_ref=%u pixel_type_gpu=%u bounds_ref=%s bounds_gpu=%s sdk=%s gpu=%s differ=%llu first=%s subnormal_flushed=%llu nan_canonical=%llu unexplained_bits=%s",
                sdk.pixels.planes, sdk.pixels.pixel_type, gpu.pixels.pixel_type,
                boundsText(sdk.pixels.bounds).c_str(), boundsText(gpu.pixels.bounds).c_str(),
                hex16(hashPixels(sdk.pixels, sdk.pixels.pixel_type)).c_str(),
                hex16(hashPixels(gpu.pixels, gpu.pixels.pixel_type)).c_str(),
                static_cast<unsigned long long>(comparison.differ), comparison.first.c_str(),
                static_cast<unsigned long long>(comparison.subnormal_flushed),
                static_cast<unsigned long long>(comparison.nan_canonical),
                comparison.first_unexplained_bits.c_str());
  } else {
    pass = expect == "expected_error" && !sdk.ok && !gpu.ok && sdk.error == gpu.error;
  }
  std::printf(" d2h=%llu d2h_bytes=%llu seed_range=%u seed_source_type=%u seed_element_bytes=%u err_sdk=%s err_gpu=%s\n",
              copies, static_cast<unsigned long long>(info.transfers.device_to_host_bytes),
              info.seed_pixel_range, info.seed_source_pixel_type, info.seed_element_bytes,
              errorOrNone(sdk).c_str(), errorOrNone(gpu).c_str());
  if (pass)
    ++totals.differ0;
  else
    ++totals.errors;
}

int stage2Mode(int argc, char **argv) {
  const std::vector<Sample> samples = loadSamples(argc, argv, 2);
  if (samples.empty()) {
    std::fprintf(stderr, "stage2: no samples given\n");
    return 2;
  }
  Totals totals;
  for (const Sample &sample : samples) {
    stage2Sample(sample, totals);
    std::fflush(stdout);
  }
  std::printf("SUMMARY samples=%d parsed=%d errors=%d differ0=%d d2h_total=%llu\n", totals.samples,
              totals.parsed, totals.errors, totals.differ0, static_cast<unsigned long long>(totals.d2h_total));
  std::fflush(stdout);
  return totals.errors == 0 ? 0 : 1;
}

// Red/green check of compare() on raw bit patterns: each pair must differ in exactly one sample.
int selftestMode() {
  struct Case {
    const char *name;
    uint32_t reference_bits;
    uint32_t other_bits;
    uint64_t expected_differ;
  };
  const Case cases[] = {
      {"float_sign_of_zero", 0x00000000u, 0x80000000u, 1},
      {"float_nan_payload", 0x7fc00000u, 0x7fc00001u, 1},
      {"float_equal_value_same_bits", 0x3f800000u, 0x3f800000u, 0},
      {"long_high_bit", 0x00000001u, 0x80000001u, 1},
  };
  int failures = 0;
  for (const Case &testcase : cases) {
    Pixels pre;
    pre.bounds = dng_rect(1, 1);
    pre.planes = 1;
    pre.pixel_type = ttFloat;
    pre.values = {testcase.reference_bits};
    SideResult sdk;
    sdk.ok = true;
    sdk.pixels = pre;
    SideResult gpu = sdk;
    gpu.pixels.values = {testcase.other_bits};
    const Comparison comparison = compare(pre, sdk, gpu);
    const bool pass = comparison.differ == testcase.expected_differ;
    std::printf("selftest %s differ=%llu expected=%llu %s\n", testcase.name,
                static_cast<unsigned long long>(comparison.differ),
                static_cast<unsigned long long>(testcase.expected_differ), pass ? "ok" : "FAIL");
    if (!pass) ++failures;
  }
  std::printf("SELFTEST failures=%d\n", failures);
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv) {
  // Line-buffered rows: library diagnostics on stderr land between rows, never inside one.
  // MSVC treats _IOLBF as full buffering, so every row and the usage text are also flushed explicitly.
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  // Halide #8497: release the GPU while the driver is alive, not in the runtime's exit destructor
  // (0xC0000409 in the Intel Vulkan driver on Windows, commit a9ed6605 for the DLL test hosts).
  std::atexit(dng_halide_release_device);
  if (argc >= 2 && std::strcmp(argv[1], "selftest") == 0) return selftestMode();
  if (argc >= 3 && std::strcmp(argv[1], "parse") == 0) {
    const int result = parseMode(argv[2], argc >= 4 ? static_cast<uint32_t>(std::atoi(argv[3])) : 1);
    std::fflush(stdout);
    return result;
  }
  if (argc >= 3 && std::strcmp(argv[1], "run") == 0) return runMode(argc, argv);
  if (argc >= 3 && std::strcmp(argv[1], "stage2") == 0) return stage2Mode(argc, argv);
  std::fprintf(stderr,
               "usage: %s parse <dng> [list 1|2|3]\n"
               "       %s run [--thread-check] <manifest.json|dng>...\n"
               "       %s stage2 <manifest.json|dng>...\n"
               "       %s selftest\n",
               argv[0], argv[0], argv[0], argv[0]);
  std::fflush(stderr);
  return 2;
}

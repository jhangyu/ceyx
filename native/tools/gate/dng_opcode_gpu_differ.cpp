// dng_opcode_gpu_differ.cpp -- per-sample "GPU opcode chain output equals Adobe
// DNG SDK output" differ. Opt-in tool: built on demand, never run by CI and not
// a test case (user decision 2026-11-22). Shared by every session that moves an
// opcode list to the GPU; the manifest `list` field selects the list.
//
//   parse <dng>                    SDK parse: print the OpcodeList1 opcodes and
//                                  parameters, the pre-opcode Stage-1 image hash,
//                                  and spool_equal=yes|no (the SDK's
//                                  dng_opcode_list::Spool of the parsed list vs
//                                  the bytes stored in the file).
//   run <manifest.json|dng>...     per sample: SDK side = host.ApplyOpcodeList on
//                                  a clone of the Stage-1 image at its native
//                                  pixel type; GPU side =
//                                  dng_opcode_gpu_run_list_on_image. One line per
//                                  sample and a final SUMMARY line.
//   options: --thread-check        also run the SDK side with one thread and
//                                  report thread_equal=yes|no per sample.
//
// Image hash: FNV-1a 64 over the samples in row-major, pixel-interleaved order,
// each sample as little-endian bytes of the image's native pixel type
// (ttByte 1, ttShort 2, ttLong / ttFloat 4 bytes).
//
// Manifest: a JSON array of objects (or {"samples": [...]}); read per object:
// `file` (relative to the manifest), `list` (1 = OpcodeList1, default 1),
// `expect` or `expected` ("ok" | "expected_error" | "skipped"). Other fields are ignored.
//
// Build: cmake --build native/build --target dng_opcode_gpu_differ
// Run:   ./native/build/dng_opcode_gpu_differ run <manifest.json>
//        exit 0 = SUMMARY errors=0 differ0=<ok rows> blind=0, else 1.
#include <algorithm>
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
#include "dng_opcode_gpu.h"
#include "dng_opcode_gpu_harness.h"

namespace {

constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;  // FNV-1a 64 standard offset basis
constexpr uint64_t kFnvPrime = 0x100000001b3ull;
constexpr size_t kMaxParameterBytesPrinted = 64;
constexpr uint32_t kFirstSupportedList = 1;
constexpr uint32_t kLastSupportedList = 1;

struct Sample {
  std::string file;
  uint32_t list = 1;
  std::string expect = "ok";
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
      samples.push_back(Sample{argument, 1, "ok"});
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
    case ttByte: return 1;
    case ttShort: return 2;
    case ttLong:
    case ttFloat: return 4;
    default:
      std::fprintf(stderr, "unsupported pixel type %u\n", pixel_type);
      std::exit(2);
  }
}

Pixels readPixels(const dng_image &image) {
  Pixels pixels;
  pixels.bounds = image.Bounds();
  pixels.planes = image.Planes();
  pixels.pixel_type = image.PixelType();
  const uint32_t sample_bytes = bytesPerSample(pixels.pixel_type);
  const size_t count = static_cast<size_t>(pixels.bounds.W()) * pixels.bounds.H() * pixels.planes;
  std::vector<uint8_t> raw(count * sample_bytes);
  dng_pixel_buffer buffer;
  buffer.fArea = pixels.bounds;
  buffer.fPlane = 0;
  buffer.fPlanes = pixels.planes;
  buffer.fPixelType = pixels.pixel_type;
  buffer.fPixelSize = sample_bytes;
  buffer.fData = raw.data();
  buffer.fRowStep = static_cast<int32>(pixels.bounds.W() * pixels.planes);
  buffer.fColStep = static_cast<int32>(pixels.planes);
  buffer.fPlaneStep = 1;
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
  uint32_t opcode_list1_count = 0;
  uint64_t opcode_list1_offset = 0;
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
  parsed.opcode_list1_count = mainIfd.fOpcodeList1Count;
  parsed.opcode_list1_offset = mainIfd.fOpcodeList1Offset;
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

bool spoolEqualsFile(dng_host &host, ParsedNegative &parsed) {
  const dng_opcode_list &list = parsed.negative->OpcodeList1();
  if (list.IsEmpty()) return parsed.opcode_list1_count == 0;
  AutoPtr<dng_memory_block> spool;
  try {
    spool.Reset(list.Spool(host));
  } catch (const dng_exception &) {
    return false;
  }
  if (!spool.Get() || spool->LogicalSize() != parsed.opcode_list1_count) return false;
  std::vector<uint8_t> stored(parsed.opcode_list1_count);
  parsed.stream->SetReadPosition(parsed.opcode_list1_offset);
  parsed.stream->Get(stored.data(), parsed.opcode_list1_count);
  return std::memcmp(stored.data(), spool->Buffer(), stored.size()) == 0;
}

int parseMode(const std::string &path) {
  ConcurrentDngHost host;
  ParsedNegative parsed;
  try {
    parseNegative(host, path, parsed);
  } catch (const dng_exception &error) {
    std::printf("parse %s err=%s\n", path.c_str(), errorText(error).c_str());
    return 1;
  }
  const dng_opcode_list &list = parsed.negative->OpcodeList1();
  const Pixels pre = readPixels(*parsed.negative->Stage1Image());
  std::printf("parse %s opcodes=%u %ux%u planes=%u pixel_type=%u pre=%s\n", path.c_str(),
              list.Count(), static_cast<unsigned>(pre.bounds.W()), static_cast<unsigned>(pre.bounds.H()),
              pre.planes, pre.pixel_type, hex16(hashPixels(pre, pre.pixel_type)).c_str());
  for (uint32_t i = 0; i < list.Count(); ++i) {
    const dng_opcode &opcode = list.Entry(i);
    std::printf("  opcode %u id=%u name=%s version=0x%08x flags=0x%x %s%s\n", i, opcode.OpcodeID(),
                dng_opcode_gpu_name(opcode.OpcodeID()), opcode.MinVersion(), opcode.Flags(),
                parametersHex(host, opcode).c_str(), decodedParameters(host, opcode).c_str());
  }
  std::printf("spool_equal=%s\n", spoolEqualsFile(host, parsed) ? "yes" : "no");
  return 0;
}

// --------------------------------------------------------------------- run --

struct SideResult {
  bool ok = false;
  std::string error;  // empty when ok
  Pixels pixels;
};

// ponytail: only the Stage-1 list is wired; OpcodeList2/3 sessions add a case here
// (the Stage-2 / Stage-3 input image) and raise kLastSupportedList.
dng_opcode_list &listFor(dng_negative &negative, uint32_t list_number) {
  switch (list_number) {
    case 1: return negative.OpcodeList1();
    default:
      std::fprintf(stderr, "list %u not supported\n", list_number);
      std::exit(2);
  }
}

const dng_image &inputImageFor(dng_negative &negative, uint32_t list_number) {
  if (list_number == 1) return *negative.Stage1Image();
  std::fprintf(stderr, "list %u not supported\n", list_number);
  std::exit(2);
}

SideResult runSdk(const std::string &path, uint32_t list_number, uint32_t thread_count) {
  SideResult result;
  ConcurrentDngHost host(thread_count);
  ParsedNegative parsed;
  parseNegative(host, path, parsed);
  AutoPtr<dng_image> image(inputImageFor(*parsed.negative, list_number).Clone());
  try {
    host.ApplyOpcodeList(listFor(*parsed.negative, list_number), *parsed.negative, image);
    result.pixels = readPixels(*image);
    result.ok = true;
  } catch (const dng_exception &error) {
    result.error = errorText(error);
  }
  return result;
}

// The GPU upload takes ttShort only; an 8-bit image is widened value-for-value.
void widenedCopy(dng_host &host, const dng_image &source, AutoPtr<dng_image> &widened) {
  if (source.PixelType() == ttShort) {
    widened.Reset(source.Clone());
    return;
  }
  const Pixels pixels = readPixels(source);
  widened.Reset(host.Make_dng_image(pixels.bounds, pixels.planes, ttShort));
  std::vector<uint16_t> data(pixels.values.begin(), pixels.values.end());
  dng_pixel_buffer buffer;
  buffer.fArea = pixels.bounds;
  buffer.fPlane = 0;
  buffer.fPlanes = pixels.planes;
  buffer.fPixelType = ttShort;
  buffer.fPixelSize = sizeof(uint16_t);
  buffer.fData = data.data();
  buffer.fRowStep = static_cast<int32>(pixels.bounds.W() * pixels.planes);
  buffer.fColStep = static_cast<int32>(pixels.planes);
  buffer.fPlaneStep = 1;
  widened->Put(buffer);
}

SideResult runGpu(const std::string &path, uint32_t list_number, DngOpcodeGpuRunStats &stats) {
  SideResult result;
  ConcurrentDngHost host;
  ParsedNegative parsed;  // a second parse: opcode objects keep state after Apply
  parseNegative(host, path, parsed);
  AutoPtr<dng_image> input;
  AutoPtr<dng_image> output;
  try {
    widenedCopy(host, inputImageFor(*parsed.negative, list_number), input);
    if (!dng_opcode_gpu_run_list_on_image(host, *parsed.negative, listFor(*parsed.negative, list_number),
                                          *input, output, &stats)) {
      result.error = "gpu_run_failed";
      return result;
    }
    result.pixels = readPixels(*output);
    result.ok = true;
  } catch (const dng_exception &error) {
    result.error = errorText(error);
  }
  return result;
}

struct Comparison {
  uint64_t changed = 0;
  uint64_t differ = 0;
  std::string first = "-";
};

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
    if (comparison.differ++ == 0) {
      const size_t pixel = i / reference.planes;
      char text[64];
      std::snprintf(text, sizeof(text), "%zu,%zu,%zu", pixel % width, pixel / width, i % reference.planes);
      comparison.first = text;
    }
  }
  return comparison;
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
  SideResult sdk;
  SideResult gpu;
  DngOpcodeGpuRunStats stats;
  try {
    {
      ConcurrentDngHost host;
      ParsedNegative parsed;
      parseNegative(host, sample.file, parsed);
      pre = readPixels(inputImageFor(*parsed.negative, sample.list));
    }
    ++totals.parsed;
    sdk = runSdk(sample.file, sample.list, 0);
    gpu = runGpu(sample.file, sample.list, stats);
  } catch (const dng_exception &error) {
    std::printf("%s list=%u error=parse_%s\n", name, sample.list, errorText(error).c_str());
    ++totals.errors;
    return;
  }
  totals.d2h_total += stats.device_to_host_copies;

  std::string thread_equal;
  if (thread_check) {
    const SideResult single = runSdk(sample.file, sample.list, 1);
    const bool equal = single.ok == sdk.ok && single.error == sdk.error &&
                       (!sdk.ok || (single.pixels.bounds == sdk.pixels.bounds &&
                                    single.pixels.values == sdk.pixels.values));
    thread_equal = std::string(" thread_equal=") + (equal ? "yes" : "no");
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
  for (const Sample &sample : samples) runSample(sample, thread_check, totals);
  std::printf("SUMMARY samples=%d parsed=%d errors=%d differ0=%d d2h_total=%llu blind=%d\n", totals.samples,
              totals.parsed, totals.errors, totals.differ0, static_cast<unsigned long long>(totals.d2h_total),
              totals.blind);
  return totals.errors == 0 && totals.blind == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv) {
  // Line-buffered rows: library diagnostics on stderr land between rows, never inside one.
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  if (argc >= 3 && std::strcmp(argv[1], "parse") == 0) return parseMode(argv[2]);
  if (argc >= 3 && std::strcmp(argv[1], "run") == 0) return runMode(argc, argv);
  std::fprintf(stderr,
               "usage: %s parse <dng>\n"
               "       %s run [--thread-check] <manifest.json|dng>...\n",
               argv[0], argv[0]);
  return 2;
}

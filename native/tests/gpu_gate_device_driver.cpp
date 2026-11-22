// gpu_gate_device_driver.cpp - on-device child for the transfer-bytes and
// idle-memory gates of native/tests/run_gpu_gates.py, for hosts that have no
// Python (Android). android_device_gates.py runs it over adb and hands its
// WORKER_JSON line to the judging code of run_gpu_gates.py, so the judging
// rules live in one place. Android has no forced-discrete mode (user ruling
// R14 2026-10-24), so the bit-exact gate, which compares the two modes, has
// no on-device child.
//
// Usage:
//   gpu_gate_device_driver memory <repeats> <tolerance MiB> <file>...
//       Device memory in use once the GPU device exists, before the first
//       decode, after <repeats> passes
//       over the files, and after ceyx_native_idle_shrink(0) once the reading
//       is within floor + tolerance or 5 s have passed (see idle_reading). Device memory in
//       use = this process's GPU memory total from Android GPU memory
//       accounting (see DeviceMemoryInUse).
//       JSON: floor_bytes, after_decode_bytes, shrink_released_bytes,
//       after_idle_bytes, after_idle_reading (which rule ended the wait),
//       files; or {"unavailable": reason}.
//   gpu_gate_device_driver transfer <file>...
//       Per file, rgba8 then yuv420: one probe and one pool slot, one warm-up
//       decode (not counted), counter reset, one counted decode, then
//       ceyx_debug_gpu_transfer_counters.
//       JSON: {"files": {path: {"rc": rc, "px": width*height,
//       "bytes": [host_to_device, device_to_host, device_to_device, cpu_copy],
//       "yuv420": {"rc", "px", "yuv_bytes", "bytes"}}}}
// Every decode writes a pool slot (ceyx_pool_aligned_alloc), as the host worker does.
// Each step prints its own "[CHECK TIME] GpuGates worker <mode> <step>" line
// (see step_done); run_tests.py judges each one.
// Exit 0 when the JSON line was printed; decode failures are reported in it.

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ceyx_decode_into.h"
#include "dng_ffi_api.h"
#include "gpu_capability.h"
#include "gpu_transfer_counters.h"
#include "raw_ffi_api.h"
#include "test_report.h"

namespace {

// Every step is its own timed check: one "[CHECK TIME] GpuGates worker <mode>
// <step>" line (test_report.h), timed from the end of the previous step, the
// first one ("gpu init") from process start. The lines cover the whole run, so
// the host times only what is left (adb, process spawn and exit) as its own unit.
void step_done(const std::string &mode, const std::string &step) {
  test_report::reportDuration("GpuGates", ("worker " + mode + " " + step).c_str());
}

std::string base_name(const char *path) {
  const std::string text = path;
  return text.substr(text.rfind('/') + 1);
}

std::string json_string(const std::string &text) {
  std::string quoted = "\"";
  for (char character : text) {
    if (character == '"' || character == '\\') quoted += '\\';
    quoted += character;
  }
  return quoted + "\"";
}

// rc of the rgba8 output size probe (a non-positive size reads as -1);
// `pixels` = width * height of the output.
int32_t probe_rgba8(const char *path, uint64_t *pixels) {
  int32_t width = 0;
  int32_t height = 0;
  const int32_t rc = ceyx_probe_output_size(path, 0, &width, &height);
  if (rc != 0 || width <= 0 || height <= 0) return rc != 0 ? rc : -1;
  *pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  return 0;
}

// rgba8 decode into the pool slot `slot` of `size` bytes. Returns the decode rc.
int32_t decode_rgba8(const char *path, uint8_t *slot, size_t size) {
  DngResult *result = ceyx_decode_into_buffer(path, 0, slot, size);
  const int32_t rc = result != nullptr ? result->error_code : -1;
  dng_free_result(result);
  return rc;
}

// Decodes into a pool slot (the production destination, as the host worker of
// run_gpu_gates.py does). Returns the decode rc.
int32_t decode_file(const char *path) {
  uint64_t pixels = 0;
  const int32_t rc = probe_rgba8(path, &pixels);
  if (rc != 0) return rc;
  const size_t size = static_cast<size_t>(pixels) * 4;
  uint8_t *slot = static_cast<uint8_t *>(ceyx_pool_aligned_alloc(size));
  if (slot == nullptr) return -1;
  const int32_t decode_rc = decode_rgba8(path, slot, size);
  ceyx_pool_aligned_free(slot);
  return decode_rc;
}

// Android GPU memory accounting: the kernel's per-process GPU memory total
// (gpu_mem_total tracepoint), as listed by `dumpsys gpu --gpumem`. A process
// that holds no GPU memory is not listed, which reads as 0.
// VK_EXT_memory_budget is not used: the Mali driver on the target phone does
// not expose it.
class DeviceMemoryInUse {
 public:
  DeviceMemoryInUse() {
    if (read_all().find("Memory snapshot for GPU") == std::string::npos) {
      unavailable_ = "dumpsys gpu --gpumem printed no GPU memory snapshot";
    }
  }

  const char *unavailable() const { return unavailable_; }

  uint64_t bytes() const {
    const std::string text = read_all();
    const std::string key = "Proc " + std::to_string(getpid()) + " total: ";
    const size_t at = text.find(key);
    return at == std::string::npos ? 0 : std::strtoull(text.c_str() + at + key.size(), nullptr, 10);
  }

 private:
  static std::string read_all() {
    std::string text;
    FILE *pipe = popen("dumpsys gpu --gpumem", "r");
    if (pipe == nullptr) return text;
    char chunk[4096];
    size_t got = 0;
    while ((got = std::fread(chunk, 1, sizeof(chunk), pipe)) > 0) text.append(chunk, got);
    pclose(pipe);
    return text;
  }

  const char *unavailable_ = nullptr;
};

// The driver reports freed GPU memory asynchronously (measured on Mali:
// 976 MiB right after the release, 6.8 MiB about 0.85 s later), so the
// reading is re-taken every kIdleReadIntervalMs until it is within
// `within_bytes` (the gate's floor + tolerance), giving up after
// kIdleWaitCapMs with the last reading. The gate passes iff the reading is
// within that bound and the memory only decreases here, so neither exit can
// change the verdict: a reading that never gets within it fails at the cap.
// `rule` names which exit ended the wait.
// Recorded fixed-wait exception: user ruling R11 2026-10-24, TEST_SUITE_90S_CONTRACT.md.
constexpr int kIdleReadIntervalMs = 50;
constexpr int kIdleWaitCapMs = 5000;
uint64_t idle_reading(const DeviceMemoryInUse &query, uint64_t within_bytes, const char **rule) {
  const auto started = std::chrono::steady_clock::now();
  uint64_t current = query.bytes();
  *rule = "first reading within tolerance";
  while (current > within_bytes) {
    if (std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(kIdleWaitCapMs)) {
      *rule = "last reading after 5 s";
      break;
    }
    usleep(kIdleReadIntervalMs * 1000);
    current = query.bytes();
  }
  return current;
}

// rc of the yuv420 output size probe (a non-positive byte count reads as -1);
// `pixels` = width * height of the output, `byte_count` = the yuv420
// destination size.
int32_t probe_yuv420(const char *path, uint64_t *pixels, int64_t *byte_count) {
  int32_t width = 0;
  int32_t height = 0;
  const int32_t rc = ceyx_probe_output_size_format(path, 0, kCeyxOutputFormatYuv420, &width, &height, byte_count);
  if (rc != 0 || *byte_count <= 0) return rc != 0 ? rc : -1;
  *pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  return 0;
}

// yuv420 decode into the pool slot `slot` of `size` bytes. Returns the decode rc.
int32_t decode_yuv420(const char *path, uint8_t *slot, size_t size) {
  DngResult *result = ceyx_decode_into_buffer_format(path, 0, slot, size, kCeyxOutputFormatYuv420, nullptr);
  const int32_t rc = result != nullptr ? result->error_code : -1;
  dng_free_result(result);
  return rc;
}

// One pool slot of `size` bytes for both decodes of a check: a warm-up decode
// (not counted), counter reset, the counted decode (decode(slot) returns the
// rc), then the byte counters into `bytes`. Returns the counted rc; -1 when
// the slot cannot be allocated.
template <typename Decode>
int32_t counted_transfer(size_t size, Decode decode, uint64_t (&bytes)[4]) {
  uint8_t *slot = static_cast<uint8_t *>(ceyx_pool_aligned_alloc(size));
  if (slot == nullptr) return -1;
  decode(slot);
  ceyx_debug_gpu_transfer_counters_reset();
  const int32_t rc = decode(slot);
  uint64_t counts[4] = {};
  ceyx_debug_gpu_transfer_counters(bytes, counts);
  ceyx_pool_aligned_free(slot);
  return rc;
}

std::string counters_json(const uint64_t (&bytes)[4]) {
  return "[" + std::to_string(bytes[0]) + ", " + std::to_string(bytes[1]) + ", " + std::to_string(bytes[2]) +
         ", " + std::to_string(bytes[3]) + "]";
}

// Per file, rgba8 then yuv420: one probe and one pool slot, a warm-up decode
// (not counted), counter reset, the counted decode.
int run_transfer(int file_count, char **files) {
  // GPU device creation is its own step, not part of the first file's decodes.
  uint64_t device_bytes = 0;
  (void)ceyx_debug_gpu_device_allocated_bytes(&device_bytes);
  step_done("transfer", "gpu init");
  std::string json = "{\"files\": {";
  for (int index = 0; index < file_count; ++index) {
    const char *path = files[index];
    uint64_t pixels = 0;
    int32_t rc = probe_rgba8(path, &pixels);
    uint64_t bytes[4] = {};
    if (rc == 0) {
      const size_t size = static_cast<size_t>(pixels) * 4;
      rc = counted_transfer(size, [&](uint8_t *slot) { return decode_rgba8(path, slot, size); }, bytes);
    }
    step_done("transfer", "transfer " + base_name(path) + " rgba8");
    uint64_t yuv_pixels = 0;
    int64_t yuv_bytes = 0;
    int32_t yuv_rc = probe_yuv420(path, &yuv_pixels, &yuv_bytes);
    uint64_t yuv_counters[4] = {};
    if (yuv_rc == 0) {
      const size_t size = static_cast<size_t>(yuv_bytes);
      yuv_rc = counted_transfer(size, [&](uint8_t *slot) { return decode_yuv420(path, slot, size); }, yuv_counters);
    }
    step_done("transfer", "transfer " + base_name(path) + " yuv420");
    json += (index ? ", " : "") + json_string(files[index]) + ": {\"rc\": " + std::to_string(rc) +
            ", \"px\": " + std::to_string(pixels) + ", \"bytes\": " + counters_json(bytes) +
            ", \"yuv420\": {\"rc\": " + std::to_string(yuv_rc) + ", \"px\": " + std::to_string(yuv_pixels) +
            ", \"yuv_bytes\": " + std::to_string(yuv_bytes) + ", \"bytes\": " + counters_json(yuv_counters) + "}}";
  }
  std::printf("WORKER_JSON=%s}}\n", json.c_str());
  return 0;
}

int run_memory(int repeats, double tolerance_mib, int file_count, char **files) {
  DeviceMemoryInUse query;
  if (query.unavailable() != nullptr) {
    step_done("memory", "gpu init");
    std::printf("WORKER_JSON={\"unavailable\": %s, \"files\": {}}\n",
                json_string(query.unavailable()).c_str());
    return 0;
  }
  // The floor is taken once the GPU device exists (the call creates it), as
  // the host worker of run_gpu_gates.py does: the device itself is not a
  // decode residual.
  uint64_t device_bytes = 0;
  (void)ceyx_debug_gpu_device_allocated_bytes(&device_bytes);
  const uint64_t floor_bytes = query.bytes();
  step_done("memory", "gpu init");
  std::vector<int32_t> rcs(static_cast<size_t>(file_count), 0);
  for (int pass = 0; pass < repeats; ++pass) {
    for (int index = 0; index < file_count; ++index) {
      rcs[static_cast<size_t>(index)] = decode_file(files[index]);
      step_done("memory", "decode " + base_name(files[index]));
    }
  }
  const uint64_t after_decode_bytes = query.bytes();
  const int64_t released = ceyx_native_idle_shrink(0);
  const char *after_idle_reading = nullptr;
  const uint64_t after_idle_bytes = idle_reading(
      query, floor_bytes + static_cast<uint64_t>(tolerance_mib * 1048576.0), &after_idle_reading);
  step_done("memory", "idle shrink");
  std::string json = "{\"floor_bytes\": " + std::to_string(floor_bytes) +
                     ", \"after_decode_bytes\": " + std::to_string(after_decode_bytes) +
                     ", \"shrink_released_bytes\": " + std::to_string(released) +
                     ", \"after_idle_bytes\": " + std::to_string(after_idle_bytes) +
                     ", \"after_idle_reading\": " + json_string(after_idle_reading) +
                     ", \"files\": {";
  for (int index = 0; index < file_count; ++index) {
    json += (index ? ", " : "") + json_string(files[index]) + ": {\"rc\": " +
            std::to_string(rcs[static_cast<size_t>(index)]) + "}";
  }
  std::printf("WORKER_JSON=%s}}\n", json.c_str());
  return 0;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr,
                 "usage: %s memory <repeats> <tolerance MiB> <file>... | transfer <file>...\n",
                 argv[0]);
    return 2;
  }
  const std::string mode = argv[1];
  int rc = 2;
  if (mode == "memory" && argc >= 4) {
    rc = run_memory(std::atoi(argv[2]), std::strtod(argv[3], nullptr), argc - 4, argv + 4);
  } else if (mode == "transfer") {
    rc = run_transfer(argc - 2, argv + 2);
  }
  std::fflush(stdout);
  ceyx_native_release_gpu();
  step_done(mode, "release gpu");
  std::fflush(stdout);
  return rc;
}

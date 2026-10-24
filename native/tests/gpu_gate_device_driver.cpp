// gpu_gate_device_driver.cpp - on-device child for the bit-exact, transfer-bytes
// and idle-memory gates of native/tests/run_gpu_gates.py, for hosts that have no
// Python (Android). android_device_gates.py runs it over adb and hands its
// WORKER_JSON line to the judging code of run_gpu_gates.py, so the judging
// rules live in one place.
//
// Usage:
//   gpu_gate_device_driver hash <out_dir> <file>...
//       Decodes each file through the production C ABI and writes the output
//       bytes to <out_dir>/output_<index>.rgba (the runner hashes them on the
//       device). JSON: {"files": {path: {"rc": rc, "output": path_or_null}}}
//   gpu_gate_device_driver memory <repeats> <file>...
//       Device memory in use once the GPU device exists, before the first
//       decode, after <repeats> passes
//       over the files, and after ceyx_native_idle_shrink(0) once the reading
//       has settled. Device memory in
//       use = this process's GPU memory total from Android GPU memory
//       accounting (see DeviceMemoryInUse).
//       JSON: floor_bytes, after_decode_bytes, shrink_released_bytes,
//       after_idle_bytes, files; or {"unavailable": reason}.
//   gpu_gate_device_driver transfer <file>...
//       Per file, rgba8 then yuv420: one warm-up decode (not counted),
//       counter reset, one counted decode, then ceyx_debug_gpu_transfer_counters.
//       JSON: {"files": {path: {"rc": rc, "px": width*height,
//       "bytes": [host_to_device, device_to_host, device_to_device, cpu_copy],
//       "yuv420": {"rc", "px", "yuv_bytes", "bytes"}}}}
// Every decode writes a pool slot (ceyx_pool_aligned_alloc), as the host worker does.
// Exit 0 when the JSON line was printed; decode failures are reported in it.

#include <unistd.h>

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

namespace {

std::string json_string(const std::string &text) {
  std::string quoted = "\"";
  for (char character : text) {
    if (character == '"' || character == '\\') quoted += '\\';
    quoted += character;
  }
  return quoted + "\"";
}

// Decodes into a pool slot (the production destination, as the host worker of
// run_gpu_gates.py does), then copies the slot into `output` on success.
// Returns the decode rc; `pixels` = width * height of the output.
int32_t decode_file(const char *path, std::vector<uint8_t> &output, uint64_t *pixels = nullptr) {
  int32_t width = 0;
  int32_t height = 0;
  int32_t rc = ceyx_probe_output_size(path, 0, &width, &height);
  if (rc != 0 || width <= 0 || height <= 0) return rc != 0 ? rc : -1;
  if (pixels != nullptr) *pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  const size_t size = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  uint8_t *slot = static_cast<uint8_t *>(ceyx_pool_aligned_alloc(size));
  if (slot == nullptr) return -1;
  DngResult *result = ceyx_decode_into_buffer(path, 0, slot, size);
  rc = result != nullptr ? result->error_code : -1;
  dng_free_result(result);
  if (rc == 0) output.assign(slot, slot + size);
  ceyx_pool_aligned_free(slot);
  return rc;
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

int run_hash(const std::string &out_dir, int file_count, char **files) {
  std::string json = "{\"files\": {";
  std::vector<uint8_t> output;
  for (int index = 0; index < file_count; ++index) {
    const int32_t rc = decode_file(files[index], output);
    std::string written = "null";
    if (rc == 0) {
      const std::string path = out_dir + "/output_" + std::to_string(index) + ".rgba";
      FILE *file = std::fopen(path.c_str(), "wb");
      const bool ok = file != nullptr &&
                      std::fwrite(output.data(), 1, output.size(), file) == output.size();
      if (file != nullptr) std::fclose(file);
      if (!ok) {
        std::fprintf(stderr, "write failed %s\n", path.c_str());
        return 1;
      }
      written = json_string(path);
    }
    json += (index ? ", " : "") + json_string(files[index]) + ": {\"rc\": " +
            std::to_string(rc) + ", \"output\": " + written + "}";
  }
  std::printf("WORKER_JSON=%s}}\n", json.c_str());
  return 0;
}

// The driver reports freed GPU memory asynchronously (measured on Mali:
// 844 MiB right after the release, 18.5 MiB two seconds later), so the
// reading is taken once two consecutive reads 250 ms apart agree, giving up
// after 5 s with the last reading.
// Recorded fixed-wait exception: user ruling R11 2026-10-24, TEST_SUITE_90S_CONTRACT.md.
uint64_t settled_bytes(const DeviceMemoryInUse &query) {
  uint64_t previous = query.bytes();
  for (int attempt = 0; attempt < 20; ++attempt) {
    usleep(250 * 1000);
    const uint64_t current = query.bytes();
    if (current == previous) return current;
    previous = current;
  }
  return previous;
}

// yuv420 decode into a pool slot. Returns the decode rc; `pixels` = width *
// height of the output, `byte_count` = the yuv420 destination size.
int32_t decode_file_yuv420(const char *path, uint64_t *pixels, int64_t *byte_count) {
  int32_t width = 0;
  int32_t height = 0;
  int32_t rc = ceyx_probe_output_size_format(path, 0, kCeyxOutputFormatYuv420, &width, &height, byte_count);
  if (rc != 0 || *byte_count <= 0) return rc != 0 ? rc : -1;
  *pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  const size_t size = static_cast<size_t>(*byte_count);
  void *slot = ceyx_pool_aligned_alloc(size);
  if (slot == nullptr) return -1;
  DngResult *result = ceyx_decode_into_buffer_format(path, 0, static_cast<uint8_t *>(slot), size,
                                                     kCeyxOutputFormatYuv420, nullptr);
  rc = result != nullptr ? result->error_code : -1;
  dng_free_result(result);
  ceyx_pool_aligned_free(slot);
  return rc;
}

std::string counters_json(const uint64_t (&bytes)[4]) {
  return "[" + std::to_string(bytes[0]) + ", " + std::to_string(bytes[1]) + ", " + std::to_string(bytes[2]) +
         ", " + std::to_string(bytes[3]) + "]";
}

// Per file, rgba8 then yuv420: one warm-up decode (not counted), counter
// reset, the counted decode.
int run_transfer(int file_count, char **files) {
  std::string json = "{\"files\": {";
  std::vector<uint8_t> output;
  for (int index = 0; index < file_count; ++index) {
    decode_file(files[index], output);
    ceyx_debug_gpu_transfer_counters_reset();
    uint64_t pixels = 0;
    const int32_t rc = decode_file(files[index], output, &pixels);
    uint64_t bytes[4] = {};
    uint64_t counts[4] = {};
    ceyx_debug_gpu_transfer_counters(bytes, counts);
    uint64_t yuv_pixels = 0;
    int64_t yuv_bytes = 0;
    decode_file_yuv420(files[index], &yuv_pixels, &yuv_bytes);
    ceyx_debug_gpu_transfer_counters_reset();
    const int32_t yuv_rc = decode_file_yuv420(files[index], &yuv_pixels, &yuv_bytes);
    uint64_t yuv_counters[4] = {};
    ceyx_debug_gpu_transfer_counters(yuv_counters, counts);
    json += (index ? ", " : "") + json_string(files[index]) + ": {\"rc\": " + std::to_string(rc) +
            ", \"px\": " + std::to_string(pixels) + ", \"bytes\": " + counters_json(bytes) +
            ", \"yuv420\": {\"rc\": " + std::to_string(yuv_rc) + ", \"px\": " + std::to_string(yuv_pixels) +
            ", \"yuv_bytes\": " + std::to_string(yuv_bytes) + ", \"bytes\": " + counters_json(yuv_counters) + "}}";
  }
  std::printf("WORKER_JSON=%s}}\n", json.c_str());
  return 0;
}

int run_memory(int repeats, int file_count, char **files) {
  DeviceMemoryInUse query;
  if (query.unavailable() != nullptr) {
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
  std::vector<int32_t> rcs(static_cast<size_t>(file_count), 0);
  std::vector<uint8_t> output;
  for (int pass = 0; pass < repeats; ++pass) {
    for (int index = 0; index < file_count; ++index) {
      rcs[static_cast<size_t>(index)] = decode_file(files[index], output);
    }
  }
  std::vector<uint8_t>().swap(output);
  const uint64_t after_decode_bytes = query.bytes();
  const int64_t released = ceyx_native_idle_shrink(0, nullptr, nullptr, 0);
  const uint64_t after_idle_bytes = settled_bytes(query);
  std::string json = "{\"floor_bytes\": " + std::to_string(floor_bytes) +
                     ", \"after_decode_bytes\": " + std::to_string(after_decode_bytes) +
                     ", \"shrink_released_bytes\": " + std::to_string(released) +
                     ", \"after_idle_bytes\": " + std::to_string(after_idle_bytes) +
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
                 "usage: %s hash <out_dir> <file>... | memory <repeats> <file>... | transfer <file>...\n",
                 argv[0]);
    return 2;
  }
  const std::string mode = argv[1];
  int rc = 2;
  if (mode == "hash") {
    rc = run_hash(argv[2], argc - 3, argv + 3);
  } else if (mode == "memory") {
    rc = run_memory(std::atoi(argv[2]), argc - 3, argv + 3);
  } else if (mode == "transfer") {
    rc = run_transfer(argc - 2, argv + 2);
  }
  std::fflush(stdout);
  ceyx_native_release_gpu();
  return rc;
}

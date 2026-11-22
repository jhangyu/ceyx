// gpu_pipeline_precompile.cpp — identification of the linked pipelines, the
// used-pipeline list and the one background compile thread (design:
// gpu_pipeline_precompile.h).
//
// A static library linked through the `halide_runtime` target
// (cmake/halide_aot.cmake), so every image that runs GPU kernels has exactly
// one copy, where it has the backend code that calls it.
#include "gpu_pipeline_precompile.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "HalideRuntime.h"
#include "process_environment.h"

namespace {

constexpr char kListHeader[] = "ceyx-used-gpu-pipelines 1";
constexpr char kListSuffix[] = ".used-gpu-pipelines";
constexpr size_t kPathCapacity = 1024;
constexpr size_t kErrorCapacity = 512;

// One AOT pipeline of the image, from its generated registration.
struct RegisteredPipeline {
  int (*argv_call)(void **);
  const halide_filter_metadata_t *metadata;
};

// Filled during static initialization only (the generated registrations),
// read after it. Leaked on purpose: no destruction-order dependency.
std::vector<RegisteredPipeline> &registered_pipelines() {
  static std::vector<RegisteredPipeline> &pipelines = *new std::vector<RegisteredPipeline>();
  return pipelines;
}

// One line of the list: (pipeline name, entry point name).
using ListLine = std::pair<std::string, std::string>;
using EntryKey = std::pair<const void *, std::string>;

enum class EntryState { kCompiling, kCompiled, kFailed };

struct EntryRecord {
  EntryState state = EntryState::kCompiling;
  std::string error_text;
};

// One owner: every field below `mutex` is read and written under it. `worker`
// is touched only by start/stop under `lifecycle_mutex`. Leaked on purpose:
// stop runs from exit handlers.
struct Scheduler {
  std::mutex lifecycle_mutex;
  std::thread worker;
  bool started_once = false;  // the process's first start ran (identification, list, thread)

  std::mutex mutex;
  std::condition_variable changed;
  // Process-wide (static image data).
  std::map<const void *, std::string> pipeline_by_source;
  std::map<std::string, const void *> source_by_pipeline;
  std::map<std::string, const RegisteredPipeline *> registered_by_name;
  std::string list_path;  // empty = no list
  std::vector<ListLine> list_lines;
  std::set<ListLine> listed;
  std::set<const void *> unidentified_sources_reported;
  bool first_decode_creation_returned = false;
  // This device lifetime.
  bool device_active = false;
  bool stop_requested = false;
  std::map<const void *, void *> modules;  // module source -> backend module
  std::map<EntryKey, EntryRecord> entries;
};

Scheduler &scheduler() {
  static Scheduler &instance = *new Scheduler();
  return instance;
}

// Set on the thread running an identification call, for that call only.
struct IdentificationProbe {
  const void *module_source = nullptr;
  int module_creations = 0;
  std::vector<std::string> errors;
};
thread_local IdentificationProbe *identification_probe = nullptr;

// The Halide error handler that was installed before identification began; set
// and cleared on the identifying thread around the identification loop.
std::atomic<void (*)(void *, const char *)> handler_before_identification{nullptr};

// Installed for the identification loop only (halide_set_error_handler is
// process-wide): the identifying thread's messages go to its probe (the
// runtime reports the module creation the probe refused); every other thread's
// messages go to the handler installed before, unchanged.
void identification_error_handler(void *user_context, const char *message) {
  if (identification_probe != nullptr) {
    identification_probe->errors.emplace_back(message);
    return;
  }
  handler_before_identification.load()(user_context, message);
}

bool verbose() {
  static const bool enabled = [] {
    const std::optional<std::string> value = ceyx::process_environment_variable("DNG_PIPELINE_VERBOSE");
    return value && *value == "1";
  }();
  return enabled;
}

double milliseconds_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// Host memory every input buffer of a bounds-query call points into: all
// zero, never written. Some pipelines compute required regions from input
// VALUES (raw_bayer_fused_render reads camera_to_rgb on the host before its
// bounds-query branch), so an input with no host memory would be dereferenced.
// With every extent, stride and scalar zero those reads land at small offsets
// around the pointer, which sits in the middle of the block.
// ponytail: fixed 64 KiB zero block; a pipeline whose bounds read further from
// zero-sized inputs would read outside it (a crash at the first identification).
constexpr size_t kBoundsQueryInputBytes = 64 * 1024;
alignas(64) const unsigned char bounds_query_input_memory[kBoundsQueryInputBytes] = {};

// Calls the pipeline as a Halide bounds query: every output buffer has no host
// and no device memory, every input buffer reads the zero block above, every
// scalar is zero. The pipeline initializes its kernel module, writes the
// required shapes into the output descriptors and returns without allocating
// or dispatching anything. Production callers always pass real buffers.
int call_as_bounds_query(const RegisteredPipeline &pipeline) {
  const halide_filter_metadata_t &metadata = *pipeline.metadata;
  const size_t argument_count = static_cast<size_t>(metadata.num_arguments);
  struct alignas(16) ScalarStorage {
    unsigned char bytes[16] = {};
  };
  std::vector<ScalarStorage> scalars(argument_count);
  std::vector<halide_buffer_t> buffers(argument_count);
  std::vector<std::vector<halide_dimension_t>> dimensions(argument_count);
  std::vector<void *> arguments(argument_count);
  for (size_t index = 0; index < argument_count; ++index) {
    const halide_filter_argument_t &argument = metadata.arguments[index];
    if (argument.kind == halide_argument_kind_input_scalar) {
      arguments[index] = &scalars[index];
      continue;
    }
    halide_buffer_t &buffer = buffers[index];
    std::memset(&buffer, 0, sizeof(buffer));
    buffer.type = argument.type;
    if (argument.kind == halide_argument_kind_input_buffer) {
      buffer.host = const_cast<uint8_t *>(bounds_query_input_memory + kBoundsQueryInputBytes / 2);
    }
    buffer.dimensions = argument.dimensions;
    dimensions[index].resize(static_cast<size_t>(argument.dimensions));
    buffer.dim = dimensions[index].data();
    arguments[index] = &buffer;
  }
  return pipeline.argv_call(arguments.data());
}

// Once per process, before any decode creates a kernel module: maps every
// linked pipeline's module source to its name (the backend refuses the module
// creation of an identification call, and the runtime reports that refusal
// through the Halide error handler, which hands it to the probe).
void identify_pipelines(Scheduler &current) {
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  size_t identified = 0;
  handler_before_identification.store(halide_set_error_handler(identification_error_handler));
  for (const RegisteredPipeline &pipeline : registered_pipelines()) {
    IdentificationProbe probe;
    identification_probe = &probe;
    const int result = call_as_bounds_query(pipeline);
    identification_probe = nullptr;
    const char *name = pipeline.metadata->name;
    std::lock_guard<std::mutex> lock(current.mutex);
    current.registered_by_name[name] = &pipeline;
    if (probe.module_creations == 1) {
      current.pipeline_by_source[probe.module_source] = name;
      current.source_by_pipeline[name] = probe.module_source;
      ++identified;
      continue;
    }
    // Not the expected single refused creation: the module existed already
    // (created before this first device selection) or the call failed on its
    // own. Its uses are not recorded; everything the call reported is shown.
    std::fprintf(stderr,
                 "[GpuPrecompile] identification of pipeline %s saw %d kernel-module creations "
                 "(expected 1) and returned %d; its uses are not recorded\n",
                 name, probe.module_creations, result);
    for (const std::string &message : probe.errors) {
      std::fprintf(stderr, "[GpuPrecompile]   %s: %s", name, message.c_str());
    }
  }
  halide_set_error_handler(handler_before_identification.load());
  if (verbose()) {
    std::fprintf(stderr, "[GpuPrecompile] identified %zu of %zu pipelines in %.2f ms\n", identified,
                 registered_pipelines().size(), milliseconds_since(start));
  }
}

// Writes the header and every line to <path>.tmp, then renames it over the
// list. Caller holds current.mutex.
void rewrite_list_locked(const Scheduler &current) {
  const std::string temporary_path = current.list_path + ".tmp";
  FILE *file = std::fopen(temporary_path.c_str(), "w");
  bool written = file != nullptr && std::fprintf(file, "%s\n", kListHeader) > 0;
  for (const ListLine &line : current.list_lines) {
    written = written && std::fprintf(file, "%s\t%s\n", line.first.c_str(), line.second.c_str()) > 0;
  }
  if (file != nullptr) written = (std::fclose(file) == 0) && written;
  if (!written || std::rename(temporary_path.c_str(), current.list_path.c_str()) != 0) {
    std::fprintf(stderr, "[GpuPrecompile] writing the used-pipeline list %s failed: %s\n",
                 current.list_path.c_str(), std::strerror(errno));
    std::remove(temporary_path.c_str());
  }
}

// Reads the list at current.list_path. A missing file starts an empty list. A
// wrong header, a line that does not parse, a pipeline this image does not
// link or a repeated line is reported and dropped; the file is then rewritten
// with the lines kept. Caller holds current.mutex.
void load_list_locked(Scheduler &current) {
  FILE *file = std::fopen(current.list_path.c_str(), "rb");
  if (file == nullptr) {
    if (errno != ENOENT) {
      std::fprintf(stderr, "[GpuPrecompile] opening the used-pipeline list %s failed: %s; rebuilding it\n",
                   current.list_path.c_str(), std::strerror(errno));
    }
    rewrite_list_locked(current);
    return;
  }
  std::string content;
  char chunk[4096];
  size_t read_bytes = 0;
  while ((read_bytes = std::fread(chunk, 1, sizeof(chunk), file)) > 0) content.append(chunk, read_bytes);
  const bool read_failed = std::ferror(file) != 0;
  std::fclose(file);
  if (read_failed) {
    std::fprintf(stderr, "[GpuPrecompile] reading the used-pipeline list %s failed; rebuilding it\n",
                 current.list_path.c_str());
    rewrite_list_locked(current);
    return;
  }
  const size_t header_end = content.find('\n');
  if (header_end == std::string::npos || content.compare(0, header_end, kListHeader) != 0) {
    std::fprintf(stderr, "[GpuPrecompile] used-pipeline list %s does not start with the line \"%s\"; rebuilding it\n",
                 current.list_path.c_str(), kListHeader);
    rewrite_list_locked(current);
    return;
  }
  bool dropped = false;
  size_t line_number = 1;
  for (size_t line_start = header_end + 1; line_start < content.size();) {
    ++line_number;
    const size_t line_end = content.find('\n', line_start);
    if (line_end == std::string::npos) {  // an append cut short
      std::fprintf(stderr, "[GpuPrecompile] used-pipeline list %s line %zu has no line end (cut short); dropped\n",
                   current.list_path.c_str(), line_number);
      dropped = true;
      break;
    }
    const std::string text = content.substr(line_start, line_end - line_start);
    line_start = line_end + 1;
    const size_t tab = text.find('\t');
    const bool parses = tab != std::string::npos && tab > 0 && tab + 1 < text.size() &&
                        text.find('\t', tab + 1) == std::string::npos;
    ListLine line = parses ? ListLine{text.substr(0, tab), text.substr(tab + 1)} : ListLine{};
    const char *problem = !parses ? "is not \"<pipeline>\\t<entry point>\""
                          : current.source_by_pipeline.count(line.first) == 0
                              ? "names a pipeline this image does not link (or could not identify)"
                          : current.listed.count(line) != 0 ? "repeats an earlier line"
                                                            : nullptr;
    if (problem != nullptr) {
      std::fprintf(stderr, "[GpuPrecompile] used-pipeline list %s line %zu \"%s\" %s; dropped\n",
                   current.list_path.c_str(), line_number, text.c_str(), problem);
      dropped = true;
      continue;
    }
    current.listed.insert(line);
    current.list_lines.push_back(std::move(line));
  }
  if (dropped) rewrite_list_locked(current);
}

// Appends one line. Caller holds current.mutex.
void append_list_line_locked(const Scheduler &current, const ListLine &line) {
  FILE *file = std::fopen(current.list_path.c_str(), "a");
  const bool written = file != nullptr && std::fprintf(file, "%s\t%s\n", line.first.c_str(), line.second.c_str()) > 0;
  const bool closed = file != nullptr && std::fclose(file) == 0;
  if (!written || !closed) {
    std::fprintf(stderr, "[GpuPrecompile] appending \"%s\t%s\" to the used-pipeline list %s failed: %s\n",
                 line.first.c_str(), line.second.c_str(), current.list_path.c_str(), std::strerror(errno));
  }
}

void stop_at_exit() { ceyx::gpu_pipeline_precompile_stop(); }

// The module of a listed pipeline: the one a decode created, or one created now
// by a real bounds-query call. nullptr after a stop or a failed call (reported).
void *module_for_pipeline(Scheduler &current, const std::string &pipeline_name) {
  const void *source = nullptr;
  const RegisteredPipeline *pipeline = nullptr;
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    source = current.source_by_pipeline.at(pipeline_name);
    pipeline = current.registered_by_name.at(pipeline_name);
    auto found = current.modules.find(source);
    if (found != current.modules.end()) return found->second;
    if (current.stop_requested) return nullptr;
  }
  const int result = call_as_bounds_query(*pipeline);
  std::lock_guard<std::mutex> lock(current.mutex);
  auto found = current.modules.find(source);
  if (found != current.modules.end()) return found->second;
  std::fprintf(stderr,
               "[GpuPrecompile] bounds-query call of pipeline %s returned %d and created no kernel module "
               "(expected a module); its listed pipelines compile at their first use\n",
               pipeline_name.c_str(), result);
  return nullptr;
}

void run_worker(std::vector<ListLine> lines) {
  Scheduler &current = scheduler();
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  {
    std::unique_lock<std::mutex> lock(current.mutex);
    current.changed.wait(lock, [&current] { return current.first_decode_creation_returned || current.stop_requested; });
  }
  size_t compiled = 0, failed = 0, skipped = 0;
  std::set<std::string> pipelines_without_module;
  for (const ListLine &line : lines) {
    if (pipelines_without_module.count(line.first) != 0) continue;
    void *module = module_for_pipeline(current, line.first);
    if (module == nullptr) {
      pipelines_without_module.insert(line.first);
      continue;
    }
    const void *source = nullptr;
    {
      std::lock_guard<std::mutex> lock(current.mutex);
      if (current.stop_requested) break;
      source = current.source_by_pipeline.at(line.first);
      // Claimed by a decode (or compiled already): nothing to do.
      if (!current.entries.emplace(EntryKey{source, line.second}, EntryRecord{}).second) {
        ++skipped;
        continue;
      }
    }
    std::atexit(stop_at_exit);  // newest exit handler: runs before any driver teardown registered so far
    const std::chrono::steady_clock::time_point compile_start = std::chrono::steady_clock::now();
    char error_text[kErrorCapacity] = {};
    const int result = ceyx_gpu_precompile_compile_entry(module, line.second.c_str(), error_text, sizeof(error_text));
    std::lock_guard<std::mutex> lock(current.mutex);
    if (verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] compile %s %s result=%d %.1f ms\n", line.first.c_str(),
                   line.second.c_str(), result, milliseconds_since(compile_start));
    }
    auto found = current.entries.find(EntryKey{source, line.second});
    if (result == kCeyxGpuPrecompileCompiled) {
      found->second.state = EntryState::kCompiled;
      ++compiled;
    } else if (result == kCeyxGpuPrecompileFailed) {
      found->second.state = EntryState::kFailed;
      found->second.error_text = "background compile of GPU pipeline " + line.first + " entry " + line.second +
                                 " failed: " + error_text;
      std::fprintf(stderr, "[GpuPrecompile] %s\n", found->second.error_text.c_str());
      ++failed;
    } else {
      // Not compiled here: the decode creates it at its first use, as without
      // the list.
      current.entries.erase(found);
      ++skipped;
      if (result == kCeyxGpuPrecompileEntryAbsent) {
        std::fprintf(stderr,
                     "[GpuPrecompile] used-pipeline list %s line \"%s\t%s\": pipeline %s has no entry point %s "
                     "(the kernels changed); dropped\n",
                     current.list_path.c_str(), line.first.c_str(), line.second.c_str(), line.first.c_str(),
                     line.second.c_str());
        current.listed.erase(line);
        for (auto it = current.list_lines.begin(); it != current.list_lines.end(); ++it) {
          if (*it == line) {
            current.list_lines.erase(it);
            break;
          }
        }
        rewrite_list_locked(current);
      } else if (verbose()) {
        std::fprintf(stderr, "[GpuPrecompile] %s %s depends on the dispatch; left to its first use\n",
                     line.first.c_str(), line.second.c_str());
      }
    }
    current.changed.notify_all();
  }
  if (verbose()) {
    std::lock_guard<std::mutex> lock(current.mutex);
    std::fprintf(stderr,
                 "[GpuPrecompile] finished listed=%zu compiled=%zu failed=%zu skipped=%zu stopped=%d elapsed_ms=%.1f\n",
                 lines.size(), compiled, failed, skipped, current.stop_requested ? 1 : 0, milliseconds_since(start));
  }
}

}  // namespace

// User-defined hook of the Halide-generated <name>.registration.cpp files
// (HalideRuntime.h). Called during static initialization, once per linked
// pipeline; a pipeline linked twice into one image registers once.
extern "C" void halide_register_argv_and_metadata(int (*filter_argv_call)(void **),
                                                  const struct halide_filter_metadata_t *filter_metadata,
                                                  const char *const *extra_key_value_pairs) {
  (void)extra_key_value_pairs;
  std::vector<RegisteredPipeline> &pipelines = registered_pipelines();
  for (const RegisteredPipeline &pipeline : pipelines) {
    if (pipeline.argv_call == filter_argv_call) return;
  }
  pipelines.push_back(RegisteredPipeline{filter_argv_call, filter_metadata});
}

namespace ceyx {

void gpu_pipeline_precompile_start() {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lifecycle(current.lifecycle_mutex);
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    if (current.device_active) return;
  }
  if (current.started_once) {
    std::lock_guard<std::mutex> lock(current.mutex);
    current.device_active = true;
    return;
  }
  current.started_once = true;
  identify_pipelines(current);
  char path[kPathCapacity];
  const int path_result = ceyx_gpu_pipeline_cache_path(path, sizeof(path) - sizeof(kListSuffix));
  if (path_result < 0) {
    std::fprintf(stderr, "[GpuPrecompile] the GPU pipeline cache path is longer than %zu bytes; "
                 "no used-pipeline list this process\n", sizeof(path) - sizeof(kListSuffix));
  }
  std::vector<ListLine> lines;
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    current.device_active = true;
    if (path_result == 1) {
      current.list_path = std::string(path) + kListSuffix;
      load_list_locked(current);
      lines = current.list_lines;
    }
    if (verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] list %s lines=%zu\n",
                   current.list_path.empty() ? "(none: no pipeline cache path)" : current.list_path.c_str(),
                   lines.size());
    }
  }
  if (!lines.empty()) current.worker = std::thread(run_worker, std::move(lines));
}

void gpu_pipeline_precompile_stop() {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lifecycle(current.lifecycle_mutex);
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    current.stop_requested = true;
    current.changed.notify_all();
  }
  if (current.worker.joinable()) current.worker.join();
  std::lock_guard<std::mutex> lock(current.mutex);
  current.modules.clear();
  current.entries.clear();
  current.device_active = false;
  current.stop_requested = false;
  current.changed.notify_all();
}

}  // namespace ceyx

extern "C" int ceyx_gpu_precompile_module_creating(const void *module_source) {
  if (identification_probe == nullptr) return 0;
  if (identification_probe->module_creations++ == 0) identification_probe->module_source = module_source;
  return 1;
}

extern "C" void ceyx_gpu_precompile_module_created(const void *module_source, void *module) {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lock(current.mutex);
  if (current.device_active) current.modules[module_source] = module;
}

extern "C" int ceyx_gpu_precompile_wait(const void *module_source, const char *entry_name, char *error_text,
                                        size_t error_capacity) {
  Scheduler &current = scheduler();
  const EntryKey key{module_source, entry_name};
  std::unique_lock<std::mutex> lock(current.mutex);
  if (!current.device_active) return 0;
  const std::chrono::steady_clock::time_point wait_start = std::chrono::steady_clock::now();
  bool waited = false;
  for (;;) {
    auto found = current.entries.find(key);
    if (found == current.entries.end()) {
      current.entries.emplace(key, EntryRecord{});  // claimed by this decode
      return 0;
    }
    if (found->second.state == EntryState::kCompiling) {
      waited = true;
      current.changed.wait(lock);
      continue;
    }
    if (waited && verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] decode waited %.1f ms for entry %s\n", milliseconds_since(wait_start),
                   entry_name);
    }
    if (found->second.state == EntryState::kCompiled) return 0;
    std::snprintf(error_text, error_capacity, "%s", found->second.error_text.c_str());
    return -1;
  }
}

extern "C" void ceyx_gpu_precompile_created(const void *module_source, const char *entry_name, int created) {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lock(current.mutex);
  current.first_decode_creation_returned = true;
  current.changed.notify_all();
  if (!current.device_active) return;
  auto found = current.entries.find(EntryKey{module_source, entry_name});
  if (found != current.entries.end() && found->second.state == EntryState::kCompiling) {
    if (created != 0) {
      found->second.state = EntryState::kCompiled;
    } else {
      current.entries.erase(found);  // the decode reports its own error; waiters create it themselves
    }
  }
  if (created == 0 || current.list_path.empty()) return;
  auto pipeline = current.pipeline_by_source.find(module_source);
  if (pipeline == current.pipeline_by_source.end()) {
    if (current.unidentified_sources_reported.insert(module_source).second) {
      std::fprintf(stderr, "[GpuPrecompile] entry %s belongs to a kernel module no identified pipeline created; "
                   "its uses are not recorded\n", entry_name);
    }
    return;
  }
  ListLine line{pipeline->second, entry_name};
  if (!current.listed.insert(line).second) return;
  current.list_lines.push_back(line);
  append_list_line_locked(current, line);
}

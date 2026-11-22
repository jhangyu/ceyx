// gpu_pipeline_precompile.cpp — identification of the linked pipelines, the
// used-pipeline list and the one background compile thread (design:
// gpu_pipeline_precompile.h).
//
// A static library linked through the `halide_runtime` target
// (cmake/halide_aot.cmake), so every image that runs GPU kernels has exactly
// one copy, where it has the backend code that calls it.
#include "gpu_pipeline_precompile.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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

constexpr char kListHeader[] = "ceyx-used-gpu-pipeline-groups 1";
constexpr char kListSuffix[] = ".used-gpu-pipeline-groups";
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

enum class EntryState { kCompiling, kCompiled };

struct EntryRecord {
  EntryState state = EntryState::kCompiling;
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
  std::map<std::string, size_t> module_size_by_pipeline;
  std::map<std::string, const RegisteredPipeline *> registered_by_name;
  std::string list_path;  // empty = no list
  // The groups of the list in file order; the last one is this process's group
  // (its lines are numbered groups.size() in the file).
  std::vector<std::vector<ListLine>> groups;
  // Per line: the lines used together with it before, the order the thread
  // compiles them in after a decode requested it.
  std::map<ListLine, std::vector<ListLine>> used_together;
  // Per listed line: the size of its entry point's code (compile cost key).
  std::map<ListLine, size_t> code_bytes_by_line;
  // The lines the thread has not taken yet, in the order it takes them.
  std::vector<ListLine> pending;
  std::set<const void *> unidentified_sources_reported;
  // This device lifetime.
  bool device_active = false;
  bool stop_requested = false;
  std::optional<ListLine> compiling;  // the thread's compile in flight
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
  size_t module_size = 0;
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
  void (*const handler_before)(void *, const char *) = handler_before_identification.load();
  if (handler_before == nullptr) {
    // Another thread's error between this handler's installation and the store
    // of the one before: print it as Halide's default handler does.
    halide_print(user_context, message);
    return;
  }
  handler_before(user_context, message);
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
      current.module_size_by_pipeline[name] = probe.module_size;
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

// Writes the header and every group's lines (group n = groups[n - 1]) to
// <path>.tmp in binary mode (LF line ends on every platform), then renames it over the list. Caller holds current.mutex.
void rewrite_list_locked(const Scheduler &current) {
  const std::string temporary_path = current.list_path + ".tmp";
  FILE *file = std::fopen(temporary_path.c_str(), "wb");
  bool written = file != nullptr && std::fprintf(file, "%s\n", kListHeader) > 0;
  for (size_t group = 0; group < current.groups.size(); ++group) {
    for (const ListLine &line : current.groups[group]) {
      written = written &&
                std::fprintf(file, "%zu\t%s\t%s\n", group + 1, line.first.c_str(), line.second.c_str()) > 0;
    }
  }
  if (file != nullptr) written = (std::fclose(file) == 0) && written;
  const int write_errno = errno;
  std::error_code rename_error;
  // std::filesystem::rename replaces an existing target on every platform (std::rename does not on Windows).
  if (written) std::filesystem::rename(temporary_path, current.list_path, rename_error);
  if (!written || rename_error) {
    std::fprintf(stderr, "[GpuPrecompile] writing the used-pipeline list %s failed: %s\n",
                 current.list_path.c_str(), written ? rename_error.message().c_str() : std::strerror(write_errno));
    std::remove(temporary_path.c_str());
  }
}

// Parses a group number: 1 to kMaximumGroupDigits decimal digits, not 0.
// 0 = not a group number.
constexpr size_t kMaximumGroupDigits = 6;
// Distinct groups kept (newest): bounds the file and the load work when a
// device runs ever new mixes of formats: at most 64 x 69 lines of about 80
// bytes (0.35 MB).
constexpr size_t kMaximumGroups = 64;
size_t parse_group_number(const std::string &text) {
  if (text.empty() || text.size() > kMaximumGroupDigits) return 0;
  size_t number = 0;
  for (const char digit : text) {
    if (digit < '0' || digit > '9') return 0;
    number = number * 10 + static_cast<size_t>(digit - '0');
  }
  return number;
}

// Reads the groups of the list at current.list_path into current.groups (file
// order of each group's first line). A missing or unreadable file, or a wrong
// header, starts with no groups. A line that does not parse, names a pipeline
// this image does not link or repeats a line of its group is reported and
// dropped. Returns true when the file must be rewritten. Caller holds
// current.mutex.
bool read_list_locked(Scheduler &current) {
  FILE *file = std::fopen(current.list_path.c_str(), "rb");
  if (file == nullptr) {
    if (errno != ENOENT) {
      std::fprintf(stderr, "[GpuPrecompile] opening the used-pipeline list %s failed: %s; rebuilding it\n",
                   current.list_path.c_str(), std::strerror(errno));
    }
    return true;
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
    return true;
  }
  const size_t header_end = content.find('\n');
  if (header_end == std::string::npos || content.compare(0, header_end, kListHeader) != 0) {
    std::fprintf(stderr, "[GpuPrecompile] used-pipeline list %s does not start with the line \"%s\"; rebuilding it\n",
                 current.list_path.c_str(), kListHeader);
    return true;
  }
  bool rewrite = false;
  std::map<size_t, size_t> group_index_by_number;
  std::vector<std::set<ListLine>> group_lines;
  size_t line_number = 1;
  for (size_t line_start = header_end + 1; line_start < content.size();) {
    ++line_number;
    const size_t line_end = content.find('\n', line_start);
    if (line_end == std::string::npos) {  // an append cut short
      std::fprintf(stderr, "[GpuPrecompile] used-pipeline list %s line %zu has no line end (cut short); dropped\n",
                   current.list_path.c_str(), line_number);
      rewrite = true;
      break;
    }
    const std::string text = content.substr(line_start, line_end - line_start);
    line_start = line_end + 1;
    const size_t first_tab = text.find('\t');
    const size_t second_tab = first_tab == std::string::npos ? std::string::npos : text.find('\t', first_tab + 1);
    const bool parses = second_tab != std::string::npos && second_tab > first_tab + 1 &&
                        second_tab + 1 < text.size() && text.find('\t', second_tab + 1) == std::string::npos;
    const size_t group_number = parses ? parse_group_number(text.substr(0, first_tab)) : 0;
    ListLine line = parses ? ListLine{text.substr(first_tab + 1, second_tab - first_tab - 1), text.substr(second_tab + 1)}
                           : ListLine{};
    auto group = group_index_by_number.find(group_number);
    const char *problem = group_number == 0 ? "is not \"<group number>\\t<pipeline>\\t<entry point>\""
                          : current.source_by_pipeline.count(line.first) == 0
                              ? "names a pipeline this image does not link (or could not identify)"
                          : group != group_index_by_number.end() && group_lines[group->second].count(line) != 0
                              ? "repeats an earlier line of its group"
                              : nullptr;
    if (problem != nullptr) {
      std::fprintf(stderr, "[GpuPrecompile] used-pipeline list %s line %zu \"%s\" %s; dropped\n",
                   current.list_path.c_str(), line_number, text.c_str(), problem);
      rewrite = true;
      continue;
    }
    if (group == group_index_by_number.end()) {
      group = group_index_by_number.emplace(group_number, current.groups.size()).first;
      // Numbers out of file order (processes appending at once) are renumbered.
      rewrite = rewrite || group_number != current.groups.size() + 1;
      current.groups.emplace_back();
      group_lines.emplace_back();
    }
    group_lines[group->second].insert(line);
    current.groups[group->second].push_back(std::move(line));
  }
  // One group per distinct set of pipelines used together, newest last: of
  // groups with equal sets the last one stays; then only the newest
  // kMaximumGroups stay.
  std::vector<std::vector<ListLine>> kept;
  for (size_t index = 0; index < group_lines.size(); ++index) {
    bool repeated_later = false;
    for (size_t later = index + 1; later < group_lines.size() && !repeated_later; ++later) {
      repeated_later = group_lines[later] == group_lines[index];
    }
    if (repeated_later) {
      rewrite = true;
    } else {
      kept.push_back(std::move(current.groups[index]));
    }
  }
  if (kept.size() > kMaximumGroups) {
    kept.erase(kept.begin(), kept.end() - kMaximumGroups);
    rewrite = true;
  }
  current.groups = std::move(kept);
  return rewrite;
}

// Per line, the lines used together with it: those after it in a group by
// distance in pipelines, then those before it, the nearest over all its
// groups first; at equal distance the one with more code first. The
// thread's order before any request: the lines used together with the most
// common first line of a group (the predicted first request; the decode
// creates that line itself, beside the thread), then every other line, newest
// group first. Caller holds current.mutex.
void plan_background_order_locked(Scheduler &current) {
  std::vector<ListLine> base_order;
  std::set<ListLine> planned;
  for (auto group = current.groups.rbegin(); group != current.groups.rend(); ++group) {
    for (const ListLine &line : *group) {
      if (planned.insert(line).second) base_order.push_back(line);
    }
  }
  std::map<ListLine, size_t> base_rank;
  for (size_t rank = 0; rank < base_order.size(); ++rank) base_rank[base_order[rank]] = rank;
  // Compile cost key of every line: the size of its entry point's code.
  std::map<ListLine, size_t> &code_bytes = current.code_bytes_by_line;
  for (const ListLine &line : base_order) {
    code_bytes[line] = ceyx_gpu_precompile_entry_code_bytes(current.source_by_pipeline.at(line.first),
                                                            current.module_size_by_pipeline.at(line.first),
                                                            line.second.c_str());
    if (verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] code bytes %s %s = %zu\n", line.first.c_str(), line.second.c_str(),
                   code_bytes[line]);
    }
  }
  // Distance in pipelines: a line's position is the order in which its
  // pipeline first appears in the group.
  std::map<ListLine, std::map<ListLine, size_t>> distance;  // line -> partner -> nearest distance
  for (const std::vector<ListLine> &group : current.groups) {
    std::map<std::string, size_t> pipeline_position;
    std::vector<size_t> position(group.size());
    for (size_t index = 0; index < group.size(); ++index) {
      position[index] = pipeline_position.emplace(group[index].first, pipeline_position.size()).first->second;
    }
    for (size_t index = 0; index < group.size(); ++index) {
      std::map<ListLine, size_t> &partners = distance[group[index]];
      for (size_t other = 0; other < group.size(); ++other) {
        if (other == index) continue;
        const size_t gap = position[other] >= position[index] ? position[other] - position[index]
                                                               : pipeline_position.size() + position[other];
        auto [found, inserted] = partners.emplace(group[other], gap);
        if (!inserted && gap < found->second) found->second = gap;
      }
    }
  }
  for (const auto &line_partners : distance) {
    const std::map<ListLine, size_t> &partners = line_partners.second;
    std::vector<ListLine> &ordered = current.used_together[line_partners.first];
    for (const auto &partner : partners) ordered.push_back(partner.first);
    std::sort(ordered.begin(), ordered.end(), [&](const ListLine &left, const ListLine &right) {
      const size_t left_gap = partners.at(left), right_gap = partners.at(right);
      if (left_gap != right_gap) return left_gap < right_gap;
      const size_t left_bytes = code_bytes.at(left), right_bytes = code_bytes.at(right);
      return left_bytes != right_bytes ? left_bytes > right_bytes : base_rank.at(left) < base_rank.at(right);
    });
  }
  // Most common first line; of equally common ones, the newest group's.
  std::map<ListLine, size_t> head_count;
  const ListLine *predicted_head = nullptr;
  size_t predicted_count = 0;
  for (auto group = current.groups.rbegin(); group != current.groups.rend(); ++group) {
    const size_t count = ++head_count[group->front()];
    if (count > predicted_count) {
      predicted_head = &group->front();
      predicted_count = count;
    }
  }
  if (predicted_head == nullptr) return;
  std::set<ListLine> queued;
  for (const ListLine &line : current.used_together[*predicted_head]) {
    queued.insert(line);
    current.pending.push_back(line);
  }
  for (const ListLine &line : base_order) {
    if (queued.insert(line).second) current.pending.push_back(line);
  }
}

// A decode requests `line`: the lines used together with it before that the
// thread has not taken yet move to the front, in used_together order. Caller
// holds current.mutex.
void prioritize_used_together_locked(Scheduler &current, const ListLine &line) {
  const auto requested = std::find(current.pending.begin(), current.pending.end(), line);
  if (requested != current.pending.end()) current.pending.erase(requested);  // claimed by the decode
  auto found = current.used_together.find(line);
  if (found == current.used_together.end() || current.pending.empty()) return;
  const std::set<ListLine> waiting(current.pending.begin(), current.pending.end());
  std::vector<ListLine> reordered;
  for (const ListLine &partner : found->second) {
    if (waiting.count(partner) != 0) reordered.push_back(partner);
  }
  const size_t moved = reordered.size();
  const std::set<ListLine> partners(found->second.begin(), found->second.end());
  for (const ListLine &rest : current.pending) {
    if (partners.count(rest) == 0) reordered.push_back(rest);
  }
  current.pending = std::move(reordered);
  if (verbose()) {
    std::fprintf(stderr, "[GpuPrecompile] request %s %s: %zu used-together lines first, %zu waiting\n",
                 line.first.c_str(), line.second.c_str(), moved, current.pending.size());
  }
}

// Appends one line under this process's group. Caller holds current.mutex.
void append_list_line_locked(const Scheduler &current, const ListLine &line) {
  FILE *file = std::fopen(current.list_path.c_str(), "ab");
  const bool written = file != nullptr && std::fprintf(file, "%zu\t%s\t%s\n", current.groups.size(),
                                                       line.first.c_str(), line.second.c_str()) > 0;
  const bool closed = file != nullptr && std::fclose(file) == 0;
  if (!written || !closed) {
    std::fprintf(stderr, "[GpuPrecompile] appending \"%zu\t%s\t%s\" to the used-pipeline list %s failed: %s\n",
                 current.groups.size(), line.first.c_str(), line.second.c_str(), current.list_path.c_str(),
                 std::strerror(errno));
  }
}

void stop_at_exit() { ceyx::gpu_pipeline_precompile_stop(); }

// Stops the background thread after the compile in flight and joins it. No
// pipeline is left in the compiling state by the thread. Caller holds
// current.lifecycle_mutex.
void halt_worker_locked(Scheduler &current) {
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    current.stop_requested = true;
    if (current.compiling && verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] stop waits for the compile in flight of %s %s\n",
                   current.compiling->first.c_str(), current.compiling->second.c_str());
    }
    current.changed.notify_all();
  }
  if (current.worker.joinable()) current.worker.join();
  std::lock_guard<std::mutex> lock(current.mutex);
  current.stop_requested = false;
}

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

// The compile counts of this process's background compile (the first compile
// on the selecting thread, then the thread's).
struct CompileProgress {
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  size_t taken = 0, compiled = 0, failed = 0, skipped = 0;
  bool compiler_ran = false;  // a compile reached the driver compiler (compiled or failed)
  std::set<std::string> pipelines_without_module;
};

// Takes the next pending line and compiles it. false = no line taken (stop
// requested or nothing pending). use_pipeline_cache = false for the first
// compile (gpu_pipeline_precompile.h EXIT), which must reach the driver compiler.
bool compile_next_line(Scheduler &current, CompileProgress &progress, bool use_pipeline_cache) {
  ListLine line;
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    if (current.stop_requested || current.pending.empty()) return false;
    line = current.pending.front();
    current.pending.erase(current.pending.begin());
  }
  ++progress.taken;
  if (progress.pipelines_without_module.count(line.first) != 0) return true;
  void *module = module_for_pipeline(current, line.first);
  if (module == nullptr) {
    progress.pipelines_without_module.insert(line.first);
    return true;
  }
  const void *source = nullptr;
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    if (current.stop_requested) return false;
    source = current.source_by_pipeline.at(line.first);
    // Claimed by a decode (or compiled already): nothing to do.
    if (!current.entries.emplace(EntryKey{source, line.second}, EntryRecord{}).second) {
      ++progress.skipped;
      return true;
    }
    current.compiling = line;
  }
  // Newest exit handler: runs before any driver teardown registered so far.
  if (std::atexit(stop_at_exit) != 0) {
    std::fprintf(stderr, "[GpuPrecompile] registering the exit stop before compiling %s %s failed (atexit returned "
                 "non-zero, expected 0)\n", line.first.c_str(), line.second.c_str());
  }
  const std::chrono::steady_clock::time_point compile_start = std::chrono::steady_clock::now();
  char error_text[kErrorCapacity] = {};
  const int result = ceyx_gpu_precompile_compile_entry(module, line.second.c_str(), use_pipeline_cache ? 1 : 0,
                                                       error_text, sizeof(error_text));
  std::lock_guard<std::mutex> lock(current.mutex);
  current.compiling.reset();
  if (verbose()) {
    std::fprintf(stderr, "[GpuPrecompile] compile %s %s result=%d %.1f ms\n", line.first.c_str(),
                 line.second.c_str(), result, milliseconds_since(compile_start));
  }
  auto found = current.entries.find(EntryKey{source, line.second});
  if (result == kCeyxGpuPrecompileCompiled) {
    found->second.state = EntryState::kCompiled;
    ++progress.compiled;
    progress.compiler_ran = true;
  } else if (result == kCeyxGpuPrecompileFailed) {
    // Released to the decode, whose own creation reports its own error if it
    // fails too: a transient failure here never fails later decodes.
    current.entries.erase(found);
    std::fprintf(stderr,
                 "[GpuPrecompile] background compile of GPU pipeline %s entry %s failed: %s; the decode compiles it "
                 "at its first use\n",
                 line.first.c_str(), line.second.c_str(), error_text);
    ++progress.failed;
    progress.compiler_ran = true;
  } else {
    // Not compiled here: the decode creates it at its first use, as without
    // the list.
    current.entries.erase(found);
    ++progress.skipped;
    if (result == kCeyxGpuPrecompileEntryAbsent) {
      std::fprintf(stderr,
                   "[GpuPrecompile] used-pipeline list %s line \"%s\t%s\": pipeline %s has no entry point %s "
                   "(the kernels changed); dropped\n",
                   current.list_path.c_str(), line.first.c_str(), line.second.c_str(), line.first.c_str(),
                   line.second.c_str());
      // Out of every group; an emptied group goes, except this process's
      // (last) group, whose number later appends use.
      for (std::vector<ListLine> &group : current.groups) {
        group.erase(std::remove(group.begin(), group.end(), line), group.end());
      }
      current.groups.erase(std::remove_if(current.groups.begin(), current.groups.end() - 1,
                                          [](const std::vector<ListLine> &group) { return group.empty(); }),
                           current.groups.end() - 1);
      rewrite_list_locked(current);
    } else if (verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] %s %s depends on the dispatch; left to its first use\n",
                   line.first.c_str(), line.second.c_str());
    }
  }
  current.changed.notify_all();
  return true;
}

void run_worker(CompileProgress progress) {
  Scheduler &current = scheduler();
  while (compile_next_line(current, progress, true)) {
  }
  if (verbose()) {
    std::lock_guard<std::mutex> lock(current.mutex);
    std::fprintf(stderr,
                 "[GpuPrecompile] finished taken=%zu compiled=%zu failed=%zu skipped=%zu stopped=%d elapsed_ms=%.1f\n",
                 progress.taken, progress.compiled, progress.failed, progress.skipped,
                 current.stop_requested ? 1 : 0, milliseconds_since(progress.start));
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
  {
    // Every device selection calls this (several per decode); a running device
    // lifetime returns here without waiting for a stop's join.
    std::lock_guard<std::mutex> lock(current.mutex);
    if (current.device_active) return;
  }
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
  {
    std::lock_guard<std::mutex> lock(current.mutex);
    current.device_active = true;
    if (path_result == 1) {
      current.list_path = std::string(path) + kListSuffix;
      const bool rewrite = read_list_locked(current);
      plan_background_order_locked(current);
      current.groups.emplace_back();  // this process's group
      if (rewrite) rewrite_list_locked(current);
    }
    if (verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] list %s groups=%zu lines=%zu\n",
                   current.list_path.empty() ? "(none: no pipeline cache path)" : current.list_path.c_str(),
                   current.groups.empty() ? 0 : current.groups.size() - 1, current.pending.size());
    }
    if (current.pending.empty()) return;
    // EXIT, first compile (gpu_pipeline_precompile.h): the line with the least
    // code compiles first, on this thread.
    const auto least_code = std::min_element(
        current.pending.begin(), current.pending.end(), [&current](const ListLine &left, const ListLine &right) {
          return current.code_bytes_by_line.at(left) < current.code_bytes_by_line.at(right);
        });
    std::rotate(current.pending.begin(), least_code, least_code + 1);
  }
  CompileProgress progress;
  while (!progress.compiler_ran && compile_next_line(current, progress, false)) {
  }
  if (verbose()) {
    std::fprintf(stderr, "[GpuPrecompile] first compile on the selecting thread: taken=%zu compiled=%zu failed=%zu "
                 "%.1f ms\n", progress.taken, progress.compiled, progress.failed, milliseconds_since(progress.start));
  }
  std::lock_guard<std::mutex> lock(current.mutex);
  if (current.pending.empty()) return;
  current.worker = std::thread(run_worker, std::move(progress));
}

void gpu_pipeline_precompile_stop() {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lifecycle(current.lifecycle_mutex);
  halt_worker_locked(current);
  std::lock_guard<std::mutex> lock(current.mutex);
  current.modules.clear();
  current.entries.clear();
  current.device_active = false;
  current.changed.notify_all();
}

}  // namespace ceyx

extern "C" int ceyx_gpu_precompile_module_creating(const void *module_source, size_t module_size) {
  if (identification_probe == nullptr) return 0;
  if (identification_probe->module_creations++ == 0) {
    identification_probe->module_source = module_source;
    identification_probe->module_size = module_size;
  }
  return 1;
}

extern "C" void ceyx_gpu_precompile_module_created(const void *module_source, void *module) {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lock(current.mutex);
  if (current.device_active) current.modules[module_source] = module;
}

extern "C" void ceyx_gpu_precompile_wait(const void *module_source, const char *entry_name) {
  Scheduler &current = scheduler();
  const EntryKey key{module_source, entry_name};
  std::unique_lock<std::mutex> lock(current.mutex);
  if (!current.device_active) return;
  auto pipeline = current.pipeline_by_source.find(module_source);
  if (pipeline != current.pipeline_by_source.end()) {
    prioritize_used_together_locked(current, ListLine{pipeline->second, entry_name});
  }
  const std::chrono::steady_clock::time_point wait_start = std::chrono::steady_clock::now();
  bool waited = false;
  for (;;) {
    auto found = current.entries.find(key);
    if (found != current.entries.end() && found->second.state == EntryState::kCompiling) {
      waited = true;
      current.changed.wait(lock);
      continue;
    }
    if (waited && verbose()) {
      std::fprintf(stderr, "[GpuPrecompile] decode waited %.1f ms for entry %s\n", milliseconds_since(wait_start),
                   entry_name);
    }
    // Compiled already, or claimed by this decode (also after a failed
    // background compile released it).
    if (found == current.entries.end()) current.entries.emplace(key, EntryRecord{});
    return;
  }
}

extern "C" void ceyx_gpu_precompile_created(const void *module_source, const char *entry_name, int created) {
  Scheduler &current = scheduler();
  std::lock_guard<std::mutex> lock(current.mutex);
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
  std::vector<ListLine> &process_group = current.groups.back();
  if (std::find(process_group.begin(), process_group.end(), line) != process_group.end()) return;
  process_group.push_back(line);
  append_list_line_locked(current, line);
}

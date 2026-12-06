import 'dart:async';
import 'dart:collection';
import 'dart:ffi';
import 'dart:isolate';
import 'dart:typed_data';

import 'package:ffi/ffi.dart' show calloc, malloc;
import 'package:meta/meta.dart';

import 'codec_format.dart';
import 'dng_bindings.dart';
import 'dng_decoder_service.dart';
import 'encode_bindings.dart';
import 'encode_service.dart';
import 'gpu_shutdown.dart';
import 'native_buffer_pool.dart';

/// What a pool job asks a worker to do.
///
/// `decode` and `probe` replace a per-call `Isolate.run` (a spawn plus a fresh
/// `DynamicLibrary` open per operation); on a pool worker the dylib is opened
/// once per worker for the process lifetime. `probe` replaces
/// [DngDecoderService.getPreviewJpegOnWorker]'s.
enum CeyxPoolJobType {
  /// Extract the embedded preview JPEG (returns `Uint8List?`).
  probe,

  /// Full RAW/DNG decode (returns [DngImage]).
  decode,

  /// encode an RGBA8 frame that already lives in native memory
  /// (returns `Uint8List`, the JPEG bytes). APPENDED — never renumbered, same
  /// rule the error codes carry.
  encode,

  /// metadata-only output-extent probe for one `(path, maxDim)`
  /// (returns `[int width, int height]`, both 0 when unsupported).
  ///
  /// Dispatched by the pool ITSELF, never by a host: it is how the main
  /// isolate learns how large a slot to acquire before a pooled decode. Also
  /// APPENDED — the index is the wire value, so this must stay last.
  probeSize,
}

/// Result of a pool submission.
///
/// `value` is null exactly when [discarded] is true: the job completed but its
/// generation was stale by the time the bytes arrived, so the pool dropped the
/// payload WITHOUT materialising it (the materialise is the expensive half —
/// discarding before it is the point of soft cancellation).
///
/// This is deliberately NOT a fourth `NativeImageResult` variant: it never
/// reaches Halcyon's image-source contract (AD-010/AD-011). Halcyon's
/// [DngFullDecoder]-shaped adapter converts a discard into a throw, which the
/// existing "any throw ⇒ fall back" rule already handles.
class CeyxPoolOutcome<T> {
  const CeyxPoolOutcome.value(T this.value, this.generation)
    : discarded = false;
  const CeyxPoolOutcome.discarded(this.generation)
    : value = null,
      discarded = true;

  final T? value;
  final bool discarded;

  /// The generation the job carried when it was submitted (refreshed by a
  /// later coalesced submit).
  final int generation;
}

/// Thrown when a submitted job's result was dropped by generation gating.
class CeyxPoolDiscardedException implements Exception {
  CeyxPoolDiscardedException(this.jobGeneration, this.poolGeneration);

  final int jobGeneration;
  final int poolGeneration;

  @override
  String toString() =>
      'CeyxPoolDiscardedException(job=$jobGeneration, pool=$poolGeneration)';
}

/// Thrown for a job that was lost because its worker died.
class CeyxPoolWorkerDiedException implements Exception {
  CeyxPoolWorkerDiedException(this.workerIndex, this.detail);

  final int workerIndex;
  final String detail;

  @override
  String toString() =>
      'CeyxPoolWorkerDiedException(worker=$workerIndex): $detail';
}

/// Thrown when a worker's reply arrived but the POOL could not turn it into a
/// result (a malformed payload, an unownable address, a failed wrap).
///
/// A past hang: this case used to throw inside the pool's
/// `ReceivePort` listener AFTER the job had been removed from every map, so
/// nothing was left that could complete it — an eternal pending future, a
/// spinning UI, and a pool slot that never came back. It is an ERROR, so it is
/// delivered as one.
class CeyxPoolResultLostException implements Exception {
  CeyxPoolResultLostException(this.path, this.detail);

  /// The job's path (empty for an encode).
  final String path;

  /// String form of the underlying failure.
  final String detail;

  @override
  String toString() =>
      'CeyxPoolResultLostException(path=$path): the worker replied but the '
      'pool could not materialise the result: $detail';
}

/// Thrown when every worker failed to load the native library.
class CeyxPoolUnavailableException implements Exception {
  CeyxPoolUnavailableException(this.detail);

  final String detail;

  @override
  String toString() => 'CeyxPoolUnavailableException: $detail';
}

// --- wire protocol -------------------------------------------------------
// Messages are plain Lists so the protocol stays inspectable and so a test
// worker can be written without importing any private symbol.

/// `[kMsgReady, SendPort jobPort]` — worker booted and loaded its dylib.
const String kMsgReady = 'ready';

/// `[kMsgUnavailable, String detail]` — worker could not load the dylib.
const String kMsgUnavailable = 'unavailable';

/// `[kMsgResult, int requestId, Object? payload...]`
///
/// A DECODE payload is `[address, width, height, decodeMs, processMs]`, widened
/// on the oriented pooled route by `appliedOrientation` at index 5, and widened
/// again by the self-allocating sink with the ALLOCATED byte count at index 6.
/// A payload of length >= 7 with a non-null index 6 therefore means "the worker
/// allocated this address itself; adopt it" — see `_decodeSelfAllocated` and
/// `_completeJob`'s adoption block. The pooled arms are deliberately NOT padded
/// to seven, so "absent" and "explicitly null" cannot be confused.
const String kMsgResult = 'result';

/// `[kMsgError, int requestId, Object error]`
const String kMsgError = 'error';

/// `[kMsgJob, int requestId, int jobTypeIndex, String path, int? maxDim]`
///
/// gains an optional trailing 6th element,
/// `List<Object?> encodeArgs = [rgbaAddress, width, height, quality]`, present
/// only for [CeyxPoolJobType.encode] jobs. Read with a length guard
/// (`message.length > 5 ? message[5] as List<Object?> : null`) mirroring the
/// bootstrap-widening rule (see the bootstrap message below), so an older host driving a
/// newer worker (or vice versa) still works.
/// gains two more optional trailing elements, `dstAddress` and
/// `dstCapacity`, present only when the MAIN isolate pre-acquired a slot for
/// this job. They sit AFTER `encodeArgs` so the existing `message.length > 5`
/// read is unaffected, and their ABSENCE is the degraded route — a worker that
/// sees no address and a pool that took no slot agree by construction.
///
/// Gains two more
/// optional trailing elements AFTER `exifOrientation` (fixed index 8),
/// `probedWidth` and `probedHeight` — the file's unoriented extent, present
/// ONLY when the pool already probed it (for slot sizing) AND the requested
/// orientation transposes. This is the reference
/// `DngDecoderService.selfVerifiedAppliedOrientation` compares the returned
/// extent against; their absence means "nothing to verify against" on the
/// worker side, same as before this pair existed.
const String kMsgJob = 'job';

/// `[kMsgResize, int requestId, int width, int height]`.
///
/// The worker's decode-into was refused because the pre-acquired slot was too
/// small (the native `kDngErrDstTooSmall` / `kRawErrDstTooSmall` return), and
/// these are the dimensions the NATIVE layer reported. The pool releases the
/// undersized slot, re-acquires `width*height*4`, and re-dispatches the same
/// request id EXACTLY once; a second refusal for one job fails the job rather
/// than looping, because a self-healing retry that can loop is not
/// self-healing.
const String kMsgResize = 'resize';

/// `[kMsgShutdown]` — worker should close its port and exit.
const String kMsgShutdown = 'shutdown';

/// `[kMsgConfigSlots, int requested]` — the pool asks the worker to configure
/// the PROCESS-global native slot cap. Broadcast to every ready worker on a
/// width change; a worker that boots later receives the value in its bootstrap
/// instead, so there is no window in which a fresh worker runs at the old cap.
const String kMsgConfigSlots = 'config_slots';

/// `[kMsgSlotsAck, int effective, int rec24, int rec61, int rec108, int memoryLimited]`
///
/// `effective` is the value the native layer actually adopted. The pool logs
/// any difference from the request, because a silently narrowed cap is the
/// exact defect class the live width change exists to remove.
///
/// The three trailing values are this machine's ADVISORY recommended widths
/// for the 24 MP / 61 MP / 108 MP resolution classes (ruling r-6), so the
/// host's settings UI can display them. They ride along on the ack rather than
/// having their own request because the UI isolate deliberately never opens
/// the dylib — only pool workers do — and these figures are constant for the
/// life of the process.
const String kMsgSlotsAck = 'slots_ack';

const String _kMsgExit = 'exit';

/// Signature of a worker entry point. Must be a top-level or static function.
///
/// The argument is
/// `[SendPort poolPort, String? libraryPath, int workerIndex,
///   int nativeSlotTarget]`.
///
/// The live width change widened this from 3 to 4 elements. Consumers MUST read index 3
/// with a length guard so a worker entry can still be driven by an older host
/// that sends the 3-element form.
typedef CeyxPoolWorkerEntry = void Function(List<Object?> bootstrap);

/// A pool of persistent decode workers.
///
/// One instance is enough for a process; [shared] is the one Halcyon installs
/// behind its `DngFullDecoder` seam.
///
/// Guarantees:
/// * at most [width] jobs execute at once (admission control — the pool paces
///   admissions, never arrivals; the consumer's pacer still owns delivery);
/// * a second submit of the same `(jobType, path, maxDim)` while one is in
///   flight attaches to the in-flight future instead of enqueuing a duplicate;
/// * a result whose job generation is older than [generation] is discarded
///   without materialising its payload;
/// * a worker that dies is respawned (up to [maxRespawns] times per session)
///   and its lost jobs fail with [CeyxPoolWorkerDiedException] — never a hung
///   future.
///
/// ## Decode-payload ownership
///
/// A [CeyxPoolJobType.decode] result crosses the port as a bare native ADDRESS
/// plus dimensions ([DngDecoderService.decodeIntoPointer], into either a
/// pre-acquired pool slot or the worker's own allocation); the ~97MB
/// RGBA buffer is never copied into the Dart heap. Between the worker's send
/// and the pool's handling of that message, NO Dart object owns the buffer.
/// The pool then takes ownership on exactly one of two mutually exclusive
/// branches of [_completeJob]:
/// * fresh generation → [_materialize] wraps it with `asTypedList(length)` as
///   an external view, arms the pool safety net (a Dart `Finalizer` that only
///   RETURNS the slot, never frees) and exposes `DngImage.releaseToPool` as the
///   explicit release;
/// * stale generation (soft cancel) → the slot is returned EXPLICITLY and no
///   safety net is ever attached.
/// Because the discard arm never materialises and the materialise arm never
/// returns on its own, a double return is impossible by construction rather
/// than by bookkeeping.
///
/// BOUNDED NATIVE LEAKS (documented on purpose; there is deliberately no
/// reaper — a reaper would need a registry of in-flight addresses, which is
/// the bookkeeping the two-branch design exists to avoid):
/// 1. `kMsgError`: payload is null, nothing crossed — the worker's own
///    `finally` already freed via `dng_free_result`. No leak.
/// 2. Worker death with a natively-completed but never-processed result: ONE
///    buffer, on the PROCESS-global native heap (isolates share it), leaks per
///    worker-death event. Worker deaths are already logged loudly via
///    [logger].
/// 3. [dispose] / shutdown with completed messages still queued: same class,
///    same bound (one buffer per queued completed decode).
///
/// RSS ATTRIBUTION NOTE (risk R-1): for identity-orientation photos the host
/// aliases this native-backed buffer into its payload objects, so bytes that
/// used to show up as Dart heap now show up as native allocation. That is
/// correct behaviour, not a leak — read future memory captures accordingly.
class CeyxDecodePool {
  CeyxDecodePool({
    int width = 2,
    String? libraryPath,
    CeyxPoolWorkerEntry entryPoint = ceyxDecodeWorkerMain,
    this.maxRespawns = 8,
  }) : _width = width < 1 ? 1 : width,
       _libraryPath = libraryPath,
       _entryPoint = entryPoint {
    _livePools.add(this);
    CeyxGpuShutdown.register(_waitQuiescent);
  }

  /// Process-wide instance used by host apps.
  static final CeyxDecodePool shared = CeyxDecodePool();

  /// True for the four EXIF orientations that swap width and height (5, 6, 7,
  /// 8). Small local copy of the same predicate `dng_decoder_service.dart`
  /// and the native `ceyx_orientation_transposes` keep — see that file's
  /// `_orientationTransposes` doc comment for why this is duplicated rather
  /// than shared.
  static bool _transposesOrientation(int exifOrientation) =>
      exifOrientation >= 5 && exifOrientation <= 8;

  /// Loud-log sink. Host apps replace this to route pool events into their own
  /// perf log; the default prints, because a silently narrowed pool is exactly
  /// the defect class this line exists to prevent.
  static void Function(String line) logger = _defaultLog;

  static void _defaultLog(String line) {
    // ignore: avoid_print
    print(line);
  }

  /// Discriminator gate: when this returns true, the pool times the
  /// main-isolate payload-landing step — `TransferableTypedData.materialize()`
  /// for a probe, the zero-copy native wrap for a decode — and emits a
  /// `pool.materialize|dur_us=..|bytes=..|type=..` line through [logger].
  /// A callback (not a bool) so hosts can bind it to their own perf-logging
  /// switch (e.g. Halcyon's `PerfLog.enabled`), which may flip after pool
  /// construction. Defaults to off: one function call of overhead per job,
  /// no Stopwatch, no string built.
  static bool Function() materializeTimingEnabled = _timingOff;

  static bool _timingOff() => false;

  /// Test-only seam for native ownership handling. When set, EVERY free the
  /// pool would perform routes here instead of into the dylib, and
  /// [_materialize] attaches no `NativeFinalizer` — so unit tests can drive
  /// the decode path with a fake (e.g. `calloc`-backed) address and no native
  /// library present.
  @visibleForTesting
  static void Function(int address)? debugNativeFree;

  /// the native buffer pool that owns every decode payload's RGBA buffer.
  ///
  /// The free list lives on THIS isolate (the pool's own), because that is
  /// where returns land; a native address is process-global but a Dart pool
  /// object is not.
  ///
  /// A pool is REQUIRED and `null` is no longer
  /// representable. Assignment remains supported so a test or a host can
  /// substitute a differently-sized or instrumented pool; it is not a way to
  /// switch the pooled route off. Every buffer this class hands out is either
  /// acquired from a slot or adopted into the pool on receipt, so "no pool" was
  /// never a coherent state — it was an unbounded leak: with the field null,
  /// the adoption call below was skipped, and both the wrap and free sites fell
  /// through without attaching any finalizer and without freeing, so every
  /// decode stranded one full-size buffer for the life of the process.
  static CeyxNativeBufferPool nativeBufferPool = CeyxNativeBufferPool.shared;

  /// Native decodes running outside every pool's job bookkeeping on this
  /// isolate: display-surface decodes and warm-up ([trackNativeWork]).
  static int _nativeWorkOutsidePools = 0;

  /// Every undisposed pool. They all share [nativeBufferPool], so each pool's
  /// [isQuiescent] must see every other pool's jobs.
  static final Set<CeyxDecodePool> _livePools = <CeyxDecodePool>{};

  /// Test-only: how many isolates this pool has spawned, ever. After warmup
  /// this must NOT grow per decode — that is the whole point of the pool.
  @visibleForTesting
  int debugIsolateSpawnCount = 0;

  /// Test-only: how many crash respawns have happened.
  @visibleForTesting
  int debugRespawnCount = 0;

  /// Test-only: how many results were dropped by generation gating.
  @visibleForTesting
  int debugDiscardCount = 0;

  /// Test-only: how many submits attached to an in-flight job.
  @visibleForTesting
  int debugCoalescedCount = 0;

  // --- pooled decode-into wiring ------------------------------------

  /// `'$path|$maxDim' -> required bytes`. Ints only, so a long session cannot
  /// grow this into a memory problem of its own; LRU-evicted at
  /// [_kSizeCacheLimit] entries.
  ///
  /// A value of [_kNoPooledRoute] means "this key has no pooled route" (the
  /// probe was unsupported or failed), which is cached exactly like a size so
  /// a permanently-unprobeable path costs one probe, not one per decode.
  final LinkedHashMap<String, int> _sizeCache = LinkedHashMap<String, int>();
  static const int _kSizeCacheLimit = 512;
  static const int _kNoPooledRoute = -1;

  /// `'$path|$maxDim' ->
  /// unoriented (width, height)`, populated ALONGSIDE [_sizeCache] (same key,
  /// same probe, same eviction) by [_probeSizeFor] — never a second probe.
  /// This is "the extent the caller already computed for its own capacity
  /// check" the plan's assertion compares against, so a transposing decode's
  /// consistency check no longer needs its own FFI round trip. Absent (no
  /// entry) whenever the size cache holds [_kNoPooledRoute] or nothing yet;
  /// a transposing decode in that state simply has nothing to verify against,
  /// same as before this cache existed.
  final LinkedHashMap<String, (int, int)> _extentCache =
      LinkedHashMap<String, (int, int)>();

  /// Dispatches per path, including retries. Keyed by path rather than request
  /// id because a retry deliberately REUSES its request id (that is what makes
  /// "exactly once" checkable at all).
  final Map<String, int> _dispatchCounts = <String, int>{};

  /// Test-only: how many `probeSize` jobs this pool has dispatched. The size
  /// cache's whole purpose is to keep this at one per `(path, maxDim)`.
  @visibleForTesting
  int debugProbeSizeCount = 0;

  /// Test-only override for "the dylib exports the decode-into pair".
  /// Null means "ask the library". Exists because a plugin unit test has no
  /// dylib to ask: tests whose fake workers never load the library pin it
  /// FALSE, and tests of the pooled route pin it TRUE.
  ///
  /// ONE override, matching the one real flag: the entries are format-agnostic
  /// and live in an always-compiled TU, so there is no build in which they are
  /// available for one format and absent for another. A format this build
  /// cannot decode is signalled by the PROBE returning no extent, which this
  /// pool already caches as "no pooled route".
  @visibleForTesting
  static bool? debugLibraryLoads;

  @visibleForTesting
  void debugSeedSizeCache(
    String path,
    int? maxDim,
    int bytes, [
    CeyxOutputFormat format = CeyxOutputFormat.rgba8,
  ]) => _sizeCache[_sizeKey(path, maxDim, format)] = bytes;

  /// Test-only read of the same cache THROUGH the real key function, so a
  /// cross-format collision is observable rather than hidden behind a
  /// hand-built key string that could drift from the production one.
  @visibleForTesting
  int? debugSizeCacheLookup(
    String path,
    int? maxDim, [
    CeyxOutputFormat format = CeyxOutputFormat.rgba8,
  ]) => _sizeCache[_sizeKey(path, maxDim, format)];

  /// Test-only view of the coalescing record key. Returned as [Object] because
  /// `_JobKey` is private; equality is all a caller can and should assert.
  @visibleForTesting
  Object debugJobKey(
    CeyxPoolJobType type,
    String path,
    int? maxDim,
    CeyxOutputFormat format, {
    int exifOrientation = 1,
  }) => (type, path, maxDim, exifOrientation, format);

  @visibleForTesting
  int? debugSizeCacheFor(
    String path,
    int? maxDim, [
    CeyxOutputFormat format = CeyxOutputFormat.rgba8,
  ]) => _sizeCache[_sizeKey(path, maxDim, format)];

  @visibleForTesting
  int debugDispatchCountFor(String path) => _dispatchCounts[path] ?? 0;

  /// Test-only: how many times `_pump()` was
  /// called while an OUTER `_pump()` call was already on the stack (derived
  /// from the same `_pumping` flag the re-entrancy guard reads, not a second
  /// independent signal). Must stay 0 — the guard's whole job is to make sure
  /// the reentrant body never runs, not merely to bound how deep it goes if
  /// it did.
  @visibleForTesting
  int debugNestedPumpEntries = 0;

  final String? _libraryPath;
  final CeyxPoolWorkerEntry _entryPoint;

  /// Total crash respawns allowed before the pool runs narrower on purpose.
  final int maxRespawns;

  int _width;

  // the value most recently pushed to the PROCESS-global native
  // slot cap, and the last effective value a worker reported back. Seeded to 0
  // ("nothing pushed yet") rather than to a width, so the first `width`
  // assignment always broadcasts even when it assigns the current default.
  int _nativeSlotTarget = 0;
  int? _lastNativeSlotEffective;

  // ADVISORY recommended widths for the 24/61/108 MP classes (ruling r-6),
  // reported by a worker on its slot ack. Null until a worker with a
  // supporting dylib has answered. Display only — never a clamp.
  List<int>? _nativeRecommendations;

  // Slots that actually run at once for the default 61 MP frame once free
  // device memory is taken into account, reported on the same ack. Display
  // only — never a clamp. Null until a worker has answered.
  int? _nativeMemoryLimitedSlots;

  int _generation = 0;
  int _nextRequestId = 1;
  bool _disposed = false;
  bool _respawnCapped = false;
  bool _libraryUnavailable = false;
  bool _pumping = false;

  final List<_PoolWorker> _workers = [];
  final List<_PoolJob> _queue = [];
  final Map<_JobKey, _PoolJob> _byKey = {};
  final Map<int, _PoolJob> _byRequestId = {};

  /// Live worker slots (ready or still booting).
  int get workerCount => _workers.length;

  /// Jobs handed to a worker and not yet answered.
  int get inFlightCount => _byRequestId.length;

  /// Jobs admitted-but-not-yet-dispatched.
  int get queuedCount => _queue.length;

  /// True ONLY when no native decode is in flight anywhere this isolate can
  /// see and no buffer-pool acquirer is waiting.
  ///
  /// This is the trigger source for the idle shrink, whose native funnel
  /// releases arena regions and deletes every lane's parameter cache. A false
  /// "quiescent" while any native decode runs is therefore a use-after-free,
  /// so it answers false on every state that is not provably empty:
  ///
  /// * the jobs of THIS pool and of every other live pool (they all share
  ///   [nativeBufferPool]): [_byKey] first — between the `await` on the size
  ///   probe and the `_queue.add` a decode job lives in `_byKey` alone — then
  ///   [_queue] / [_byRequestId] / a worker's `currentJob`, redundant with
  ///   `_byKey` by construction and kept because being wrong is a crash.
  /// * native work outside every pool: display-surface decodes and warm-up,
  ///   counted by [trackNativeWork].
  /// * the buffer pool's waiters — a queued acquirer means capacity is already
  ///   spoken for; shrinking under it would free what someone is blocked on.
  ///
  /// Checked-out buffers do NOT count. A checked-out buffer has no writer once
  /// its job completed (see [_completeJob]; the `DngImage` only reads it), and
  /// the shrink frees idle-list buffers only, which have no writer at all. The
  /// exit-time GPU release still waits for checkouts ([_drainedForExit]).
  ///
  /// The synchronous `DngDecoderService.decode` is not counted: on this
  /// isolate no timer can fire while it runs, and on another isolate a Dart
  /// counter would be invisible here.
  ///
  /// A disposed pool with nothing outstanding IS quiescent.
  bool get isQuiescent {
    if (_nativeWorkOutsidePools > 0) return false;
    if (!_hasNoJobs) return false;
    for (final pool in _livePools) {
      if (!pool._hasNoJobs) return false;
    }
    return !nativeBufferPool.hasWaiters;
  }

  bool get _hasNoJobs {
    if (_byKey.isNotEmpty) return false;
    if (_queue.isNotEmpty) return false;
    if (_byRequestId.isNotEmpty) return false;
    for (final worker in _workers) {
      if (worker.currentJob != null) return false;
    }
    return true;
  }

  /// The exit-time GPU release's precondition: quiescent AND nothing checked
  /// out, so no image still reads memory the release tears down.
  bool get _drainedForExit =>
      isQuiescent && !nativeBufferPool.hasOutstandingCheckouts;

  /// Runs [work] — a native decode that bypasses every pool's jobs, such as a
  /// display-surface decode or warm-up — counted as in flight, so the idle
  /// release never runs under it and its end starts the quiet window.
  ///
  /// Called on [shared] by production code so the shared pool, and with it
  /// the idle-release policy, exists even in a host that never submits.
  Future<T> trackNativeWork<T>(Future<T> Function() work) async {
    _nativeWorkOutsidePools++;
    _noteAllPools();
    _ensureShrinkPolicy();
    try {
      return await work();
    } finally {
      _nativeWorkOutsidePools--;
      _noteAllPools();
      _ensureShrinkPolicy();
    }
  }

  static void _noteAllPools() {
    for (final pool in _livePools) {
      pool._noteQuiescenceMayHaveChanged();
    }
  }

  /// Completes true once [isQuiescent] holds, false when [bound] elapses first.
  /// The exit-time GPU release's precondition (`CeyxGpuShutdown`).
  Future<bool> _waitQuiescent(Duration bound) async {
    if (_drainedForExit) return true;
    final done = Completer<bool>();
    void check() {
      if (_drainedForExit && !done.isCompleted) done.complete(true);
    }

    // A checkout change no longer moves [isQuiescent], so it is heard on its
    // own stream; job-side edges arrive on [quiescenceChanges], whose listener
    // also installs the buffer pool's checkout hook.
    final edges = quiescenceChanges.listen((_) => check());
    final checkouts = _checkoutChanges.stream.listen((_) => check());
    final timer = Timer(bound, () {
      if (!done.isCompleted) done.complete(false);
    });
    final reached = await done.future;
    timer.cancel();
    await edges.cancel();
    await checkouts.cancel();
    return reached;
  }

  final StreamController<void> _checkoutChanges =
      StreamController<void>.broadcast();

  void _onBufferCheckoutChange() {
    _noteQuiescenceMayHaveChanged();
    _checkoutChanges.add(null);
  }

  /// Broadcast notification of [isQuiescent] TRANSITIONS, the seam the idle
  /// shrink timer consumes: `true` = became quiescent (start the 5s timer),
  /// `false` = left quiescence (cancel it).
  ///
  /// No initial event is emitted — read [isQuiescent] once on subscribe.
  /// Consumers MUST re-read [isQuiescent] before acting on a `true` event:
  /// the event says "was quiescent when observed", and the timer they arm
  /// fires seconds later.
  ///
  /// Edges are observed from every site that changes the answer: this and
  /// every other live pool's job bookkeeping, [trackNativeWork], and the
  /// buffer pool's checkout hook (waiters; the exit drain also listens to it
  /// for checkouts). The buffer hook is installed on first listener and
  /// removed on last cancel, so a pool nobody watches costs nothing.
  Stream<bool> get quiescenceChanges => _quiescenceController.stream;

  late final StreamController<bool> _quiescenceController =
      StreamController<bool>.broadcast(
        onListen: _attachQuiescenceWatch,
        onCancel: _detachQuiescenceWatch,
      );

  /// Last value PUBLISHED on [quiescenceChanges]; seeded from the live
  /// predicate on subscribe so the first emission is a real transition rather
  /// than an echo of the current state.
  bool? _lastPublishedQuiescence;
  bool _quiescenceNoteScheduled = false;
  CeyxNativeBufferPool? _watchedBufferPool;

  /// The default idle-shrink policy for whatever buffer pool this decode pool
  /// is currently using, and the reason a host app needs no wiring at all.
  ///
  /// OWNERSHIP: this decode pool owns the policy and the subscription that
  /// feeds it. Nothing else may cancel that subscription — cancelling the last
  /// listener is what uninstalls the buffer pool's checkout hook, and a policy
  /// left alive without that hook would stop seeing buffers RETURNED outside a
  /// decode and could arm a shrink against live memory. Both are torn down
  /// together, in [dispose] or when the buffer pool is swapped.
  ///
  /// ACTIVATION is a property of CONFIGURATION, not of identity: a policy is
  /// created only for a buffer pool whose `idleFloor < maxBuffers`, i.e. one
  /// that was actually built to shrink. `CeyxNativeBufferPool.shared` is (per
  /// the deliberate ruling) the only such pool in production, while the
  /// default constructor leaves `idleFloor == maxBuffers`. That is deliberate
  /// on two counts: a pool that cannot shrink never arms a pointless timer,
  /// and the whole existing test suite — which builds its own pools — keeps
  /// running with no live timer and no behaviour change.
  ///
  /// BINDING happens on first submit rather than in the constructor, because
  /// [nativeBufferPool] is a static the host assigns AFTER constructing the
  /// pool; binding at construction would capture null forever. A later swap of
  /// [nativeBufferPool] is honoured — the old policy is disposed and a new one
  /// built against the new pool.
  @visibleForTesting
  CeyxPoolShrinkPolicy? get debugShrinkPolicy => _shrinkPolicy;

  /// Test-only: the timer factory handed to every shrink policy this class
  /// builds, so a test fires the quiet window instead of waiting through it.
  @visibleForTesting
  static PoolShrinkTimerFactory? debugShrinkTimerFactory;

  CeyxPoolShrinkPolicy? _shrinkPolicy;
  CeyxNativeBufferPool? _shrinkPolicyPool;
  StreamSubscription<bool>? _shrinkSubscription;

  void _ensureShrinkPolicy() {
    final buffers = nativeBufferPool;
    if (identical(buffers, _shrinkPolicyPool)) return;
    _teardownShrinkPolicy();
    if (buffers.idleFloor >= buffers.maxBuffers) return;
    _shrinkPolicyPool = buffers;
    final policy = CeyxPoolShrinkPolicy(
      buffers,
      // The policy re-confirms synchronously at fire time. It reads THIS
      // getter rather than trusting the last edge it was handed, so a dropped
      // notification degrades into "no shrink", never into "shrink anyway".
      isQuiescentNow: () => isQuiescent,
      timerFactory: debugShrinkTimerFactory,
    );
    _shrinkPolicy = policy;
    _shrinkSubscription = quiescenceChanges.listen(policy.onQuiescenceChanged);
    // The stream is transition-only and emits nothing on subscribe, so the
    // policy is handed the current level once, here.
    policy.onQuiescenceChanged(isQuiescent);
  }

  void _teardownShrinkPolicy() {
    unawaited(_shrinkSubscription?.cancel());
    _shrinkSubscription = null;
    _shrinkPolicy?.dispose();
    _shrinkPolicy = null;
    _shrinkPolicyPool = null;
  }

  /// Host hint that a large release just happened (memory reclaim):
  /// runs the idle funnel after >= 1 s of decode quiescence (any decode cancels
  /// it, grow lockout kept). No-op for a buffer pool built not to shrink.
  void requestReclaim() {
    _ensureShrinkPolicy();
    _shrinkPolicy?.requestReclaim();
  }

  void _attachQuiescenceWatch() {
    _lastPublishedQuiescence = isQuiescent;
    final buffers = nativeBufferPool;
    _watchedBufferPool = buffers;
    buffers.onCheckoutChange = _onBufferCheckoutChange;
  }

  void _detachQuiescenceWatch() {
    final watched = _watchedBufferPool;
    if (watched != null &&
        watched.onCheckoutChange == _onBufferCheckoutChange) {
      watched.onCheckoutChange = null;
    }
    _watchedBufferPool = null;
    _lastPublishedQuiescence = null;
  }

  /// Called from every site that can change the answer. Coalesced onto a
  /// microtask so a burst of bookkeeping (release, remove, dispatch) publishes
  /// ONE edge computed from the settled state, not an intermediate one — the
  /// intermediate states of `_completeJob` in particular pass through
  /// "everything empty" before the next job is dispatched.
  void _noteQuiescenceMayHaveChanged() {
    if (_quiescenceNoteScheduled) return;
    if (!_quiescenceController.hasListener) return;
    _quiescenceNoteScheduled = true;
    scheduleMicrotask(() {
      _quiescenceNoteScheduled = false;
      if (_quiescenceController.isClosed) return;
      if (!_quiescenceController.hasListener) return;
      final now = isQuiescent;
      if (now == _lastPublishedQuiescence) return;
      _lastPublishedQuiescence = now;
      _quiescenceController.add(now);
    });
  }

  /// The current generation. Results from older generations are discarded.
  int get generation => _generation;

  /// How many jobs may execute at once.
  int get width => _width;

  /// Widening spawns lazily on the next dispatch. NARROWING never pre-empts:
  /// no native decode is cancellable, so surplus workers are asked to shut
  /// down and leave after their current job — the same rule `DecodeLane.width`
  /// already follows.
  ///
  /// the SAME number is pushed to the native slot cap. The two are
  /// assigned together and are deliberately NOT exposed as independent knobs,
  /// so the host's setting cannot reach one layer and miss the other — which
  /// is precisely the defect this item fixes (N Dart workers contending for a
  /// hardcoded 4 native slots).
  set width(int value) {
    _width = value < 1 ? 1 : value;
    _setNativeSlotTarget(_width);
    _retireSurplus();
    _pump();
  }

  /// The value most recently pushed to the native slot cap. Always equal to
  /// [width] once a width has been assigned; exposed for assertions and logs.
  int get nativeSlotTarget => _nativeSlotTarget;

  /// The effective cap the native layer reported, or null before the first ack
  /// (no worker has loaded the library yet). A value below [nativeSlotTarget]
  /// means the dylib bounded the request, which is logged loudly.
  int? get lastNativeSlotEffective => _lastNativeSlotEffective;

  /// This machine's ADVISORY recommended decode widths for the 24 MP / 61 MP /
  /// 108 MP resolution classes, in that order. Null until a worker has
  /// reported them.
  ///
  /// Ruling r-6: for DISPLAY ONLY. No code path may clamp the user's setting
  /// against these values.
  List<int>? get nativeRecommendations => _nativeRecommendations == null
      ? null
      : List<int>.unmodifiable(_nativeRecommendations!);

  /// Slots that actually run at once for the default 61 MP frame (the
  /// configured width limited by free device memory; further decodes queue).
  /// Null until a worker has reported. DISPLAY ONLY: the user's setting is
  /// never clamped by it.
  int? get nativeMemoryLimitedSlots => _nativeMemoryLimitedSlots;

  void _setNativeSlotTarget(int value) {
    if (value == _nativeSlotTarget) return;
    _nativeSlotTarget = value;
    for (final w in _workers) {
      if (w.ready && !w.dead) {
        w.sendPort?.send(<Object?>[kMsgConfigSlots, _nativeSlotTarget]);
      }
    }
  }

  /// Bumps the generation; every job submitted before this call is discarded
  /// when it lands. Cheap, synchronous, and the ONLY cancellation there is —
  /// hard native cancel is deliberately out of scope.
  int bumpGeneration() {
    _generation++;
    return _generation;
  }

  /// Submits [type] for [path]. See the class doc for the guarantees.
  ///
  /// [generation] defaults to the pool's current generation (i.e. "do not
  /// cancel me"), which is what callers that do their own post-hoc window
  /// re-check want.
  Future<CeyxPoolOutcome<Object?>> submit(
    CeyxPoolJobType type,
    String path, {
    int? maxDim,
    int? generation,
    int exifOrientation = 1,
    CeyxOutputFormat format = CeyxOutputFormat.rgba8,
  }) {
    if (_disposed || CeyxGpuShutdown.isClosing) {
      return Future.error(
        CeyxPoolUnavailableException(
          _disposed ? 'pool disposed' : 'app closing',
        ),
        StackTrace.current,
      );
    }
    CeyxGpuShutdown.ensureInstalled();
    final gen = generation ?? _generation;
    // exifOrientation is part of the identity: an unoriented submit must not
    // coalesce onto an in-flight oriented job (it would receive already
    // rotated pixels while its DecodedRgba defaults appliedOrientation to 1,
    // and the host would rotate a second time).
    final key = (type, path, maxDim, exifOrientation, format);
    final existing = _byKey[key];
    if (existing != null) {
      debugCoalescedCount++;
      // A newer submit refreshes the generation so the in-flight work is not
      // discarded on arrival just because an older requester lost interest.
      if (gen > existing.generation) existing.generation = gen;
      existing.holders++;
      return _holderFuture(existing);
    }
    final job = _PoolJob(
      key: key,
      type: type,
      path: path,
      maxDim: maxDim,
      generation: gen,
      exifOrientation: exifOrientation,
      format: format,
    );
    _byKey[key] = job;
    // Admission leaves quiescence for every live pool (they share one buffer
    // pool), so this note is what cancels a pending shrink timer.
    // `_ensureShrinkPolicy` runs AFTER it, so a policy created on the very
    // first submit is handed `false` as its opening level rather than arming
    // a window this job is about to break.
    _noteAllPools();
    _ensureShrinkPolicy();
    if (type == CeyxPoolJobType.decode && _pooledRouteEnabled) {
      // the slot is acquired HERE, on the pool's own isolate, because
      // that is where CeyxNativeBufferPool's free list lives. Preparation is
      // asynchronous (a probe may have to run first), so the job is registered
      // in `_byKey` above BEFORE the await — a concurrent submit for the same
      // key must coalesce onto it rather than start a second probe.
      unawaited(_prepareAndEnqueue(job));
    } else {
      _queue.add(job);
      _pump();
    }
    return _holderFuture(job);
  }

  /// One submitter's view of [job]'s outcome. Coalesced decode submitters
  /// share one slot, so each gets its OWN [DngImage] handle over the same
  /// pixels, and the slot goes back only when the LAST holder releases.
  /// [_PoolJob.holders] is final by the time this runs: the job leaves
  /// `_byKey` before it completes, so no submit can join it afterwards.
  Future<CeyxPoolOutcome<Object?>> _holderFuture(_PoolJob job) {
    if (job.type != CeyxPoolJobType.decode) return job.completer.future;
    return job.completer.future.then((outcome) {
      final frame = outcome.value;
      if (job.holders == 1 || frame is! DngImage) return outcome;
      return CeyxPoolOutcome<Object?>.value(
        DngImage(
          rgbaData: frame.rgbaData,
          width: frame.width,
          height: frame.height,
          decodeMs: frame.decodeMs,
          processMs: frame.processMs,
          nativeAddress: frame.nativeAddress,
          onReleaseToPool: () {
            if (--job.holders == 0) frame.releaseToPool();
          },
          appliedOrientation: frame.appliedOrientation,
        ),
        outcome.generation,
      );
    });
  }

  /// Whether a decode may take the pooled decode-into route: the native
  /// library must load on the pool's isolate. That a pool exists to take a
  /// slot from is a type-level guarantee by construction, not a runtime check.
  ///
  /// Deliberately NOT per-path. The entries are format-agnostic, so there is
  /// nothing to ask about a path here; a format this build cannot decode is
  /// discovered by the PROBE (which answers no extent) and cached as "no
  /// pooled route", so the slot is never acquired in the first place.
  bool get _pooledRouteEnabled => debugLibraryLoads ?? _libraryLoads();

  /// Whether the native library loads on the pool's isolate, resolved once.
  ///
  /// A failure to open the library is NOT rethrown here (unlike
  /// [_freeBindings], where a missing free symbol would mean a permanent
  /// leak): a library that cannot load leaves the pooled route unreachable.
  bool _libraryLoads() {
    final cached = _libraryLoadsCache;
    if (cached != null) return cached;
    bool resolved;
    try {
      _freeBindings;
      resolved = true;
    } catch (e) {
      logger('pool|LIBRARY_UNAVAILABLE|$e');
      resolved = false;
    }
    _libraryLoadsCache = resolved;
    return resolved;
  }

  bool? _libraryLoadsCache;

  /// learn the output extent (probing once per
  /// `(path, maxDim)`), acquire a slot of that size, then enqueue the job.
  ///
  /// Any failure degrades to the self-allocating adoption sink rather than
  /// failing the decode: this whole path is an optimisation, and a photo that
  /// will not probe must still open.
  Future<void> _prepareAndEnqueue(_PoolJob job) async {
    // Past-hang guard: a job between here and the `_queue.add` below
    // lives in `_byKey` ALONE. `_byKey` is a coalescing index, not a failure
    // index — neither [dispose] nor [_failQueuedForNoCapacity] walks it — so a
    // job parked on `nativeBufferPool.acquire` (which waits without a timeout,
    // by design) was reachable by NO failure path and its future could never
    // complete. This set is what makes that window answerable.
    _preparing.add(job);
    try {
      await _prepareAndEnqueueInner(job);
    } finally {
      _preparing.remove(job);
    }
  }

  /// Jobs inside [_prepareAndEnqueue]'s await window. See that method.
  final Set<_PoolJob> _preparing = <_PoolJob>{};

  Future<void> _prepareAndEnqueueInner(_PoolJob job) async {
    try {
      var bytes = _sizeCache[_sizeKey(job.path, job.maxDim, job.format)];
      if (bytes == null) {
        bytes = await _probeSizeFor(job.path, job.maxDim, job.format);
        if (_disposed || job.completer.isCompleted) return;
      }
      if (bytes != null && bytes > 0) {
        job.slot = await nativeBufferPool.acquire(bytes);
        if (_disposed || job.completer.isCompleted) {
          // Raced with dispose/cancel while awaiting: return the slot rather
          // than stranding it checked out forever.
          _releaseSlot(job);
          return;
        }
      }
      // The same probe
      // that sized the slot above already learned the unoriented extent —
      // hand it to the job so `_dispatch` can forward it to the worker's
      // consistency assertion, with no second probe. Only meaningful for a
      // transposing request; a non-transposing/identity job never verifies
      // against it.
      if (_transposesOrientation(job.exifOrientation)) {
        final extent = _extentCache[_sizeKey(job.path, job.maxDim, job.format)];
        if (extent != null) {
          job.probedWidth = extent.$1;
          job.probedHeight = extent.$2;
        }
      }
    } catch (e) {
      // Probe or acquire blew up. Drop the slot idea and take the old route.
      logger('pool|POOLED_PREPARE_FAILED|${job.path}|$e');
      _releaseSlot(job);
    }
    if (_disposed || job.completer.isCompleted) {
      _releaseSlot(job);
      return;
    }
    _queue.add(job);
    _pump();
  }

  /// Dispatches ONE `probeSize` job and caches its answer. Returns null when
  /// the extent is not knowable, which is itself cached (as [_kNoPooledRoute])
  /// so an unprobeable path costs one probe for the session, not one per
  /// decode.
  Future<int?> _probeSizeFor(
    String path,
    int? maxDim,
    CeyxOutputFormat format,
  ) async {
    final key = _sizeKey(path, maxDim, format);
    debugProbeSizeCount++;
    final probe = _PoolJob(
      key: (CeyxPoolJobType.probeSize, path, maxDim, 1, format),
      type: CeyxPoolJobType.probeSize,
      path: path,
      maxDim: maxDim,
      generation: _generation,
      format: format,
    );
    _byKey[probe.key] = probe;
    _queue.add(probe);
    _pump();

    final CeyxPoolOutcome<Object?> outcome;
    try {
      outcome = await probe.completer.future;
    } catch (e) {
      logger('pool|PROBE_SIZE_FAILED|$path|$e');
      _putSizeCache(key, _kNoPooledRoute);
      return null;
    }
    final size = outcome.value;
    if (size is! List<Object?> || size.length < 2) {
      _putSizeCache(key, _kNoPooledRoute);
      return null;
    }
    final width = size[0] as int;
    final height = size[1] as int;
    if (width <= 0 || height <= 0 || width * height > _kMaxProbedPixels) {
      // Non-positive: this build has no decoder for the format, or the probe
      // failed. Above the ceiling: the answer cannot describe a real image, so
      // it is the same "no pooled route" state rather than an allocation
      // request — a probe answer is untrusted input, and turning an implausible
      // one into a malloc asked the allocator for 844 TB (found by an
      // independent gate; the failing allocation is real latency on the decode
      // path, and the photo then opens through the degraded route anyway).
      _putSizeCache(key, _kNoPooledRoute);
      return null;
    }
    // Compute the size for the format actually requested with THE CONTRACT'S
    // sizing function, never open-coded arithmetic — under
    // yuv420 an under-allocation is a heap overrun, not a miscount.
    final bytes = ceyxOutputFormatByteCount(format, width, height);
    _putSizeCache(key, bytes, extent: (width, height));
    return bytes;
  }

  /// Upper bound on a probed extent, MIRRORING the in-repo source of truth
  /// `kRawMaxPixelCount` (native/include/raw_gpu_pipeline.h) rather than
  /// inventing a second policy — the same mirroring pattern
  /// `dng_decoder_service.dart` uses for `_orientationTransposes` vs
  /// `ceyx_orient.h`. If that constant changes, change this one with it.
  static const int _kMaxProbedPixels = 268435456;

  // the format is PART OF THIS KEY. Without it an rgba8 and a
  // yuv420 request for the same path+maxDim collide SILENTLY and the second
  // is served the first's byte count — a 1.5 B/px figure handed to an rgba8
  // decode overflows the slot. The red-first test in output_format_threading_test.dart
  // is the red-first proof; all four call sites move together, because
  // leaving one behind reproduces the collision on a narrower path.
  static String _sizeKey(String path, int? maxDim, CeyxOutputFormat format) =>
      '$path|$maxDim|${format.name}';

  /// [extent] is the same probe's unoriented (width, height), cached in
  /// [_extentCache] under the identical key/eviction discipline as
  /// [_sizeCache] — omitted (and any stale entry removed) whenever [bytes] is
  /// [_kNoPooledRoute], since there is nothing to verify against there.
  void _putSizeCache(String key, int bytes, {(int, int)? extent}) {
    _sizeCache.remove(key);
    _sizeCache[key] = bytes;
    while (_sizeCache.length > _kSizeCacheLimit) {
      // LinkedHashMap iterates in insertion order, and the re-insert above
      // makes "first" the least recently written — LRU without a second
      // structure to keep in sync.
      _sizeCache.remove(_sizeCache.keys.first);
    }
    _extentCache.remove(key);
    if (extent != null && bytes != _kNoPooledRoute) {
      _extentCache[key] = extent;
      while (_extentCache.length > _kSizeCacheLimit) {
        _extentCache.remove(_extentCache.keys.first);
      }
    }
  }

  /// Returns [job]'s slot to the buffer pool, if it still holds one.
  void _releaseSlot(_PoolJob job) {
    final slot = job.slot;
    if (slot == null) return;
    job.slot = null;
    nativeBufferPool.release(slot);
  }

  /// Convenience wrapper: full decode, throwing on discard so the caller gets
  /// a [DngImage] or an exception, never an outcome wrapper. The frame is a
  /// pool-slot view; call [DngImage.releaseToPool] when done with it.
  Future<DngImage> decode(
    String path, {
    int? maxDim,
    int? generation,
    int exifOrientation = 1,
    // ceyx's default NEVER changes. A host that wants yuv420 asks for
    // it explicitly (Halcyon flips its own default on its own side).
    CeyxOutputFormat format = CeyxOutputFormat.rgba8,
  }) async {
    final outcome = await submit(
      CeyxPoolJobType.decode,
      path,
      maxDim: maxDim,
      generation: generation,
      exifOrientation: exifOrientation,
      format: format,
    );
    if (outcome.discarded) {
      throw CeyxPoolDiscardedException(outcome.generation, _generation);
    }
    return outcome.value! as DngImage;
  }

  /// Convenience wrapper: embedded preview JPEG, or null when there is none.
  /// A discarded probe also returns null (there is nothing to show anyway).
  Future<Uint8List?> probePreviewJpeg(String path, {int? generation}) async {
    final outcome = await submit(
      CeyxPoolJobType.probe,
      path,
      generation: generation,
    );
    if (outcome.discarded) return null;
    return outcome.value as Uint8List?;
  }

  /// encodes an RGBA8 frame that already lives in native memory at
  /// [rgbaAddress] as a baseline JPEG, dispatched to an ALREADY-RUNNING pool
  /// worker (no per-call isolate spawn, no `malloc`+copy of the pixels — the
  /// worker calls the jpeg binding on `Pointer.fromAddress(rgbaAddress)`
  /// directly).
  ///
  /// Unlike [submit], encode jobs are NOT subject to generation-based soft
  /// cancellation: [CeyxPoolJobType.decode]'s generation gate exists to drop
  /// superseded navigation results, which has no meaning for an encode a
  /// caller is actively awaiting. An encode job therefore always delivers its
  /// value or its error, never a [CeyxPoolOutcome.discarded]. It is also never
  /// coalesced with another submission (each call encodes a distinct buffer).
  ///
  /// Throws a `CeyxEncodeException`/`ArgumentError` mirroring the
  /// worker's own validation — identical to [CeyxEncodeService]'s existing
  /// throw contract, so a caller's existing fallback policy applies unchanged.
  Future<Uint8List> submitEncode({
    required int rgbaAddress,
    required int width,
    required int height,
    required int quality,
  }) {
    if (_disposed || CeyxGpuShutdown.isClosing) {
      return Future.error(
        CeyxPoolUnavailableException(
          _disposed ? 'pool disposed' : 'app closing',
        ),
        StackTrace.current,
      );
    }
    CeyxGpuShutdown.ensureInstalled();
    final job = _PoolJob(
      // written OUT, not defaulted — an encode always operates on an
      // already-materialised RGBA8 buffer, and stating it is what makes that
      // fact reviewable at the site.
      key: (
        CeyxPoolJobType.encode,
        'encode:${_nextEncodeKey++}',
        null,
        1,
        CeyxOutputFormat.rgba8,
      ),
      type: CeyxPoolJobType.encode,
      path: '',
      maxDim: null,
      generation: _generation,
      encodeArgs: <Object?>[rgbaAddress, width, height, quality],
    );
    _byKey[job.key] = job;
    _queue.add(job);
    _pump();
    return job.completer.future.then((outcome) => outcome.value! as Uint8List);
  }

  // Synthetic per-call discriminator so every encode submission gets its own
  // `_byKey` entry — encode jobs must never coalesce (each call targets a
  // distinct native buffer, unlike a decode's `(type, path, maxDim)` key).
  int _nextEncodeKey = 0;

  /// Direct-encode contract: encodes a PLANAR 4:2:0 frame that
  /// already lives in native memory at [srcAddress] as a baseline JPEG,
  /// without the yuv420->rgba8 materialise step [submitEncode] would need.
  ///
  /// [srcCapacity] is the real allocation size at [srcAddress] (may exceed
  /// the tight `ceyxOutputFormatByteCount(yuv420, ...)` figure for a
  /// pool-slot-backed buffer); it rides the wire so the native side's
  /// `kCeyxEncodeErrBadBufferSize` check sees the ACTUAL allocation, not a
  /// recomputed guess that could be wrong for a padded slot.
  ///
  /// Same non-cancellable, non-coalesced contract as [submitEncode].
  Future<Uint8List> submitEncodeYuv420({
    required int srcAddress,
    required int srcCapacity,
    required int width,
    required int height,
    required int quality,
  }) {
    if (_disposed || CeyxGpuShutdown.isClosing) {
      return Future.error(
        CeyxPoolUnavailableException(
          _disposed ? 'pool disposed' : 'app closing',
        ),
        StackTrace.current,
      );
    }
    CeyxGpuShutdown.ensureInstalled();
    final job = _PoolJob(
      key: (
        CeyxPoolJobType.encode,
        'encode-yuv420:${_nextEncodeKey++}',
        null,
        1,
        CeyxOutputFormat.yuv420,
      ),
      type: CeyxPoolJobType.encode,
      path: '',
      maxDim: null,
      generation: _generation,
      // Trailing 'yuv420' tag disambiguates this 6-element shape from
      // submitEncode's 4-element [rgbaAddress, width, height, quality] on the
      // worker side (see _encodeOnPoolWorker).
      encodeArgs: <Object?>[
        srcAddress,
        srcCapacity,
        width,
        height,
        quality,
        'yuv420',
      ],
    );
    _byKey[job.key] = job;
    _queue.add(job);
    _pump();
    return job.completer.future.then((outcome) => outcome.value! as Uint8List);
  }

  /// Stops every worker. In-flight jobs fail rather than hang.
  Future<void> dispose() async {
    _disposed = true;
    _livePools.remove(this);
    CeyxGpuShutdown.unregister(_waitQuiescent);
    for (final worker in List<_PoolWorker>.from(_workers)) {
      _shutdown(worker);
    }
    _workers.clear();
    // `_preparing` FIRST: those jobs are parked on an untimed
    // `nativeBufferPool.acquire` and appear in no other collection, so leaving
    // them out is exactly the eternal-pending-future defect this guard
    // removes. Their own post-await guard sees `isCompleted` and returns the
    // slot if one lands after this point.
    final lost = List<_PoolJob>.from(_preparing)
      ..addAll(_byRequestId.values)
      ..addAll(_queue);
    _preparing.clear();
    _queue.clear();
    _byRequestId.clear();
    for (final job in lost) {
      _byKey.remove(job.key);
      // a job dying with a slot still checked out would strand that slot
      // for the pool's lifetime. Its payload never landed, so nothing is
      // reading the memory and returning it here is safe.
      _releaseSlot(job);
      job.completeError(CeyxPoolUnavailableException('pool disposed'));
    }
    // Policy first: it must not outlive the checkout hook it depends on.
    _teardownShrinkPolicy();
    // The watch is torn down rather than notified: every job above was failed
    // and every slot returned, so a disposed pool is trivially quiescent and
    // an edge nobody can act on is noise.
    _detachQuiescenceWatch();
    if (!_quiescenceController.isClosed) await _quiescenceController.close();
  }

  // --- internals ---------------------------------------------------------

  void _pump() {
    if (_disposed) return;
    // RE-ENTRANCY GUARD. `_pump` is entered from
    // several event paths and calls helpers that may want to pump again; a
    // cycle among them recursed until the UI isolate threw StackOverflowError.
    // The cycle itself is broken below (`_failQueuedForNoCapacity` no longer
    // calls back into `_pump`), but this guard makes the whole FAMILY of such
    // cycles impossible rather than just the one instance that was found:
    // the outer loop is still running and will observe whatever the inner
    // call changed.
    //
    // `reentered` reads the SAME `_pumping` flag the guard itself uses (one
    // piece of state, two readers) so the test-only counter below can never
    // disagree with what the guard actually saw.
    final reentered = _pumping;
    if (reentered) debugNestedPumpEntries++;
    if (reentered) return;
    _pumping = true;
    try {
      while (_queue.isNotEmpty) {
        final worker = _idleReadyWorker();
        if (worker == null) {
          _maybeSpawn();
          return;
        }
        _dispatch(worker, _queue.removeAt(0));
      }
    } finally {
      _pumping = false;
    }
    // Every completion, worker loss and enqueue path funnels through `_pump`,
    // so noting here covers the whole family without decorating each site.
    // The note is microtask-coalesced, so a nested pump costs nothing.
    _noteAllPools();
  }

  _PoolWorker? _idleReadyWorker() {
    for (final w in _workers) {
      if (w.ready && !w.retiring && w.currentJob == null) return w;
    }
    return null;
  }

  void _maybeSpawn() {
    // Reached only with a non-empty queue and no idle worker. Each early
    // return below therefore means "this queue cannot be served by growing",
    // and must either leave the queue to a busy worker's completion or fail
    // it -- never ask `_pump` to try again, which is what recursed.
    if (_respawnCapped) {
      _failQueuedForNoCapacity('respawn cap reached');
      return;
    }
    if (_libraryUnavailable) {
      // A worker already reported that the dylib will not load. Spawning
      // another would repeat the failed load once per submit forever (the
      // same defect shape as the re-entrancy cycle, one level up).
      _failQueuedForNoCapacity('native library unavailable');
      return;
    }
    final live = _workers.where((w) => !w.retiring && !w.dead).length;
    if (live >= _width) return;
    if (_workers.any((w) => !w.ready && !w.dead)) {
      // A worker is already booting; it will pick the queue up when ready.
      return;
    }
    _spawn(_workers.length);
  }

  void _spawn(int index) {
    final worker = _PoolWorker(index);
    _workers.add(worker);
    worker.responses = ReceivePort('ceyx-pool-$index');
    worker.responses.listen((msg) => _onWorkerMessage(worker, msg));
    debugIsolateSpawnCount++;
    Isolate.spawn(
          _entryPoint,
          // the native slot target travels in the bootstrap so a
          // worker spawned AFTER a width change applies it before serving any
          // job, rather than waiting for the next broadcast.
          <Object?>[
            worker.responses.sendPort,
            _libraryPath,
            index,
            _nativeSlotTarget,
          ],
          onExit: worker.responses.sendPort,
          onError: worker.responses.sendPort,
          errorsAreFatal: true,
          debugName: 'ceyx-decode-$index',
        )
        .then((iso) {
          worker.isolate = iso;
          if (worker.dead) iso.kill(priority: Isolate.immediate);
        })
        .catchError((Object e) {
          _onWorkerLost(worker, 'spawn failed: $e');
        });
  }

  void _dispatch(_PoolWorker worker, _PoolJob job) {
    // No silent format substitution (the same rule as at submit), checked one step later.
    //
    // The format element only rides the wire on the POOLED arm (see the
    // collection-if below: `slot != null && job.format != rgba8`). Without a
    // slot the element is absent, the worker reads rgba8 by construction, and
    // the self-allocating arm hands back 4 B/px pixels for a 1.5 B/px request
    // — a silent format substitution, which is the corrupt-image-with-no-error
    // outcome that rule exists to forbid. Submit cannot catch it: whether a slot is
    // obtainable is not knowable until preparation has run, so THIS is the
    // first point the divergence is visible.
    //
    // Scoped to the format, NOT to the route: the no-slot route is the normal
    // one for rgba8 when the probe answers no extent, and it stays fully
    // supported.
    if (job.type == CeyxPoolJobType.decode &&
        job.format != CeyxOutputFormat.rgba8 &&
        job.slot == null) {
      _byKey.remove(job.key);
      job.completeError(
        StateError(
          'decode of ${job.path} requested ${job.format.name} but reached '
          'dispatch with no destination buffer, so the format cannot be put '
          'on the wire and the worker would answer rgba8. Failing instead of '
          'substituting a format the caller is about to misread.',
        ),
      );
      return;
    }
    // a resize retry REUSES its request id on purpose. The retry is the
    // same job, and reusing the id is what makes "dispatched exactly twice"
    // observable instead of being two unrelated ids that have to be correlated
    // after the fact.
    final id = job.awaitingRetry ? job.requestId! : _nextRequestId++;
    job.awaitingRetry = false;
    job.requestId = id;
    worker.currentJob = job;
    _byRequestId[id] = job;
    _dispatchCounts[job.path] = (_dispatchCounts[job.path] ?? 0) + 1;
    final encodeArgs = job.encodeArgs;
    final slot = job.slot;
    worker.sendPort!.send(<Object?>[
      kMsgJob,
      id,
      job.type.index,
      job.path,
      job.maxDim,
      // additive, and present ONLY when a slot was pre-acquired on this
      // isolate. Absent entirely on the degraded route, so a worker that
      // ignores them and a pool that never took a slot agree by construction.
      //
      // The two fields sit at FIXED indices 6 and 7, which means index 5 must
      // be occupied even for a decode job that has no encodeArgs — otherwise a
      // collection-if would collapse the list and slide the address into the
      // encodeArgs slot, where the encode reader would find an int. A pooled
      // decode therefore sends an explicit null placeholder.
      // Orientation rides at a NEW trailing
      // index 8, appended only when BOTH a slot was pre-acquired (an
      // oriented decode is meaningless without a caller-owned dst) AND the
      // orientation is non-identity — an identity request keeps the exact
      // pre-Task-4 length-8 pooled shape, so a pre-existing wire-shape
      // assertion sized on "5 base fields + placeholder + address + capacity"
      // is untouched by a caller that never asks for rotation.
      // a NON-rgba8 job sends the FULL pooled tail — orientation
      // at 8, probed extent at 9/10 (nullable), format at 11 — so the format
      // has a FIXED index. Appending it to the shorter arms instead would put
      // an int at index 8, where the worker reads exifOrientation, and a
      // yuv420 identity-orientation decode would silently be dispatched as an
      // orientation-2 rgba8 one. Every rgba8 shape below is therefore
      // untouched, which is what keeps the existing wire-shape assertions
      // (native_buffer_pool_test.dart's length probes) valid.
      if (slot != null && job.format != CeyxOutputFormat.rgba8) ...<Object?>[
        encodeArgs,
        slot.address,
        slot.capacity,
        job.exifOrientation,
        job.probedWidth,
        job.probedHeight,
        job.format.index,
      ] else if (slot != null &&
          job.exifOrientation != 1 &&
          job.probedWidth != null &&
          job.probedHeight != null)
      // Probed extent riding at indices 9/10
      // — only ever appended alongside orientation (index 8), never alone.
      ...<Object?>[
        encodeArgs,
        slot.address,
        slot.capacity,
        job.exifOrientation,
        job.probedWidth,
        job.probedHeight,
      ] else if (slot != null && job.exifOrientation != 1) ...<Object?>[
        encodeArgs,
        slot.address,
        slot.capacity,
        job.exifOrientation,
      ] else if (slot != null) ...<Object?>[
        encodeArgs,
        slot.address,
        slot.capacity,
      ]
      // No slot: byte-for-byte the shape without a pre-acquired slot (length 5, or 6 for encode).
      else if (encodeArgs != null)
        encodeArgs,
    ]);
  }

  /// the worker refused the pre-acquired slot as too small and reported
  /// the extent the native layer actually needs.
  void _onResize(_PoolWorker worker, int requestId, int width, int height) {
    final job = _byRequestId[requestId];
    if (job == null) return;
    // the re-acquire is sized in the job's OWN format. Using rgba8 here
    // would re-acquire 4 B/px for a yuv420 job and defeat the whole saving,
    // and the reverse would re-acquire too little and overflow.
    final bytes = ceyxOutputFormatByteCount(job.format, width, height);

    if (job.pooledAbandoned) {
      // A refusal on the UNPOOLED fallback, where this job was handed no
      // buffer at all. Nothing was refused because nothing was given, so the
      // worker is broken rather than the file being awkward. Fail: an
      // unbounded resize loop hangs a decode forever, which is worse than
      // either honest outcome.
      _byRequestId.remove(requestId);
      _byKey.remove(job.key);
      worker.currentJob = null;
      _releaseSlot(job);
      job.completeError(
        StateError(
          'decode-into refused for ${job.path} after the pool had already '
          'withdrawn the buffer: the worker asked for $bytes bytes for a job '
          'carrying no dstAddress',
        ),
      );
      _pump();
      return;
    }

    if (job.resized) {
      // SECOND refusal. This is NOT necessarily a lying
      // probe: a -301 has two sources, and the RAW post-unpack capacity
      // backstop can legitimately refuse a retry that was sized from the FIRST
      // refusal's extent, for formats whose geometry shifts during unpack
      // (X3F/Foveon).
      //
      // Failing here would mean a photo that opened fine before pooled decode stops
      // opening because of pooled decode. So withdraw the buffer and dispatch once more
      // on the self-allocating adoption sink: the photo still opens, degraded.
      //
      // The POOLED retry is still bounded at exactly one, which is the
      // property this fallback exists to protect. This cannot loop: with no
      // dstAddress in the message the worker takes the self-allocating sink and
      // has nothing to refuse — and if it refuses anyway, the guard above
      // fails the job.
      logger(
        'pool|DECODE_INTO_REFUSED_TWICE|${job.path}|supplied='
        '${job.slot?.capacity}|requested=$bytes|falling back to the '
        'self-allocating adoption sink',
      );
      job.pooledAbandoned = true;
      _byRequestId.remove(requestId);
      worker.currentJob = null;
      _releaseSlot(job);
      // A resize proves the earlier probe was wrong, so the stale
      // reference must not ride into the degraded redispatch either — same
      // reasoning as the first-refusal clear below.
      job.probedWidth = null;
      job.probedHeight = null;
      job.awaitingRetry = true;
      _queue.add(job);
      _pump();
      return;
    }
    job.resized = true;
    _putSizeCache(_sizeKey(job.path, job.maxDim, job.format), bytes);
    // A resize means the probe extent this job
    // carried was WRONG, so the stale probedWidth/probedHeight must not ride
    // the retry's wire message into `selfVerifiedAppliedOrientation` — that
    // would compare the correct result against a known-bad reference and
    // guarantee a false CeyxOrientationContractException. `_dispatch` only
    // omits the pair when both are null, restoring the "nothing to verify
    // against" branch, and `_prepareAndEnqueue` is not re-entered on this
    // path to re-derive a fresh one.
    job.probedWidth = null;
    job.probedHeight = null;
    _byRequestId.remove(requestId);
    worker.currentJob = null;
    _releaseSlot(job);
    unawaited(_reacquireAndRedispatch(job, bytes));
    _pump();
  }

  /// Re-acquires a slot at the extent native reported and re-queues the SAME
  /// job for one more dispatch.
  Future<void> _reacquireAndRedispatch(_PoolJob job, int bytes) async {
    try {
      job.slot = await nativeBufferPool.acquire(bytes);
    } catch (e) {
      logger('pool|RESIZE_REACQUIRE_FAILED|${job.path}|$e');
      // Fall through with no slot: the retry takes the self-allocating
      // adoption sink, which still produces a correct image.
      job.slot = null;
    }
    if (_disposed || job.completer.isCompleted) {
      _releaseSlot(job);
      return;
    }
    job.awaitingRetry = true;
    _queue.add(job);
    _pump();
  }

  /// BACKSTOP for the whole message-handling path (a past hang).
  ///
  /// A throw anywhere in [_handleWorkerMessage] — a malformed wire shape whose
  /// `as int` cast fails before the request id is even known — used to escape
  /// into the `ReceivePort` listener as an uncaught async error, leaving the
  /// worker's in-flight job pending forever. There is no request id to answer
  /// on in that state, so the only honest reading is "this worker is speaking
  /// nonsense": treat it as a worker loss, which fails its in-flight job with
  /// [CeyxPoolWorkerDiedException] and respawns. A future that ends is the
  /// point; ending it accurately is the second point.
  void _onWorkerMessage(_PoolWorker worker, Object? raw) {
    try {
      _handleWorkerMessage(worker, raw);
    } catch (e) {
      _onWorkerLost(worker, 'worker message handling failed: $e');
    }
  }

  void _handleWorkerMessage(_PoolWorker worker, Object? raw) {
    if (raw == null) {
      // Isolate.spawn's onExit sends null.
      _onWorkerLost(worker, 'worker isolate exited');
      return;
    }
    if (raw is! List || raw.isEmpty) {
      // onError sends [errorString, stackString].
      _onWorkerLost(worker, 'worker error: $raw');
      return;
    }
    final tag = raw[0];
    if (tag is! String) {
      _onWorkerLost(worker, 'worker error: $raw');
      return;
    }
    switch (tag) {
      case kMsgReady:
        worker.sendPort = raw[1] as SendPort;
        worker.ready = true;
        logger(
          'pool|worker=${worker.index}|ready|workers=$workerCount'
          '|spawned=$debugIsolateSpawnCount',
        );
        if (worker.retiring) {
          _shutdown(worker);
        } else {
          // this worker's slot ack (sent before this
          // very kMsgReady, per the wire protocol) may have arrived with a
          // stale bootstrap value that couldn't be corrected yet because
          // sendPort was still null. Correct it now that the port exists.
          if (worker.pendingSlotResync) {
            worker.pendingSlotResync = false;
            if (_nativeSlotTarget > 0) {
              worker.lastSlotResendTarget = _nativeSlotTarget;
              worker.sendPort!.send(<Object?>[
                kMsgConfigSlots,
                _nativeSlotTarget,
              ]);
            }
          }
          _pump();
        }
        return;
      case kMsgUnavailable:
        worker.dead = true;
        worker.ready = false;
        final detail = '${raw.length > 1 ? raw[1] : 'unknown'}';
        logger('pool|worker=${worker.index}|UNAVAILABLE|$detail');
        // The dylib does not load in THIS process; another worker would fail
        // the same way. Latch it so `_maybeSpawn` stops trying (ceyx's
        // `_unavailableCache` rule, applied to workers instead of calls).
        _libraryUnavailable = true;
        _removeWorker(worker);
        if (_workers.any((w) => !w.dead)) {
          _pump();
        } else {
          _failQueuedForNoCapacity(detail);
        }
        return;
      case kMsgResult:
        _completeJob(worker, raw[1] as int, raw.sublist(2), null);
        return;
      case kMsgError:
        _completeJob(
          worker,
          raw[1] as int,
          null,
          raw.length > 2 ? raw[2] : null,
        );
        return;
      // MUST stay ahead of `default:`, which calls _onWorkerLost — an
      // unhandled resize would kill the worker that just correctly refused an
      // undersized buffer.
      case kMsgResize:
        _onResize(worker, raw[1] as int, raw[2] as int, raw[3] as int);
        return;
      // This case MUST stay ahead of `default:` — that arm calls
      // _onWorkerLost, so an unhandled ack would kill the very worker that
      // just successfully configured the native cap. It also deliberately does
      // NOT require worker.ready: the bootstrap ack is sent before kMsgReady.
      case kMsgSlotsAck:
        final effective = raw[1] as int;
        _lastNativeSlotEffective = effective;
        _nativeRecommendations = <int>[
          raw[2] as int,
          raw[3] as int,
          raw[4] as int,
        ];
        _nativeMemoryLimitedSlots = raw[5] as int;
        logger(
          'pool|worker=${worker.index}|slots|requested=$_nativeSlotTarget'
          '|effective=$effective',
        );
        if (effective != _nativeSlotTarget) {
          // Under ruling r-6 nothing should narrow the user's request, so this
          // line means the dylib disagreed and we want it loud, not absorbed.
          logger(
            'pool|SLOT_TARGET_NOT_HONOURED|requested=$_nativeSlotTarget'
            '|effective=$effective',
          );
          // a worker spawned just before a
          // width change carries the OLD value in its bootstrap and applies it
          // when it finally lands, which can be after `_setNativeSlotTarget`'s
          // broadcast already moved every READY worker on to the new value —
          // the broadcast in `_setNativeSlotTarget` only reaches ready
          // workers, so a still-booting one is invisible to it and would
          // otherwise leave the PROCESS-global native pool stuck on its stale
          // bootstrap value. The ack is the moment the pool learns what a
          // worker actually applied, so converge here instead.
          if (worker.sendPort != null) {
            if (worker.lastSlotResendTarget != _nativeSlotTarget) {
              // Ask this worker to try the CURRENT target. Guarded so a dylib
              // that genuinely cannot honour the value is asked at most once
              // per target instead of retried forever.
              worker.lastSlotResendTarget = _nativeSlotTarget;
              worker.sendPort!.send(<Object?>[
                kMsgConfigSlots,
                _nativeSlotTarget,
              ]);
            }
          } else {
            // Still booting: this ack arrived ahead of kMsgReady by design
            // (see ceyxDecodeWorkerMain) so there is no send port yet. Defer
            // the correction to the ready handler below.
            worker.pendingSlotResync = true;
          }
        } else {
          // Matches the current target: forget any earlier mismatch so a
          // future divergence from THIS same target is not suppressed by the
          // dedup guard above.
          worker.lastSlotResendTarget = null;
        }
        return;
      case _kMsgExit:
        _onWorkerLost(worker, 'worker signalled exit');
        return;
      default:
        _onWorkerLost(worker, 'unknown worker message: $tag');
        return;
    }
  }

  void _completeJob(
    _PoolWorker worker,
    int requestId,
    List<Object?>? payload,
    Object? error,
  ) {
    final job = _byRequestId.remove(requestId);
    worker.currentJob = null;
    // Past-hang guard: from here on the job is owned by NO map, so a
    // throw below leaves nothing that could ever complete it. Every step is
    // therefore inside this guard, and the catch delivers the failure on the
    // job's own future instead of letting it escape into the listener as an
    // uncaught async error (which is what produced the eternal spinner).
    try {
      _completeJobInner(worker, job, payload, error);
    } catch (e) {
      logger('pool|RESULT_LOST|${job?.path}|$e');
      if (job != null) {
        // Whatever this job borrowed must go back before the error
        // propagates, or a run of failures drains the fixed slot set and the
        // NEXT decode parks on `acquire` forever.
        _releaseJobMemory(job, payload);
        job.completeError(CeyxPoolResultLostException(job.path, '$e'));
      }
      if (worker.retiring) {
        _shutdown(worker);
        return;
      }
      _pump();
    }
  }

  /// Returns everything [job] may still be holding: its pre-acquired slot, and
  /// (on the self-allocating route) the address the pool adopted from the
  /// payload. Safe to call twice — both releases are keyed on ownership the
  /// first call clears.
  void _releaseJobMemory(_PoolJob job, List<Object?>? payload) {
    _releaseSlot(job);
    if (job.type != CeyxPoolJobType.decode) return;
    if (payload == null || payload.isEmpty) return;
    final address = payload[0];
    if (address is! int || address == 0) return;
    try {
      nativeBufferPool.tryReleaseByAddress(address);
    } catch (e) {
      logger('pool|RELEASE_ON_ERROR_FAILED|0x${address.toRadixString(16)}|$e');
    }
  }

  void _completeJobInner(
    _PoolWorker worker,
    _PoolJob? job,
    List<Object?>? payload,
    Object? error,
  ) {
    // a self-allocated payload carries its byte count as element 5. Adopt
    // it BEFORE any branch below runs, because all three of them consult
    // `ownsAddress`: the success branch decides finalizer-vs-safety-net, the
    // discard branch decides free-vs-return, and the error branch must not see
    // a half-owned address either. (On the error branch there is no payload, so
    // there is nothing to adopt.)
    if (job != null &&
        job.type == CeyxPoolJobType.decode &&
        payload != null &&
        payload.length >= 7 &&
        payload[6] != null) {
      nativeBufferPool.adoptUnpooled(payload[0] as int, payload[6] as int);
    }
    if (job != null) {
      _byKey.remove(job.key);
      if (error != null) {
        // the decode failed, so nothing wrapped the slot and nothing is
        // reading it. Returning it here is what keeps a run of failing files
        // from draining the fixed slot set. (On SUCCESS the slot is
        // deliberately NOT released: ownership passes to the DngImage, whose
        // releaseToPool() returns it at end of consumption.)
        _releaseSlot(job);
        job.completeError(error);
      } else if (job.type != CeyxPoolJobType.encode &&
          job.type != CeyxPoolJobType.probeSize &&
          job.generation < _generation) {
        // Soft cancellation: drop the payload WITHOUT materialising it.
        //
        // a decode payload carries a raw native address whose ownership
        // was shipped over the port, so "dropping" it here would leak ~97MB
        // per superseded decode. This arm frees it EXACTLY ONCE and never
        // reaches _materialize, which is the only place a finalizer is ever
        // attached — hence no double free is possible.
        debugDiscardCount++;
        if (job.type == CeyxPoolJobType.decode &&
            payload != null &&
            payload.isNotEmpty) {
          _freeNativeRgba(payload[0] as int);
        }
        job.complete(CeyxPoolOutcome<Object?>.discarded(job.generation));
      } else {
        job.complete(
          CeyxPoolOutcome<Object?>.value(
            _materialize(job.type, job.format, payload!),
            job.generation,
          ),
        );
      }
    }
    if (worker.retiring) {
      _shutdown(worker);
      return;
    }
    _pump();
  }

  // the FORMAT rides in because a decode result's length is
  // format-dependent. It is the job's own format — the same value
  // `_probeSizeFor` sized the slot with — so the advertised view and the
  // allocation behind it cannot disagree. Hard-coding 4 B/px here handed a
  // yuv420 caller a view 2.67x past the end of a correctly sized slot.
  Object? _materialize(
    CeyxPoolJobType type,
    CeyxOutputFormat format,
    List<Object?> payload,
  ) {
    switch (type) {
      case CeyxPoolJobType.probe:
        final transfer = payload[0] as TransferableTypedData?;
        return transfer == null ? null : _materializeBytes(transfer, type);
      case CeyxPoolJobType.decode:
        // payload[0] is a native address, not a TransferableTypedData.
        final width = payload[1] as int;
        final height = payload[2] as int;
        final address = payload[0] as int;
        // appliedOrientation rides at result
        // index 5, behind the same widening guard idiom; a payload from an older worker (or
        // 5-element) defaults to identity.
        final appliedOrientation = payload.length > 5 ? payload[5] as int : 1;
        final view = _wrapNativeRgba(
          address,
          ceyxOutputFormatByteCount(format, width, height),
          type,
        );
        return DngImage(
          rgbaData: view.bytes,
          width: width,
          height: height,
          decodeMs: payload[3] as double,
          processMs: payload[4] as double,
          nativeAddress: address,
          // Explicit release entry. Null when no pool owns this address,
          // so `releaseToPool()` stays a safe no-op on every non-pooled route
          // rather than pretending to reclaim something.
          onReleaseToPool: view.release,
          appliedOrientation: appliedOrientation,
        );
      case CeyxPoolJobType.encode:
        // the worker returns the encoded JPEG as TransferableTypedData
        // (a ~2MB copy, kept: the result must become Dart-owned).
        return _materializeBytes(payload[0] as TransferableTypedData, type);
      case CeyxPoolJobType.probeSize:
        // two ints, no payload to own. Handed back as the raw list so
        // the caller (_probeSizeFor, on this isolate) reads width/height
        // without a type that exists only to carry them one frame.
        return payload;
    }
  }

  /// The materialize step, optionally timed (discriminator gate). Instrumentation
  /// only — the returned bytes are identical either way.
  Uint8List _materializeBytes(
    TransferableTypedData transfer,
    CeyxPoolJobType type,
  ) {
    if (!materializeTimingEnabled()) {
      return transfer.materialize().asUint8List();
    }
    final sw = Stopwatch()..start();
    final bytes = transfer.materialize().asUint8List();
    sw.stop();
    logger(
      'pool.materialize|dur_us=${sw.elapsedMicroseconds}'
      '|bytes=${bytes.length}|type=${type.name}',
    );
    return bytes;
  }

  /// Zero-copy view over the worker's native RGBA buffer. The pool safety net
  /// (return-only `Finalizer`) is armed exactly once, by the only code path
  /// that ever touches this address.
  ///
  /// The `pool.materialize` event is retained here (FROZEN format) so the perf
  /// recapture can still attribute payload landings; under pointer transfer it
  /// measures the wrap, which is sub-µs by construction — that near-zero value
  /// IS the evidence the copy is gone.
  ({Uint8List bytes, void Function()? release}) _wrapNativeRgba(
    int address,
    int length,
    CeyxPoolJobType type,
  ) {
    if (!materializeTimingEnabled()) {
      return _viewNativeRgba(address, length);
    }
    final sw = Stopwatch()..start();
    final view = _viewNativeRgba(address, length);
    sw.stop();
    logger(
      'pool.materialize|dur_us=${sw.elapsedMicroseconds}'
      '|bytes=${view.bytes.length}|type=${type.name}',
    );
    return view;
  }

  /// External view of a pool-owned frame plus its explicit end-of-consumption
  /// entry, or a release of null when no pool owns the address. The pool's view
  /// safety net (see [CeyxNativeBufferPool.viewOf]) is armed for THIS checkout
  /// only, and `release` disarms it before returning the slot.
  ({Uint8List bytes, void Function()? release}) _viewNativeRgba(
    int address,
    int length,
  ) {
    final owned = nativeBufferPool.bufferFor(address);
    if (owned != null) {
      return nativeBufferPool.viewOf(owned, length);
    }
    if (debugNativeFree != null) {
      // Test seam: no dylib is loaded and no pool owns the address. The test
      // owns the fake allocation and frees it through the seam.
      return (
        bytes: Pointer<Uint8>.fromAddress(address).asTypedList(length),
        release: null,
      );
    }
    // reaching here means an address the pool does not own arrived
    // at the wrap site. Every arrival path adopts before wrapping (a slot
    // acquisition, or `adoptUnpooled` on the self-allocating sink's payload),
    // so this state does not exist. The former gauge-and-plain-view tail is
    // DELETED rather than kept: an unowned address has no reclaim path at all,
    // so returning a view of it would strand the buffer silently, which is the
    // unbounded leak this phase removes.
    throw StateError(
      'RGBA address 0x${address.toRadixString(16)} reached the wrap site '
      'unowned by the native buffer pool',
    );
  }

  /// Explicit free for the ONE arm that never materialises (soft cancel).
  void _freeNativeRgba(int address) {
    // a pool-owned buffer is RETURNED, not freed — "release" on the
    // discard arm keeps its meaning (this address is done) while the memory
    // stays in the fixed slot set. Still exactly one reclaim per address: the
    // discard arm never materialises, so no safety net was ever attached.
    if (nativeBufferPool.tryReleaseByAddress(address)) return;
    final seam = debugNativeFree;
    if (seam != null) {
      seam(address);
      return;
    }
    if (address == 0) return;
    // every live RGBA address is pool-owned, so the release above
    // returns for all of them. Reaching here is the same unowned-address defect
    // the wrap site rejects, and there is no free function left that owns this
    // memory — so it is stated as the impossible state it is rather than
    // silently dropped.
    throw StateError(
      'RGBA address 0x${address.toRadixString(16)} reached the free site '
      'unowned by the native buffer pool',
    );
  }

  /// Symbol-table access to the native free entry on the POOL's isolate (the
  /// host's UI isolate in production).
  ///
  /// This opens the native library on the main isolate — previously only
  /// workers did — but it never calls a decode entry point: the constructor
  /// performs `dlsym`-class lookups only. `dlopen` is refcounted, so the OS
  /// loader hands back the image the worker isolates already mapped rather
  /// than loading a second copy.
  ///
  /// The path is resolved EXACTLY as the workers resolve it: with the pool's
  /// [_libraryPath] when the host supplied one (the same value that travels in
  /// `bootstrap[1]`), and otherwise through the identical
  /// [DngNativeBindings.load] candidate search the worker runs — which is the
  /// production case, since hosts construct [shared] without a path.
  ///
  /// A failure to resolve is rethrown, not swallowed: silently skipping the
  /// finalizer would turn every decode into a permanent 97MB native leak.
  DngNativeBindings get _freeBindings {
    final cached = _freeBindingsCache;
    if (cached != null) return cached;
    try {
      final bindings = _libraryPath == null
          ? DngNativeBindings.load()
          : DngNativeBindings.fromPath(_libraryPath);
      _freeBindingsCache = bindings;
      return bindings;
    } catch (e) {
      logger('pool|NATIVE_FREE_UNAVAILABLE|$e');
      rethrow;
    }
  }

  DngNativeBindings? _freeBindingsCache;

  void _onWorkerLost(_PoolWorker worker, String detail) {
    if (worker.dead) return;
    worker.dead = true;
    worker.ready = false;
    final lost = worker.currentJob;
    worker.currentJob = null;
    _removeWorker(worker);

    logger(
      'pool|worker=${worker.index}|DIED|$detail'
      '|respawns=$debugRespawnCount/$maxRespawns',
    );

    if (lost != null) {
      _byRequestId.remove(lost.requestId);
      _byKey.remove(lost.key);
      // same reasoning as in dispose() — the payload never landed, so
      // the slot is unreferenced and must go back rather than leak.
      _releaseSlot(lost);
      lost.completeError(CeyxPoolWorkerDiedException(worker.index, detail));
    }

    if (_disposed || worker.retiring) return;

    if (debugRespawnCount >= maxRespawns) {
      // Past the cap the pool runs narrower ON PURPOSE and never silently
      // resurrects a slot through the lazy-spawn path.
      _respawnCapped = true;
      logger('pool|RESPAWN_CAP_REACHED|running narrower|workers=$workerCount');
      // A surviving worker may be idle and able to take the queue right now;
      // only a pool with NO live worker left has to fail it. `_pump` is safe
      // here (this is a port event, not a `_pump` re-entry) and is guarded
      // anyway.
      if (_workers.any((w) => !w.dead)) {
        _pump();
      } else {
        _failQueuedForNoCapacity('respawn cap reached, no worker left');
      }
      return;
    }
    debugRespawnCount++;
    logger('pool|worker=${worker.index}|RESPAWN|#$debugRespawnCount');
    _spawn(worker.index);
    _pump();
  }

  /// Fails every QUEUED job because the pool cannot grow to serve it.
  ///
  /// MUST NOT call [_pump]. It is called from inside `_pump` (via
  /// [_maybeSpawn]) precisely when the queue cannot be dispatched, so pumping
  /// again re-enters the same decision — that cycle was the earlier
  /// StackOverflowError. Draining is the job of the events
  /// that actually change capacity: a worker becoming ready, or a job
  /// completing.
  ///
  /// Jobs already IN FLIGHT are untouched, and a surviving busy worker keeps
  /// serving them — a narrowed pool is not a dead pool.
  void _failQueuedForNoCapacity(String detail) {
    final stranded = List<_PoolJob>.from(_queue);
    _queue.clear();
    for (final job in stranded) {
      _byKey.remove(job.key);
      // a queued job may already hold a pre-acquired slot.
      _releaseSlot(job);
      job.completeError(CeyxPoolUnavailableException(detail));
    }
  }

  void _removeWorker(_PoolWorker worker) {
    _workers.remove(worker);
    worker.responses.close();
  }

  void _retireSurplus() {
    var live = _workers.where((w) => !w.retiring && !w.dead).length;
    if (live <= _width) return;
    // Snapshot first: _shutdown mutates _workers.
    final victims = <_PoolWorker>[];
    for (final w in _workers.reversed) {
      if (live <= _width) break;
      if (w.retiring || w.dead) continue;
      w.retiring = true;
      live--;
      victims.add(w);
    }
    for (final w in victims) {
      if (w.ready && w.currentJob == null) _shutdown(w);
    }
  }

  void _shutdown(_PoolWorker worker) {
    if (worker.dead) return;
    worker.dead = true;
    try {
      worker.sendPort?.send(const <Object?>[kMsgShutdown]);
    } catch (_) {
      // Worker already gone; the kill below is the backstop.
    }
    worker.isolate?.kill(priority: Isolate.beforeNextEvent);
    _removeWorker(worker);
  }
}

// the 5th element is the requested output format. POSITIONAL on
// purpose — every construction site fails to COMPILE until it is updated,
// which is the good failure mode. Its sibling string key `_sizeKey` has no
// such protection and collides silently, which is why that one gets a
// dedicated red-first test and this one does not.
typedef _JobKey = (CeyxPoolJobType, String, int?, int, CeyxOutputFormat);

class _PoolJob {
  _PoolJob({
    required this.key,
    required this.type,
    required this.path,
    required this.maxDim,
    required this.generation,
    this.encodeArgs,
    this.exifOrientation = 1,
    this.format = CeyxOutputFormat.rgba8,
  });

  final _JobKey key;
  final CeyxPoolJobType type;
  final String path;
  final int? maxDim;
  int generation;
  // Requested EXIF orientation for a decode job.
  // 1 (identity) for every non-decode job type and for a decode that wants no
  // native rotation. Threaded onto the job message at a fixed trailing index
  // (see _dispatch) so _probeSizeFor's cache key stays untouched.
  final int exifOrientation;
  // the pixel layout this job's destination is sized for and that
  // the native entry must produce. rgba8 for every non-decode job type.
  final CeyxOutputFormat format;
  // The file's UNORIENTED
  // extent, when [exifOrientation] transposes AND `_prepareAndEnqueue` already
  // has it cached from the probe it ran for slot sizing — the "already
  // computed for its own capacity check" reference the consistency assertion
  // compares against. Null whenever unavailable (non-transposing orientation,
  // uncached path, or degraded/unpooled route); [_dispatch] omits the wire
  // fields entirely in that case, so a worker never sees a partial pair.
  int? probedWidth;
  int? probedHeight;
  // [rgbaAddress, width, height, quality] for CeyxPoolJobType.encode
  // jobs; null for every other job type.
  final List<Object?>? encodeArgs;
  int? requestId;

  /// Submitters sharing this job (1 + coalesced joins). For a decode, the
  /// count of per-holder releases still outstanding once it lands.
  int holders = 1;

  // the slot pre-acquired on the pool's isolate for this job, or null on
  // the degraded route. Whoever clears this field owns returning it.
  CeyxNativeBuffer? slot;

  /// True once this job has been refused with [kMsgResize] one time. A second
  /// refusal fails the job instead of re-dispatching, which is the bound on
  /// the retry.
  bool resized = false;

  /// Set between a resize and the retry dispatch, so [_dispatch] reuses the
  /// existing request id rather than minting a new one.
  bool awaitingRetry = false;

  /// True once the pool has given up on the pooled route for THIS job and
  /// re-dispatched it with no slot. A further refusal
  /// after this point is a broken worker, not an awkward file, and fails the
  /// job — which is what makes the resize path terminate.
  bool pooledAbandoned = false;

  final Completer<CeyxPoolOutcome<Object?>> completer = Completer();

  void complete(CeyxPoolOutcome<Object?> outcome) {
    if (!completer.isCompleted) completer.complete(outcome);
  }

  void completeError(Object error) {
    if (!completer.isCompleted) completer.completeError(error);
  }
}

class _PoolWorker {
  _PoolWorker(this.index);

  final int index;
  late final ReceivePort responses;
  Isolate? isolate;
  SendPort? sendPort;
  bool ready = false;
  bool retiring = false;
  bool dead = false;
  _PoolJob? currentJob;

  // slot-resync bookkeeping (see kMsgSlotsAck / kMsgReady in
  // CeyxDecodePool._onWorkerMessage). `pendingSlotResync` covers an ack that
  // arrived before sendPort existed; `lastSlotResendTarget` dedups a resend so
  // a dylib that genuinely cannot honour a target is asked once, not forever.
  bool pendingSlotResync = false;
  int? lastSlotResendTarget;
}

/// Production worker entry point.
///
/// Loads the native library ONCE, then serves jobs off its [ReceivePort] until
/// told to shut down. This is the whole reason the pool exists: the previous
/// `Isolate.run`-per-operation path re-opened the dylib on every decode.
///
/// Probe results cross the boundary as [TransferableTypedData] (small preview
/// JPEGs — the copy is negligible and the wire type is unchanged).
///
/// DECODE results do not. They cross as a bare native address plus
/// dimensions ([DngDecoderService.decodeIntoPointer]); the worker
/// neither copies nor frees the RGBA buffer, and the pool takes ownership on
/// arrival — by holding the slot it pre-acquired, or by adopting the address
/// the worker had to allocate itself (see `_decodeSelfAllocated`). See the
/// ownership section on [CeyxDecodePool] for the two arms and the bounded-leak
/// inventory.
void ceyxDecodeWorkerMain(List<Object?> bootstrap) {
  final poolPort = bootstrap[0] as SendPort;
  final libraryPath = bootstrap[1] as String?;
  // Length-guarded so a 3-element bootstrap from an older host
  // still works; 0 means "nothing configured yet, leave the native default".
  final nativeSlotTarget = bootstrap.length > 3 ? bootstrap[3] as int : 0;

  final DngDecoderService service;
  try {
    service = DngDecoderService(libraryPath: libraryPath)..initialize();
  } catch (e) {
    // Report once and leave; the pool degrades to the remaining workers
    // instead of retrying the same load per job (mirrors ceyx's existing
    // `_unavailableCache` behaviour in encode_service.dart).
    poolPort.send(<Object?>[kMsgUnavailable, '$e']);
    return;
  }

  // resolved once, at worker boot, exactly like `service` above — not
  // per encode call. `dlopen` is refcounted by the OS loader, so this hands
  // back the SAME image `service`'s bindings already mapped rather than
  // loading a second copy; it merely gives this worker its own
  // `DynamicLibrary` handle to look the encode symbols up from.
  final DngNativeBindings encodeBindingsHost = libraryPath == null
      ? DngNativeBindings.load()
      : DngNativeBindings.fromPath(libraryPath);
  final DynamicLibrary lib = encodeBindingsHost.library;

  // Configure the PROCESS-global native slot cap from the host's setting
  // BEFORE serving any job, so this worker never runs a decode at a stale cap.
  // The ack is sent before kMsgReady; Dart guarantees per-port message order,
  // and the pool's kMsgSlotsAck case does not require worker.ready, so it is
  // not dropped.
  // Builds the ack, appending this machine's advisory recommendations. Kept in
  // one place so the bootstrap ack and the
  // live-reconfigure ack cannot drift into different shapes.
  List<Object?> slotsAck(int effective) {
    final r24 = service.nativeRecommendedSlots(
      pixels: service.nativeRecommendationClassPixels(0),
    );
    final r61 = service.nativeRecommendedSlots(
      pixels: service.nativeRecommendationClassPixels(1),
    );
    final r108 = service.nativeRecommendedSlots(
      pixels: service.nativeRecommendationClassPixels(2),
    );
    return <Object?>[
      kMsgSlotsAck,
      effective,
      r24,
      r61,
      r108,
      service.nativeEffectiveSlots(),
    ];
  }

  if (nativeSlotTarget > 0) {
    poolPort.send(slotsAck(service.configureNativeSlots(nativeSlotTarget)));
  }

  final jobs = ReceivePort('ceyx-decode-worker');
  jobs.listen((Object? message) {
    if (message is! List || message.isEmpty) return;
    if (message[0] == kMsgShutdown) {
      jobs.close();
      return;
    }
    // live width change. Applies to the PROCESS-global native pool,
    // so whichever worker handles it configures the cap for all of them.
    if (message[0] == kMsgConfigSlots) {
      poolPort.send(slotsAck(service.configureNativeSlots(message[1] as int)));
      return;
    }
    if (message[0] != kMsgJob) return;
    final requestId = message[1] as int;
    final type = CeyxPoolJobType.values[message[2] as int];
    final path = message[3] as String;
    final maxDim = message[4] as int?;
    // optional trailing element, present only for encode jobs. Length
    // guard mirrors the bootstrap-widening rule above.
    //
    // This position is NULLABLE as well as optional: a pooled decode
    // occupies index 5 with an explicit null so its dstAddress/dstCapacity keep
    // fixed indices 6/7 (see _dispatch). Hence the `?` — an unconditional cast
    // would throw on every pooled decode.
    final encodeArgs = message.length > 5 ? message[5] as List<Object?>? : null;
    try {
      switch (type) {
        case CeyxPoolJobType.probe:
          final bytes = service.getPreviewJpeg(path);
          poolPort.send(<Object?>[
            kMsgResult,
            requestId,
            bytes == null ? null : TransferableTypedData.fromList([bytes]),
          ]);
        case CeyxPoolJobType.probeSize:
          // metadata only. Zero/zero means "not knowable here" (this
          // build has no decoder for the format, or the probe failed) and the
          // pool caches that as "no pooled route" rather than re-asking.
          final size = service.probeOutputSize(path, maxDim: maxDim);
          poolPort.send(<Object?>[
            kMsgResult,
            requestId,
            size?.width ?? 0,
            size?.height ?? 0,
          ]);
        case CeyxPoolJobType.decode:
          // the address arrives in the message ONLY when the main
          // isolate pre-acquired a slot AND the dylib exports the entry for
          // this file's route. Both absent => byte-for-byte the path without a pre-acquired slot.
          final dstAddress = message.length > 6 ? message[6] as int : 0;
          final dstCapacity = message.length > 7 ? message[7] as int : 0;
          // Read behind the same widening guard
          // idiom, defaulting to identity for any older message shape.
          final exifOrientation = message.length > 8 ? message[8] as int : 1;
          // The pool's
          // already-probed unoriented extent, present only alongside
          // orientation (see kMsgJob's doc comment) — forwarded so
          // `selfVerifiedAppliedOrientation` has a real reference to verify
          // against instead of trusting a null pair.
          // `as int?`: the non-rgba8 arm always occupies 9/10 so index 11 is
          // fixed, and it sends null there when no extent was probed.
          final probedWidth = message.length > 9 ? message[9] as int? : null;
          final probedHeight = message.length > 10 ? message[10] as int? : null;
          // present ONLY on the non-rgba8 arm (see _dispatch), so
          // every shape without a format element reads rgba8 by construction.
          final format = message.length > 11
              ? CeyxOutputFormat.values[message[11] as int]
              : CeyxOutputFormat.rgba8;
          if (dstAddress != 0 && format != CeyxOutputFormat.rgba8) {
            // the format-taking entries. No rgba8 fallback here either
            // (by the no-substitution rule): the bindings look them up unconditionally, so a library
            // without them never got this far.
            try {
              final image = service.decodeIntoPointerFormat(
                path,
                dstAddress,
                dstCapacity,
                format: format,
                maxDim: maxDim,
                exifOrientation: exifOrientation,
                probedWidth: probedWidth,
                probedHeight: probedHeight,
              );
              poolPort.send(<Object?>[kMsgResult, requestId, ...image]);
            } on DngBufferTooSmallException catch (e) {
              poolPort.send(<Object?>[
                kMsgResize,
                requestId,
                e.width,
                e.height,
              ]);
            }
          } else if (dstAddress != 0 && exifOrientation != 1) {
            try {
              final image = service.decodeIntoPointerOriented(
                path,
                dstAddress,
                dstCapacity,
                maxDim: maxDim,
                exifOrientation: exifOrientation,
                probedWidth: probedWidth,
                probedHeight: probedHeight,
              );
              poolPort.send(<Object?>[kMsgResult, requestId, ...image]);
            } on DngBufferTooSmallException catch (e) {
              // The prediction was stale. Report the extent native gave us so
              // the pool re-acquires exactly, rather than guessing again.
              poolPort.send(<Object?>[
                kMsgResize,
                requestId,
                e.width,
                e.height,
              ]);
            }
          } else if (dstAddress != 0) {
            try {
              final image = service.decodeIntoPointer(
                path,
                dstAddress,
                dstCapacity,
                maxDim: maxDim,
              );
              poolPort.send(<Object?>[kMsgResult, requestId, ...image]);
            } on DngBufferTooSmallException catch (e) {
              // The prediction was stale. Report the extent native gave us so
              // the pool re-acquires exactly, rather than guessing again.
              poolPort.send(<Object?>[
                kMsgResize,
                requestId,
                e.width,
                e.height,
              ]);
            }
          } else {
            // This arm used to call the service's pointer-transfer entry,
            // which decoded through the dylib's ALLOCATING decode entry. That
            // entry is gone, so the worker sizes and allocates
            // the buffer itself and the pool adopts the address on receipt.
            //
            // The pooled arms above send five elements (six on the oriented
            // route, whose sixth is appliedOrientation); this one sends SEVEN,
            // the extra element being the byte count the worker allocated. That
            // asymmetry IS the wire signal the pool adopts on — do not
            // normalise it by padding the pooled arms with a null, or "no
            // seventh element" and "an explicit null" become
            // indistinguishable.
            final image = _decodeSelfAllocated(service, path, maxDim);
            poolPort.send(<Object?>[kMsgResult, requestId, ...image]);
          }
        case CeyxPoolJobType.encode:
          final result = _encodeOnPoolWorker(lib, encodeArgs!);
          poolPort.send(<Object?>[kMsgResult, requestId, result]);
      }
    } catch (e) {
      Object payload = e;
      try {
        poolPort.send(<Object?>[kMsgError, requestId, payload]);
      } catch (_) {
        // Not every thrown object is sendable; degrade to a typed exception
        // rather than losing the job (a lost job is a hung future).
        payload = DngDecodeException(DngErrorCode.unknownException, '$e');
        poolPort.send(<Object?>[kMsgError, requestId, payload]);
      }
    }
  });

  poolPort.send(<Object?>[kMsgReady, jobs.sendPort]);
}

/// the ONE sink every degradation path lands in (probe failure,
/// acquire throw, decode-into refused twice, resize reacquire failed).
///
/// The worker cannot reach `CeyxNativeBufferPool` — that object lives on the
/// pool's isolate — so it allocates here and the pool ADOPTS the address on
/// receipt. The result is that no route allocates through the dylib, while a
/// photo whose slot could not be pre-acquired still opens.
///
/// Returns the pointer-transfer wire shape widened to SEVEN elements:
/// `[address, width, height, decodeMs, processMs, appliedOrientation, bytes]`.
///
/// Index 5 is already taken by
/// `appliedOrientation` on the oriented pooled arm (`_materialize` reads it
/// there), so the allocated byte count rides at index 6 instead. This route
/// calls the UNORIENTED `decodeIntoPointer`, so its orientation element is the
/// explicit identity 1 rather than a hole.
List<Object?> _decodeSelfAllocated(
  DngDecoderService service,
  String path,
  int? maxDim,
) {
  return ceyxDecodeSelfAllocated(
    path: path,
    probe: () => service.probeOutputSize(path, maxDim: maxDim),
    decodeInto: (address, bytes) =>
        service.decodeIntoPointer(path, address, bytes, maxDim: maxDim),
  );
}

/// The body of [_decodeSelfAllocated], with its four collaborators injectable
/// so the allocate/decode/free contract can be asserted without a dylib.
/// Production always calls it through [_decodeSelfAllocated]; the seam adds no
/// branch to the production path.
@visibleForTesting
List<Object?> ceyxDecodeSelfAllocated({
  required String path,
  required ({int width, int height})? Function() probe,
  required List<Object?> Function(int address, int bytes) decodeInto,
  int Function(int bytes) allocate = _mallocAddress,
  void Function(int address) free = _freeAddress,
}) {
  final extent = probe();
  if (extent == null) {
    // No size is knowable. The probe and the decode share one native routing
    // switch, so a file that cannot be probed cannot be decoded either — this
    // is the same outcome the legacy route produced, not a new one.
    throw DngDecodeException(
      DngErrorCode.parseFailed,
      'output extent probe failed for $path; cannot size a decode buffer',
    );
  }
  final bytes = extent.width * extent.height * 4;
  final address = allocate(bytes);
  try {
    // The ALLOCATED count travels, not one recomputed from the decoded extent:
    // a decode may report a smaller oriented extent than the probe, and the
    // pool's accounting must describe the allocation it is adopting.
    // Element 5 is appliedOrientation: this route never orients, so identity.
    return <Object?>[...decodeInto(address, bytes), 1, bytes];
  } catch (_) {
    // Nothing escaped, so nothing downstream can free it. Free here or leak.
    free(address);
    rethrow;
  }
}

int _mallocAddress(int bytes) => malloc<Uint8>(bytes).address;

void _freeAddress(int address) =>
    malloc.free(Pointer<Uint8>.fromAddress(address));

/// the encode job's worker-side implementation. `args` is
/// `[rgbaAddress, width, height, quality]` for the rgba8 arm, or
/// `[srcAddress, srcCapacity, width, height, quality, 'yuv420']` (the
/// direct-encode path) for the yuv420 arm — the trailing tag and the
/// length difference (4 vs 6) are what [_encodeOnPoolWorker] dispatches on.
/// Called on an ALREADY-RUNNING pool worker (`lib` was resolved once at boot,
/// see [ceyxDecodeWorkerMain]).
///
/// Deliberately mirrors `CeyxEncodeService._encodeOnWorker`
/// EXCEPT for what is ABSENT: no `malloc` of
/// the input and no `setAll` copy, because the pixels already live in native
/// memory at `args[0]` — that copy (~97MB per encode) is the whole point of
/// the direct-encode path.
TransferableTypedData _encodeOnPoolWorker(
  DynamicLibrary lib,
  List<Object?> args,
) {
  if (args.length >= 6 && args[5] == 'yuv420') {
    return _encodeYuv420OnPoolWorker(lib, args);
  }
  final bindings = CeyxEncodeBindings.fromLibrary(lib);

  final rgbaPointer = Pointer<Uint8>.fromAddress(args[0] as int);
  final width = args[1] as int;
  final height = args[2] as int;
  final quality = args[3] as int;

  final outputPointer = calloc<Pointer<Uint8>>();
  final outputLengthPointer = calloc<Size>();
  try {
    final result = bindings.jpeg(
      rgbaPointer,
      width,
      height,
      quality,
      outputPointer,
      outputLengthPointer,
    );

    if (result != CeyxEncodeErrorCode.success) {
      // Contract: *out is NULL and *out_len is 0 on failure, so nothing to
      // free here.
      throw CeyxEncodeException(result, bindings.errorName(result));
    }

    final buffer = outputPointer.value;
    final encodedLength = outputLengthPointer.value;
    if (buffer == nullptr || encodedLength == 0) {
      throw CeyxEncodeException(
        CeyxEncodeErrorCode.encodeFailed,
        bindings.errorName(CeyxEncodeErrorCode.encodeFailed),
      );
    }

    try {
      final encoded = Uint8List.fromList(buffer.asTypedList(encodedLength));
      return TransferableTypedData.fromList([encoded]);
    } finally {
      bindings.free(buffer);
    }
  } finally {
    calloc.free(outputPointer);
    calloc.free(outputLengthPointer);
  }
}

/// Direct-encode contract: the yuv420 arm of [_encodeOnPoolWorker].
/// `args` is `[srcAddress, srcCapacity, width, height, quality, 'yuv420']`.
TransferableTypedData _encodeYuv420OnPoolWorker(
  DynamicLibrary lib,
  List<Object?> args,
) {
  final bindings = CeyxEncodeBindings.fromLibrary(lib);

  final sourcePointer = Pointer<Uint8>.fromAddress(args[0] as int);
  final srcCapacity = args[1] as int;
  final width = args[2] as int;
  final height = args[3] as int;
  final quality = args[4] as int;

  final outputPointer = calloc<Pointer<Uint8>>();
  final outputLengthPointer = calloc<Size>();
  try {
    final result = bindings.jpegYuv420(
      sourcePointer,
      srcCapacity,
      width,
      height,
      quality,
      outputPointer,
      outputLengthPointer,
    );

    if (result != CeyxEncodeErrorCode.success) {
      // Contract: *out is NULL and *out_len is 0 on failure, so nothing to
      // free here.
      throw CeyxEncodeException(result, bindings.errorName(result));
    }

    final buffer = outputPointer.value;
    final encodedLength = outputLengthPointer.value;
    if (buffer == nullptr || encodedLength == 0) {
      throw CeyxEncodeException(
        CeyxEncodeErrorCode.encodeFailed,
        bindings.errorName(CeyxEncodeErrorCode.encodeFailed),
      );
    }

    try {
      final encoded = Uint8List.fromList(buffer.asTypedList(encodedLength));
      return TransferableTypedData.fromList([encoded]);
    } finally {
      bindings.free(buffer);
    }
  } finally {
    calloc.free(outputPointer);
    calloc.free(outputLengthPointer);
  }
}

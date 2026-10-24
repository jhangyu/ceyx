import 'dart:async';
import 'dart:isolate';
import 'dart:ui' show IsolateNameServer;

/// Lets a test decide when a fake pool worker answers, instead of the worker
/// answering after a fixed delay.
///
/// A fake worker that receives a job whose path starts with [heldJobPrefix]
/// calls [holdUntilReleased]: it reports the job to the test's [HeldJobGate]
/// and answers only when the test calls [HeldJobGate.release]. The test
/// awaits [HeldJobGate.reached] to know the job is on a worker, so every
/// "the job is in flight now" step is a received message, not a guess.
///
/// Worker isolates share no Dart state with the test, so the gate's port is
/// found by name through [IsolateNameServer].
const String heldJobPrefix = 'hold:';

const String _gatePortName = 'ceyx_test_held_job_gate';

class HeldJobGate {
  HeldJobGate() {
    IsolateNameServer.removePortNameMapping(_gatePortName);
    if (!IsolateNameServer.registerPortWithName(
      _port.sendPort,
      _gatePortName,
    )) {
      throw StateError('cannot register the held-job gate port');
    }
    _port.listen((Object? message) {
      final report = message as List<Object?>;
      final name = report[0] as String;
      _releasePorts[name] = report[1] as SendPort;
      _reachedCompleter(name).complete();
      _heldNames.add(name);
    });
  }

  final ReceivePort _port = ReceivePort();
  final StreamController<String> _heldNames = StreamController<String>();

  /// Every held name, in the order workers reported holding them.
  Stream<String> get heldNames => _heldNames.stream;
  final Map<String, SendPort> _releasePorts = <String, SendPort>{};
  final Map<String, Completer<void>> _reached = <String, Completer<void>>{};

  Completer<void> _reachedCompleter(String name) =>
      _reached.putIfAbsent(name, Completer<void>.new);

  /// Completes when a worker holds the job named [name].
  Future<void> reached(String name) => _reachedCompleter(name).future;

  /// Lets the worker holding [name] answer. Fails loudly when no worker holds it.
  void release(String name) {
    final port = _releasePorts.remove(name);
    if (port == null) {
      throw StateError('no worker holds "$name" (held: ${_releasePorts.keys})');
    }
    port.send(null);
  }

  void close() {
    IsolateNameServer.removePortNameMapping(_gatePortName);
    _port.close();
    unawaited(_heldNames.close());
  }
}

/// Worker side: reports [name] to the test's gate and runs [answer] when the
/// test releases it. Fails loudly when no gate is registered.
void holdUntilReleased(String name, void Function() answer) {
  final gate = IsolateNameServer.lookupPortByName(_gatePortName);
  if (gate == null) {
    throw StateError('job "$name" asks to be held but no HeldJobGate exists');
  }
  final release = RawReceivePort();
  release.handler = (Object? _) {
    release.close();
    answer();
  };
  gate.send(<Object?>[name, release.sendPort]);
}

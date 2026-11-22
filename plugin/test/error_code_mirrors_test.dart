import 'dart:io';

import 'package:ceyx/src/dng_decoder_service.dart';
import 'package:ceyx/src/raw_error_codes.dart';
import 'package:flutter_test/flutter_test.dart';

/// Parses `enum <enumName> { kName = -N, ... }` out of a C header. Restating
/// the numbers in the test instead would pass forever while C and Dart drift.
Map<String, int> _parseEnum(String headerPath, String enumName) {
  final source = File(headerPath).readAsStringSync();
  final start = source.indexOf(RegExp('enum $enumName\\s*\\{'));
  expect(start, isNot(-1), reason: 'enum $enumName not found in $headerPath');
  final body = source.substring(
    source.indexOf('{', start) + 1,
    source.indexOf('}', start),
  );
  final withoutComments = body
      .replaceAll(RegExp(r'/\*[\s\S]*?\*/'), '')
      .replaceAll(RegExp(r'//[^\n]*'), '');
  final re = RegExp(r'(k\w+)\s*=\s*(-?\d+)');
  return {
    for (final m in re.allMatches(withoutComments))
      m.group(1)!: int.parse(m.group(2)!),
  };
}

void main() {
  test('DngErrorCode mirrors every enumerator of dng_error_codes.h', () {
    final cValues = _parseEnum(
      '../native/include/dng_error_codes.h',
      'DngErrorCode',
    );
    const dartValues = <String, int>{
      'kDngSuccess': DngErrorCode.success,
      'kDngErrNullPath': DngErrorCode.nullPath,
      'kDngErrParseFailed': DngErrorCode.parseFailed,
      'kDngErrStage3Failed': DngErrorCode.stage3Failed,
      'kDngErrStage4Failed': DngErrorCode.stage4Failed,
      'kDngErrStage2HandoffRestoreFailed':
          DngErrorCode.stage2HandoffRestoreFailed,
      'kDngErrGpuUnavailable': DngErrorCode.gpuUnavailable,
      'kDngErrRgbaAllocFailed': DngErrorCode.rgbaAllocFailed,
      'kDngErrOpcodeListGpuFailed': DngErrorCode.opcodeListGpuFailed,
      'kDngErrDstTooSmall': DngErrorCode.dstTooSmall,
      'kDngErrProbeFailed': DngErrorCode.probeFailed,
      'kDngErrStdException': DngErrorCode.stdException,
      'kDngErrUnknownException': DngErrorCode.unknownException,
    };
    expect(dartValues, cValues);
  });

  test('RawErrorCode values equal the raw_pipeline_contract.h enumerators', () {
    final cValues = _parseEnum(
      '../native/include/raw_pipeline_contract.h',
      'RawErrorCode',
    );
    // kRawErrSizedUnsupported and kRawErrDstTooSmall are intentionally not
    // mirrored (see raw_error_codes.dart); every other enumerator must be.
    const dartValues = <String, int>{
      'kRawSuccess': RawErrorCode.success,
      'kRawErrNullPath': RawErrorCode.nullPath,
      'kRawErrProbeFailed': RawErrorCode.probeFailed,
      'kRawErrParseFailed': RawErrorCode.parseFailed,
      'kRawErrUnpackFailed': RawErrorCode.unpackFailed,
      'kRawErrLayoutUnsupported': RawErrorCode.layoutUnsupported,
      'kRawErrMetadataInvalid': RawErrorCode.metadataInvalid,
      'kRawErrGpuUnavailable': RawErrorCode.gpuUnavailable,
      'kRawErrKernelFailed': RawErrorCode.kernelFailed,
      'kRawErrAllocationFailed': RawErrorCode.allocationFailed,
      'kRawErrSizeOverflow': RawErrorCode.sizeOverflow,
      'kRawErrCancelled': RawErrorCode.cancelled,
    };
    final comparable = {
      for (final entry in cValues.entries)
        if (entry.key != 'kRawErrSizedUnsupported' &&
            entry.key != 'kRawErrDstTooSmall')
          entry.key: entry.value,
    };
    expect(dartValues, comparable);
  });
}

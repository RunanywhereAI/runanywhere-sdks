// SPDX-License-Identifier: Apache-2.0
//
// A live transcription session sends one final result per phrase and one more
// when the audio ends. Every one of them has to reach the app.

import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';
import 'package:runanywhere/foundation/errors/sdk_exception.dart';
import 'package:runanywhere/generated/stt_options.pb.dart';
import 'package:runanywhere/native/native_event_port.dart';
import 'package:runanywhere/public/api/namespaces/stt.dart';
import 'package:runanywhere/public/api/types/events.dart';

STTPartialResult _partial(String text) => STTPartialResult(text: text);
STTPartialResult _final(String text) =>
    STTPartialResult(text: text, isFinal: true);

void main() {
  group('sttSessionEvents', () {
    test(
      'goes on after a final result and completes with the session',
      () async {
        final events = await sttSessionEvents(
          Stream.fromIterable([
            _partial('one'),
            _final('one two'),
            _partial('three'),
            _final('three four'),
          ]),
        ).toList();

        expect(events.map((e) => e.runtimeType), [
          TranscriptionPartial,
          TranscriptionFinal,
          TranscriptionPartial,
          TranscriptionFinal,
          TranscriptionCompleted,
        ]);
        expect(
          events.whereType<TranscriptionFinal>().map(
            (e) => e.transcription.text,
          ),
          ['one two', 'three four'],
        );
      },
    );

    test('reports a failure as failed, after the results before it', () async {
      Stream<STTPartialResult> session() async* {
        yield _final('one two');
        throw SDKException.processingFailed('engine stopped');
      }

      final events = await sttSessionEvents(session()).toList();

      expect(events.map((e) => e.runtimeType), [
        TranscriptionFinal,
        TranscriptionFailed,
      ]);
      expect(
        (events.last as TranscriptionFailed).error.message,
        'engine stopped',
      );
    });

    test('a session without a final result is failed, not completed', () async {
      final events = await sttSessionEvents(
        Stream.fromIterable([_partial('one')]),
      ).toList();

      expect(events.last, isA<TranscriptionFailed>());
    });
  });

  group('NativeEventPort', () {
    test('delivers what was posted right before the close', () async {
      final received = <Uint8List>[];
      final port = NativeEventPort(received.add);

      port.sendPort.send(Uint8List.fromList([1]));
      port.sendPort.send(Uint8List.fromList([2]));
      await port.drainAndClose();

      expect(received, [
        [1],
        [2],
      ]);
    });
  });
}

// SPDX-License-Identifier: Apache-2.0

import 'dart:async';
import 'dart:ffi';
import 'dart:isolate';
import 'dart:typed_data';

/// Receives the event bytes that native code posts from its own threads.
class NativeEventPort {
  NativeEventPort(void Function(Uint8List bytes) onEvent) {
    _port.listen((Object? message) {
      if (message is Uint8List) {
        onEvent(message);
      } else {
        _drained.complete();
      }
    });
  }

  final ReceivePort _port = ReceivePort();
  final Completer<void> _drained = Completer<void>();

  SendPort get sendPort => _port.sendPort;

  int get nativePort => sendPort.nativePort;

  /// Deliver every event posted so far, then close the port.
  ///
  /// A closed port drops the messages still in its queue, and the last
  /// transcript of a session is posted right before the session ends.
  Future<void> drainAndClose() async {
    sendPort.send(null);
    await _drained.future;
    _port.close();
  }
}

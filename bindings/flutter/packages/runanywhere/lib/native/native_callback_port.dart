import 'dart:ffi';
import 'dart:isolate';

import 'package:ffi/ffi.dart';
import 'package:runanywhere/core/native/rac_native.dart';

/// The Dart end of a callback that commons keeps for the life of the process.
///
/// Commons must not hold a `NativeCallable` or a `Pointer.fromFunction` for
/// that long. Both die with their isolate, and the isolate can end while the
/// process goes on: Android does that when the user leaves the app with the Back
/// button. The next call then aborts the app. So commons gets a plain C function
/// of the plugin (`ra_flutter_log_native_port`,
/// `ra_flutter_proto_wakeup_native_port` or `ra_flutter_wakeup_native_port`) and
/// [userData], and the function posts here. A post to a port that is gone does
/// nothing.
class NativeCallbackPort {
  NativeCallbackPort(void Function(Object? message) onMessage) {
    _port.listen(onMessage);
    _target.ref
      ..port = _port.sendPort.nativePort
      ..post = NativeApi.postCObject;
  }

  final ReceivePort _port = ReceivePort();

  // Never freed (16 bytes): commons keeps the pointer when the isolate just
  // ends, and a native thread can be inside the callback while [close] runs.
  final Pointer<RaFlutterCallbackTarget> _target =
      calloc<RaFlutterCallbackTarget>();

  /// The `user_data` that commons has to pass back to the C function.
  Pointer<Void> get userData => _target.cast<Void>();

  /// Stop receiving. Safe while native code still holds [userData].
  void close() => _port.close();
}

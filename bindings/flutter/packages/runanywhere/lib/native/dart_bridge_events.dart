// ignore_for_file: avoid_classes_with_only_static_members

import 'dart:async';
import 'dart:ffi';

import 'package:ffi/ffi.dart';
import 'package:runanywhere/core/native/rac_native.dart';
import 'package:runanywhere/foundation/logging/sdk_logger.dart';
import 'package:runanywhere/generated/ra_result_codes.dart';
import 'package:runanywhere/generated/sdk_events.pb.dart' as event_pb;
import 'package:runanywhere/native/native_callback_port.dart';
import 'package:runanywhere/native/platform_loader.dart';
import 'package:runanywhere/public/events/event_bus.dart';

/// Native bridge for the stable SDKEvent proto-byte stream.
class DartBridgeEvents {
  DartBridgeEvents._();

  static final _logger = SDKLogger('DartBridge.Events');
  static final DartBridgeEvents instance = DartBridgeEvents._();

  static bool _isRegistered = false;
  static int _subscriptionId = 0;
  static NativeCallbackPort? _eventPort;

  /// Thin alias for [EventBus.shared.allEvents] — single canonical bus.
  static Stream<event_pb.SDKEvent> get eventStream => EventBus.shared.allEvents;

  /// Subscribe to the commons process-wide SDKEvent stream.
  ///
  /// Also wires the native publish hook into [EventBus] so that
  /// [EventBus.publish] routes through [rac_sdk_event_publish_proto] first,
  /// mirroring Swift's `CppBridge.Events.publishSDKEvent`.
  static void register() {
    if (_isRegistered) return;

    EventBus.shared.setNativePublish(instance.publish);

    NativeCallbackPort? port;
    try {
      // RacBindings resolves subscribe, unsubscribe, and quiesce as one
      // required ABI set before a port is opened. A stale native
      // artifact therefore cannot create a subscription it cannot retire.
      final bindings = RacNative.bindings;

      port = NativeCallbackPort((_) => _drainSdkEvents());
      final subscriptionId = bindings.rac_sdk_event_subscribe(
        bindings.ra_flutter_proto_wakeup_native_port,
        port.userData,
      );
      if (subscriptionId == 0) {
        port.close();
        _logger.warning('SDKEvent proto subscription returned no handle');
        _isRegistered = true;
        return;
      }

      _eventPort = port;
      port = null;
      _subscriptionId = subscriptionId;
      _isRegistered = true;
      _logger.debug('SDKEvent proto callback registered');
    } catch (_) {
      port?.close();
      _logger.warning('SDKEvent proto registration failed');
      _isRegistered = true;
    }
  }

  static void unregister() {
    if (!_isRegistered) return;

    final port = _eventPort;
    final subscriptionId = _subscriptionId;
    if (port == null || subscriptionId == 0) {
      _eventPort = null;
      _subscriptionId = 0;
      _isRegistered = false;
      return;
    }

    try {
      final bindings = RacNative.bindings;
      bindings.rac_sdk_event_unsubscribe(subscriptionId);
      // Commons dispatches subscriber callbacks after releasing its mutex, so
      // a publisher thread can still be mid-call. Follow the documented
      // rac_sdk_event_stream.h teardown contract (unsubscribe -> quiesce ->
      // close), mirroring the Swift/Kotlin/RN event bridges.
      bindings.rac_sdk_event_quiesce();
      port.close();
    } catch (_) {
      // Fail closed: retain the port and subscription id so a later reset can
      // retry retirement.
      _logger.debug('SDKEvent proto unregistration failed');
      return;
    }

    _eventPort = null;
    _subscriptionId = 0;
    _isRegistered = false;
  }

  StreamSubscription<event_pb.SDKEvent> subscribe(
    void Function(event_pb.SDKEvent event) onEvent, {
    bool Function(event_pb.SDKEvent event)? where,
  }) {
    final stream = where == null ? eventStream : eventStream.where(where);
    return stream.listen(onEvent);
  }

  void emit(event_pb.SDKEvent event) {
    EventBus.shared.addFromNative(event);
  }

  Future<bool> publish(event_pb.SDKEvent event) async {
    final publish = RacNative.bindings.rac_sdk_event_publish_proto;
    if (publish == null) return false;
    return _withProtoBytes(event, (bytes, size) {
      return publish(bytes, size) == RacResultCodes.success;
    });
  }

  Future<event_pb.SDKEvent?> poll() async {
    final poll = RacNative.bindings.rac_sdk_event_poll;
    if (poll == null) return null;

    final out = calloc<RacProtoBuffer>();
    final bindings = RacNative.bindings;
    try {
      bindings.rac_proto_buffer_init(out);
      final code = poll(out);
      if (code != RacResultCodes.success || out.ref.data == nullptr) {
        return null;
      }
      final bytes = out.ref.data
          .asTypedList(out.ref.size)
          .toList(growable: false);
      return event_pb.SDKEvent.fromBuffer(bytes);
    } catch (_) {
      _logger.debug('rac_sdk_event_poll failed');
      return null;
    } finally {
      bindings.rac_proto_buffer_free(out);
      calloc.free(out);
    }
  }

  /// Clear all queued SDK events without affecting active subscriptions.
  ///
  /// Mirrors Swift `CppBridge.SDKEvents.clearQueue()`. Returns `true` when the
  /// commons symbol `rac_sdk_event_clear_queue` was located and invoked.
  bool clearQueue() {
    try {
      final lib = PlatformLoader.loadCommons();
      final fn = lib.lookupFunction<Void Function(), void Function()>(
        'rac_sdk_event_clear_queue',
      );
      fn();
      return true;
    } catch (_) {
      _logger.debug('rac_sdk_event_clear_queue unavailable');
      return false;
    }
  }

  Future<bool> publishFailure({
    required int errorCode,
    required String message,
    required String component,
    required String operation,
    bool recoverable = false,
  }) async {
    final publishFailure = RacNative.bindings.rac_sdk_event_publish_failure;
    if (publishFailure == null) return false;

    final messagePtr = message.toNativeUtf8();
    final componentPtr = component.toNativeUtf8();
    final operationPtr = operation.toNativeUtf8();
    try {
      return publishFailure(
            errorCode,
            messagePtr,
            componentPtr,
            operationPtr,
            recoverable ? 1 : 0,
          ) ==
          RacResultCodes.success;
    } finally {
      calloc.free(messagePtr);
      calloc.free(componentPtr);
      calloc.free(operationPtr);
    }
  }

  bool _withProtoBytes(
    event_pb.SDKEvent event,
    bool Function(Pointer<Uint8> bytes, int size) body,
  ) {
    final bytes = event.writeToBuffer();
    final ptr = calloc<Uint8>(bytes.isEmpty ? 1 : bytes.length);
    try {
      if (bytes.isNotEmpty) {
        ptr.asTypedList(bytes.length).setAll(0, bytes);
      }
      return body(ptr, bytes.length);
    } finally {
      calloc.free(ptr);
    }
  }
}

/// Runs on the wake-up that commons sends for each event.
///
/// The event is read from the canonical SDKEvent queue (`rac_sdk_event_poll`),
/// which holds owned copies. The bytes that commons hands to its callback are
/// only valid during that call ("Callback memory is owned by commons and is
/// valid only for the duration of the callback", `rac_sdk_event_stream.h`).
void _drainSdkEvents() {
  final pollFn = RacNative.bindings.rac_sdk_event_poll;
  if (pollFn == null) return;

  final bindings = RacNative.bindings;
  // Drain in a bounded loop so a single callback fires that fell behind
  // can catch up without unbounded queue growth. The loop terminates as
  // soon as the queue is empty (poll returns ERROR_NOT_FOUND).
  for (var i = 0; i < 1024; i++) {
    final out = calloc<RacProtoBuffer>();
    try {
      bindings.rac_proto_buffer_init(out);
      final code = pollFn(out);
      if (code != RacResultCodes.success || out.ref.data == nullptr) {
        return;
      }
      try {
        final bytes = out.ref.data
            .asTypedList(out.ref.size)
            .toList(growable: false);
        DartBridgeEvents.instance.emit(event_pb.SDKEvent.fromBuffer(bytes));
      } catch (_) {
        SDKLogger('DartBridge.Events').warning('Failed to decode SDKEvent');
      }
    } finally {
      bindings.rac_proto_buffer_free(out);
      calloc.free(out);
    }
  }
}

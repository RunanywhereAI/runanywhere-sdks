import 'dart:async';

import 'package:runanywhere/adapters/http_client_adapter.dart';
import 'package:runanywhere/foundation/logging/sdk_logger.dart';

/// Sends the device registrations commons asks for.
///
/// A Dart FFI callback cannot wait for the network (no equivalent of Swift's
/// DispatchSemaphore or Kotlin's blocking HttpURLConnection), so commons is told
/// at once that the device is registered and the request follows. [onFailure]
/// takes that back when the request fails.
class DeviceRegistrationSender {
  DeviceRegistrationSender({required this.onFailure});

  final void Function() onFailure;

  static final _logger = SDKLogger('DartBridge.Device.HTTP');

  /// Captured, not sent yet.
  _Registration? _captured;

  /// The registration whose outcome counts, until it has one or the SDK shuts
  /// down.
  _Registration? _open;

  /// Keep a request; it goes out when the call into commons has returned.
  ///
  /// Not while another one is on its way. Sending it can renew the token, and
  /// commons may ask for a registration after that. The one on its way has the
  /// new token, and a second one could renew it again, without end.
  void capture({
    required String endpoint,
    required String body,
    required bool requiresAuth,
  }) {
    final isSending = _open != null && _captured == null;
    if (isSending) return;
    _captured = _open = _Registration(endpoint, body, requiresAuth);
    scheduleMicrotask(flush);
  }

  /// Send the captured request now, if there is one, and wait for its outcome.
  Future<void> flush() async {
    final registration = _captured;
    if (registration == null) return;
    _captured = null;

    final accepted = await _send(registration);
    if (!identical(registration, _open)) return;
    _open = null;
    if (!accepted) onFailure();
  }

  /// End of the SDK's lifetime. A registration without an outcome counts as
  /// failed, because nobody is left to hear about it.
  void stop() {
    if (_open == null) return;
    _captured = _open = null;
    onFailure();
  }

  Future<bool> _send(_Registration registration) async {
    _logger.debug('Device registration POST started');
    try {
      // The shared adapter owns the backend URL and the header rules. The body
      // and credentials must never be replayed to a redirect target.
      final response = await HTTPClientAdapter.shared.send(
        method: 'POST',
        path: registration.endpoint,
        body: registration.body,
        requiresAuth: registration.requiresAuth,
        followRedirects: false,
      );
      // 409: the backend already knows this device.
      final accepted = response.isSuccess || response.statusCode == 409;
      final outcome = accepted ? 'successful' : 'failed';
      final message =
          'Device registration $outcome (status=${response.statusCode})';
      accepted ? _logger.debug(message) : _logger.warning(message);
      return accepted;
    } catch (_) {
      _logger.warning('Device registration HTTP request failed');
      return false;
    }
  }
}

class _Registration {
  const _Registration(this.endpoint, this.body, this.requiresAuth);

  final String endpoint;
  final String body;
  final bool requiresAuth;
}

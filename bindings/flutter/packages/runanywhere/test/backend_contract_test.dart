// SPDX-License-Identifier: Apache-2.0
//
// The requests this SDK sends to the RunAnywhere backend: path, method and
// headers. Sign-in, token refresh and model assignments are sent by the C++
// core and covered by `core/tests/test_backend_contract.cpp`; Dart sends device
// registration and telemetry, both through `HTTPClientAdapter`.

import 'dart:convert';
import 'dart:io' show File;
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';
import 'package:runanywhere/adapters/http_client_adapter.dart';
import 'package:runanywhere/foundation/constants/sdk_constants.dart';
import 'package:runanywhere/foundation/errors/sdk_exception.dart';
import 'package:runanywhere/native/dart_bridge_telemetry.dart';
import 'package:runanywhere/public/configuration/sdk_environment.dart';
import 'package:runanywhere/public/runanywhere.dart';

const _registerPath = '/api/v1/devices/register';
const _telemetryPath = '/api/v2/sdk/telemetry/llm';
const _sdkVersion = '1.2.3';

HttpClientResponse _response(int status, [String body = '{}']) =>
    HttpClientResponse(
      statusCode: status,
      headers: const <String, String>{},
      bodyBytes: Uint8List.fromList(utf8.encode(body)),
    );

void main() {
  // A fresh adapter per test is not possible: it is process-wide by design.
  final adapter = HTTPClientAdapter.shared;
  final originalTransport = adapter.transport;
  final originalHeaders = adapter.defaultHeaders;
  late List<HttpRequestSpec> requests;
  late List<int> statuses;

  setUp(() {
    requests = <HttpRequestSpec>[];
    statuses = <int>[];
    adapter.transport = (request) async {
      requests.add(request);
      return _response(statuses.isEmpty ? 200 : statuses.removeAt(0));
    };
    // The names the core returns from `rac_http_default_headers`.
    adapter.defaultHeaders = () => <String, String>{
      'Content-Type': 'application/json',
      'Accept': 'application/json',
      'X-SDK-Client': 'RunAnywhereSDK',
      'X-SDK-Version': _sdkVersion,
    };
  });

  tearDown(() {
    adapter.shutdown();
    adapter.transport = originalTransport;
    adapter.defaultHeaders = originalHeaders;
  });

  void expectCommonHeaders(HttpRequestSpec request) {
    expect(request.headers['Content-Type'], 'application/json');
    expect(request.headers['Accept'], 'application/json');
    expect(request.headers['X-Platform'], SDKConstants.platform);
    expect(request.headers['X-SDK-Client'], 'RunAnywhereSDK');
    expect(request.headers['X-SDK-Version'], _sdkVersion);
  }

  test('signed in: registration and telemetry carry the JWT', () async {
    adapter.configure(baseURL: 'https://backend.test/', apiKey: 'test-key');
    adapter.setTokenResolver(({required bool requiresAuth}) async => 'jwt');

    for (final path in <String>[_registerPath, _telemetryPath]) {
      await adapter.send(
        method: 'POST',
        path: path,
        body: '{"a":1}',
        requiresAuth: true,
      );
      final request = requests.removeLast();
      expect(request.method, 'POST');
      expect(request.url, 'https://backend.test$path');
      expect(utf8.decode(request.body!), '{"a":1}');
      expect(request.followRedirects, isFalse);
      expectCommonHeaders(request);
      expect(request.headers['apikey'], 'test-key');
      expect(request.headers['Authorization'], 'Bearer jwt');
    }
  });

  test('keyless: telemetry goes out without any credential', () async {
    adapter.configure(baseURL: 'https://backend.test', apiKey: '');

    await adapter.send(method: 'POST', path: _telemetryPath, body: '{}');

    expect(requests.single.url, 'https://backend.test$_telemetryPath');
    expectCommonHeaders(requests.single);
    expect(requests.single.headers.containsKey('apikey'), isFalse);
    expect(requests.single.headers.containsKey('Authorization'), isFalse);
  });

  test('nothing that needs an account is sent without a token', () async {
    adapter.configure(baseURL: 'https://backend.test', apiKey: 'test-key');
    adapter.setTokenResolver(({required bool requiresAuth}) async => null);

    for (final path in <String>[_registerPath, _telemetryPath]) {
      await expectLater(
        adapter.send(
          method: 'POST',
          path: path,
          body: '{}',
          requiresAuth: true,
        ),
        throwsA(isA<HttpClientException>()),
      );
    }

    expect(requests, isEmpty);
  });

  test('a held token is used only when there is no current one', () async {
    adapter.configure(baseURL: 'https://backend.test', apiKey: 'test-key');

    for (final current in <String?>[null, '', 'jwt']) {
      adapter.setTokenResolver(({required bool requiresAuth}) async => current);
      await adapter.send(
        method: 'POST',
        path: _telemetryPath,
        body: '{}',
        requiresAuth: true,
        heldToken: 'held',
      );
    }
    await adapter.send(
      method: 'POST',
      path: _telemetryPath,
      body: '{}',
      heldToken: 'held',
    );

    expect(
      requests.map((request) => request.headers['Authorization']),
      <String?>['Bearer held', 'Bearer held', 'Bearer jwt', null],
    );
  });

  test('a repeated shutdown keeps the held token', () async {
    for (final token in <String?>['held', null, '']) {
      DartBridgeTelemetry.holdToken(token);
      expect(DartBridgeTelemetry.heldToken, 'held');
    }

    await DartBridgeTelemetry.shutdown();

    expect(DartBridgeTelemetry.heldToken, isNull);
  });

  // `DartBridge.shutdown` needs the native library as well.
  test('shutdown keeps the token for the last batch', () {
    final bridge = File('lib/native/dart_bridge.dart').readAsStringSync();
    final hold = bridge.indexOf('DartBridgeTelemetry.holdToken(');

    expect(hold, isNonNegative);
    expect(
      hold,
      lessThan(bridge.indexOf('DartBridgeState.instance.shutdown(')),
    );
  });

  test('a 401 is retried once with the refreshed token', () async {
    adapter.configure(baseURL: 'https://backend.test', apiKey: 'test-key');
    adapter.setTokenResolver(({required bool requiresAuth}) async => 'old');
    adapter.setRefreshCallback(() async => 'new');
    statuses.addAll(<int>[401, 201]);

    final response = await adapter.send(
      method: 'POST',
      path: _telemetryPath,
      body: '{}',
      requiresAuth: true,
    );

    expect(response.statusCode, 201);
    expect(
      requests.map((request) => request.headers['Authorization']),
      <String>['Bearer old', 'Bearer new'],
    );
    expect(requests.map((request) => request.url).toSet(), hasLength(1));
  });

  test('without a backend URL nothing is sent', () async {
    adapter.configure(baseURL: '', apiKey: '');

    await expectLater(
      adapter.send(method: 'POST', path: _telemetryPath, body: '{}'),
      throwsA(isA<HttpClientException>()),
    );
    expect(requests, isEmpty);
  });

  test('an unspecified environment is refused, not read as development', () {
    expect(
      RunAnywhere.initialize(
        environment: SDKEnvironment.SDK_ENVIRONMENT_UNSPECIFIED,
      ),
      throwsA(isA<SDKException>()),
    );
  });

  // The senders need the native library, so their use of the adapter is checked
  // in the source.
  test('registration and telemetry use the shared adapter and URL', () {
    final device = File(
      'lib/native/dart_bridge_device.dart',
    ).readAsStringSync();
    final telemetry = File(
      'lib/native/dart_bridge_telemetry.dart',
    ).readAsStringSync();
    final publicApi = File('lib/public/runanywhere.dart').readAsStringSync();

    for (final sender in <String>[device, telemetry]) {
      expect(sender, contains('HTTPClientAdapter.shared.send('));
      expect(sender, isNot(contains('HttpClient()')));
      expect(sender, isNot(contains('productionBaseUrl')));
    }
    expect(
      publicApi,
      contains('final baseURL = DartBridgeState.instance.baseURL;'),
    );
    expect(publicApi, contains("baseURL: baseURL ?? '',"));
  });

  test('a registration outside of the start is sent too', () {
    final device = File(
      'lib/native/dart_bridge_device.dart',
    ).readAsStringSync();
    final callback = device.substring(device.indexOf('int _httpPostCallback('));
    expect(
      callback,
      contains(
        'scheduleMicrotask(DartBridgeDevice.flushPendingRegistrationPost);',
      ),
    );
  });
}

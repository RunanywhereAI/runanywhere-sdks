// SPDX-License-Identifier: Apache-2.0
//
// How the SDK renews the access token: which requests it sends, what it does with
// the answers, and that nobody is blocked meanwhile.

import 'dart:async';
import 'dart:convert';
import 'dart:io' show File;
import 'dart:typed_data';

import 'package:flutter_test/flutter_test.dart';
import 'package:runanywhere/adapters/http_client_adapter.dart';
import 'package:runanywhere/foundation/constants/sdk_constants.dart';
import 'package:runanywhere/generated/ra_result_codes.dart';
import 'package:runanywhere/native/token_renewal.dart';

const _refreshUrl = 'https://backend.test/api/v1/auth/sdk/refresh';
const _signInUrl = 'https://backend.test/api/v1/auth/sdk/authenticate';

/// The account as commons keeps it. An answer is the new access token itself.
class _FakeAccount implements AuthAccount {
  @override
  int sessionId = 1;
  @override
  String? baseURL = 'https://backend.test';
  @override
  String? apiKey = 'test-key';
  @override
  bool needsRefresh = true;

  String? _accessToken = 'old';
  int tokenReads = 0;

  /// Another isolate does this just before the token is read for the second time.
  void Function()? beforeSecondRead;

  @override
  String? get accessToken {
    if (++tokenReads == 2) beforeSecondRead?.call();
    return _accessToken;
  }

  set accessToken(String? token) => _accessToken = token;

  String? refreshRequest = 'refresh-request';

  /// What commons says to the next answer to a refresh.
  int refreshResult = RacResultCodes.success;

  void signOut() {
    sessionId++;
    accessToken = null;
  }

  /// Another isolate does this just after the request is built.
  void Function()? afterRefreshRequest;

  @override
  String? buildRefreshRequest() {
    final request = refreshRequest;
    afterRefreshRequest?.call();
    return request;
  }

  @override
  String? buildSignInRequest() => 'sign-in-request';

  @override
  int handleAnswer(int session, String answer, {required bool isRefresh}) {
    if (session != sessionId) return RacResultCodes.errorCancelled;
    if (isRefresh && refreshResult != RacResultCodes.success) {
      return refreshResult;
    }
    accessToken = answer;
    needsRefresh = false;
    return RacResultCodes.success;
  }

  /// Another isolate does this just before the tokens are dropped.
  void Function()? beforeClear;

  @override
  void clear(int session) {
    beforeClear?.call();
    if (session == sessionId) signOut();
  }

  /// The session that the calls into commons belong to now.
  int? boundSession;

  @override
  T inSession<T>(int session, T Function() action) {
    boundSession = session;
    try {
      return action();
    } finally {
      boundSession = null;
    }
  }
}

HttpClientResponse _response(int status, [String body = '']) =>
    HttpClientResponse(
      statusCode: status,
      headers: const <String, String>{},
      bodyBytes: Uint8List.fromList(utf8.encode(body)),
    );

void main() {
  final adapter = HTTPClientAdapter.shared;
  final originalTransport = adapter.transport;
  final originalHeaders = adapter.defaultHeaders;
  late _FakeAccount account;
  late TokenRenewal renewal;
  late List<HttpRequestSpec> requests;

  /// The answer to each request, in order. An exception is a network failure.
  late List<Object> answers;

  List<String> urls() => requests.map((request) => request.url).toList();

  setUp(() {
    account = _FakeAccount();
    renewal = TokenRenewal(account);
    requests = <HttpRequestSpec>[];
    answers = <Object>[];
    adapter.configure(baseURL: 'https://backend.test', apiKey: 'test-key');
    adapter.defaultHeaders = () => <String, String>{
      'Content-Type': 'application/json',
    };
    adapter.transport = (request) async {
      requests.add(request);
      final answer = answers.removeAt(0);
      if (answer is HttpClientResponse) return answer;
      throw answer;
    };
  });

  tearDown(() {
    adapter.shutdown();
    adapter.transport = originalTransport;
    adapter.defaultHeaders = originalHeaders;
  });

  /// Holds every request until the test answers it.
  List<Completer<HttpClientResponse>> holdRequests() {
    final held = <Completer<HttpClientResponse>>[];
    adapter.transport = (request) {
      requests.add(request);
      final answer = Completer<HttpClientResponse>();
      held.add(answer);
      return answer.future;
    };
    return held;
  }

  test('a token that still lasts is used as it is', () async {
    account.needsRefresh = false;

    expect(await renewal.freshToken(), 'old');
    expect(requests, isEmpty);
  });

  test('nobody signed in: no token, and no request', () async {
    account.signOut();

    expect(await renewal.freshToken(), isNull);
    expect(requests, isEmpty);
  });

  test('the refresh request goes to the backend with the key', () async {
    answers.add(_response(200, 'new'));

    expect(await renewal.freshToken(), 'new');

    final request = requests.single;
    expect(request.method, 'POST');
    expect(request.url, _refreshUrl);
    expect(utf8.decode(request.body!), 'refresh-request');
    expect(request.followRedirects, isFalse);
    expect(request.headers['Content-Type'], 'application/json');
    expect(request.headers['X-Platform'], SDKConstants.platform);
    expect(request.headers['apikey'], 'test-key');
    expect(request.headers.containsKey('Authorization'), isFalse);
  });

  test('the isolate stays free, and callers share the renewal', () async {
    final held = holdRequests();
    final tokens = <String?>[];
    for (var caller = 0; caller < 3; caller++) {
      unawaited(renewal.freshToken().then(tokens.add));
    }
    var isolateIsFree = false;
    Timer.run(() => isolateIsFree = true);
    await pumpEventQueue();

    expect(isolateIsFree, isTrue);
    expect(tokens, isEmpty);
    expect(held, hasLength(1));

    held.single.complete(_response(200, 'new'));
    await pumpEventQueue();
    expect(tokens, <String>['new', 'new', 'new']);
    expect(held, hasLength(1));
  });

  // The HTTP client of this isolate still has the backend and the key from before.
  for (final (name, start) in <(String, void Function(_FakeAccount))>[
    ('backend', (account) => account.baseURL = 'https://other.test'),
    ('key', (account) => account.apiKey = 'other-key'),
  ]) {
    test('nothing is sent when the SDK started with another $name', () async {
      start(account);
      expect(await renewal.freshToken(), isNull);
      account.needsRefresh = false;
      expect(await renewal.freshToken(), isNull, reason: 'it is not our token');
      expect(requests, isEmpty);
    });

    test('a start with another $name ends a renewal', () async {
      final held = holdRequests();
      unawaited(renewal.freshToken());
      await pumpEventQueue();
      start(account);
      held.single.complete(_response(401));
      await pumpEventQueue();
      expect(urls(), <String>[_refreshUrl], reason: 'the key does not sign in');
    });
  }

  test('a start with another account just before the token is read', () async {
    account
      ..needsRefresh = false
      ..beforeSecondRead = () => account
        ..sessionId += 1
        ..apiKey = 'other-key'
        ..accessToken = 'other';
    expect(await renewal.freshToken(), isNull);
    expect(account.tokenReads, 2);
  });

  test(
    'a start with our account just after a request for another one',
    () async {
      account
        ..apiKey = 'other-key'
        ..afterRefreshRequest = () => account
          ..sessionId += 1
          ..apiKey = 'test-key';
      expect(await renewal.freshToken(), isNull);
      expect(requests, isEmpty);
    },
  );

  test('each token that runs out is renewed', () async {
    for (final token in <String>['second', 'third']) {
      account.needsRefresh = true;
      answers.add(_response(200, token));
      expect(await renewal.freshToken(), token);
    }
    expect(urls(), <String>[_refreshUrl, _refreshUrl]);
  });

  test('a refresh token the backend refuses: the key signs in', () async {
    for (final status in <int>[400, 401, 403, 422]) {
      requests.clear();
      account
        ..accessToken = 'old'
        ..needsRefresh = true;
      answers.addAll(<Object>[_response(status), _response(200, 'new')]);

      expect(await renewal.freshToken(), 'new', reason: 'status $status');
      expect(urls(), <String>[_refreshUrl, _signInUrl]);
      expect(utf8.decode(requests.last.body!), 'sign-in-request');
      expect(requests.last.followRedirects, isFalse);
    }
  });

  test('no refresh token: the key signs in', () async {
    account.refreshRequest = null;
    answers.add(_response(200, 'new'));

    expect(await renewal.freshToken(), 'new');
    expect(urls(), <String>[_signInUrl]);
  });

  test('an answer without usable tokens: the key signs in', () async {
    account.refreshResult = -1;
    answers.addAll(<Object>[_response(200, '{}'), _response(200, 'new')]);

    expect(await renewal.freshToken(), 'new');
    expect(urls(), <String>[_refreshUrl, _signInUrl]);
  });

  test('tokens that cannot be stored: no second try with the key', () async {
    account.refreshResult = RacResultCodes.errorSecureStorageFailed;
    answers.add(_response(200, 'new'));

    await renewal.freshToken();
    expect(urls(), <String>[_refreshUrl]);
  });

  test('neither the tokens nor the key are taken: signed out', () async {
    for (final status in <int>[401, 403]) {
      account
        ..accessToken = 'old'
        ..needsRefresh = true;
      answers.addAll(<Object>[_response(401), _response(status)]);

      expect(await renewal.freshToken(), isNull);
      expect(account.accessToken, isNull);
    }
  });

  test('a refused key does not sign out the next account', () async {
    account.beforeClear = () {
      account
        ..signOut()
        ..accessToken = 'other';
    };
    answers.addAll(<Object>[_response(401), _response(401)]);

    expect(await renewal.freshToken(), isNull);
    expect(account.accessToken, 'other');
  });

  test('a backend that cannot answer now leaves the token', () async {
    final failures = <Object>[
      _response(408),
      _response(429),
      _response(500),
      _response(503),
      HttpClientException('offline'),
    ];
    for (final failure in failures) {
      answers.add(failure);
      expect(await renewal.freshToken(), 'old');
    }
    expect(urls().toSet(), <String>{_refreshUrl});
    expect(requests, hasLength(failures.length), reason: 'each caller tries');

    for (final failure in failures) {
      answers.addAll(<Object>[_response(401), failure]);
      expect(await renewal.freshToken(), 'old');
    }
  });

  test('a sign-out meanwhile wins', () async {
    // The refresh is on its way, then the sign-in.
    for (final before in <int>[0, 1]) {
      account = _FakeAccount();
      renewal = TokenRenewal(account);
      final held = holdRequests();
      final token = renewal.freshToken();
      await pumpEventQueue();
      if (before == 1) {
        held.first.complete(_response(401));
        await pumpEventQueue();
      }

      account.signOut();
      held.last.complete(_response(before == 1 ? 401 : 200, 'new'));

      expect(await token, isNull);
      expect(account.accessToken, isNull);
      expect(account.sessionId, 2, reason: 'the next session is not dropped');
      expect(held, hasLength(before + 1));
    }
  });

  test('the next account does not wait for the one before it', () async {
    final held = holdRequests();
    final first = renewal.freshToken();
    await pumpEventQueue();
    account.signOut();
    account.accessToken = 'other';
    final second = renewal.freshToken();
    await pumpEventQueue();
    expect(held, hasLength(2));

    held.last.complete(_response(200, 'other-new'));
    expect(await second, 'other-new');
    held.first.complete(_response(200, 'new'));
    expect(await first, isNull, reason: 'that request had another account');
    expect(account.accessToken, 'other-new');
  });

  test('a token that commons renewed meanwhile stays', () async {
    final held = holdRequests();
    final token = renewal.freshToken();
    await pumpEventQueue();
    account
      ..accessToken = 'from-commons'
      ..needsRefresh = false;

    held.single.complete(_response(401));
    expect(await token, 'from-commons');
    expect(held, hasLength(1));
  });

  test('commons can wait until no renewal is running', () async {
    final held = holdRequests();
    unawaited(renewal.freshToken());
    final seen = renewal.whenIdle(
      () => (account.accessToken, account.boundSession),
    );
    await pumpEventQueue();
    held.single.complete(_response(200, 'new'));
    expect(await seen, ('new', 1), reason: 'its calls are for this session');
    expect(account.boundSession, isNull);
  });

  test('without a renewal it does not wait', () {
    var done = false;
    unawaited(renewal.whenIdle(() => done = true));
    expect(done, isTrue, reason: 'no renewal can start in between');
  });

  test('a shutdown waits for the renewals of all accounts', () async {
    final held = holdRequests();
    unawaited(renewal.freshToken());
    var done = false;
    unawaited(renewal.idle().then((_) => done = true));
    await pumpEventQueue();
    // Another account asks for a token before the first one has its answer.
    account.signOut();
    account.accessToken = 'other';
    unawaited(renewal.freshToken());

    held.first.complete(_response(200, 'new'));
    await pumpEventQueue();
    expect(done, isFalse);
    held.last.complete(_response(200, 'other-new'));
    await pumpEventQueue();
    expect(done, isTrue);
  });

  for (final (name, change) in <(String, void Function(_FakeAccount))>[
    ('a sign-out', (account) => account.signOut()),
    (
      'a start with another account',
      (account) => account
        ..sessionId += 1
        ..apiKey = 'other-key',
    ),
  ]) {
    test('commons does nothing for the account from before $name', () async {
      final held = holdRequests();
      unawaited(renewal.freshToken());
      var ran = false;
      final action = renewal.whenIdle(() => ran = true);
      final refused = expectLater(
        action,
        throwsA(isA<OtherAccountException>()),
      );
      await pumpEventQueue();
      change(account);
      held.single.complete(_response(200, 'new'));
      await refused;
      expect(ran, isFalse);
    });
  }

  test('a shutdown keeps the token only of the account of the isolate', () {
    expect(renewal.tokenAsItIs(), 'old', reason: 'also when it runs out soon');
    for (final change in <void Function(_FakeAccount)>[
      (other) => other.baseURL = 'https://other.test',
      (other) => other.apiKey = 'other-key',
      (other) => other.beforeSecondRead = other.signOut,
    ]) {
      final other = _FakeAccount();
      change(other);
      if (other.beforeSecondRead != null) other.accessToken;
      expect(TokenRenewal(other).tokenAsItIs(), isNull);
    }
    expect(requests, isEmpty);
  });

  test('commons does nothing for the account of another isolate', () async {
    account.apiKey = 'other-key';
    var ran = false;
    await expectLater(
      renewal.whenIdle(() => ran = true),
      throwsA(isA<OtherAccountException>()),
    );
    expect(ran, isFalse);
  });

  test('a start without a key and a backend is an account too', () async {
    account
      ..baseURL = null
      ..apiKey = null;
    adapter.configure(baseURL: '', apiKey: '');
    expect(await renewal.whenIdle(() => true), isTrue);
  });

  // The bridge needs the native library, so its side is checked in the source.
  test('requests get their token from here, and shutdown waits', () {
    final auth = File('lib/native/dart_bridge_auth.dart').readAsStringSync();
    expect('_renewal.freshToken()'.allMatches(auth), hasLength(2));
    expect(auth, contains("'rac_auth_clear_session'"));
    for (final blocking in <String>[
      'rac_sdk_get_fresh_access_token',
      'rac_sdk_retry_http',
      'retryHTTP(',
    ]) {
      expect(auth, isNot(contains(blocking)));
    }

    final bridge = File('lib/native/dart_bridge.dart').readAsStringSync();
    final wait = bridge.indexOf('DartBridgeAuth.instance.renewalsDone');
    expect(wait, isNonNegative);
    for (final later in <String>[
      'runCleanup(DartBridgeDevice.shutdown)',
      'DartBridgeTelemetry.holdToken(',
      'DartBridgeState.instance.shutdown(',
    ]) {
      expect(wait, lessThan(bridge.indexOf(later)));
    }
    expect(bridge, contains('DartBridgeAuth.instance.tokenForShutdown()'));
  });

  test('commons uses the token itself only for the account of the isolate', () {
    final auth = File('lib/native/dart_bridge_auth.dart').readAsStringSync();
    expect(auth, contains("'rac_auth_bind_session'"));

    // Each call that signs in or renews inside of commons goes through it.
    String withoutSpaces(String path) =>
        File(path).readAsStringSync().replaceAll(RegExp(r'\s+'), '');
    final publicApi = withoutSpaces('lib/public/runanywhere.dart');
    expect(
      publicApi,
      contains('whenNotRenewing(()=>DartBridge.isInitialized'),
      reason: 'and not in a shutdown that began during the wait',
    );
    expect('retryHTTP'.allMatches(publicApi), hasLength(1));

    // The start waits for the device before it signs in, and another isolate can
    // start meanwhile. What works with the account runs without a wait in between.
    final bridge = withoutSpaces('lib/native/dart_bridge.dart');
    expect(bridge, contains('whenNotRenewing(()=>(_startAccountServices('));
    expect('_startAccountServices('.allMatches(bridge), hasLength(2));
    final signIn = bridge.substring(
      bridge.indexOf('SdkInitResult?_startAccountServices('),
    );
    expect(signIn, contains('DartBridgeState.instance.initialize('));
    expect(signIn, contains('DartBridgeSdkInit.phase2('));
    expect(
      'DartBridgeState.instance.initialize('.allMatches(bridge),
      hasLength(1),
    );
    expect('DartBridgeSdkInit.phase2('.allMatches(bridge), hasLength(1));
    // The registration it asks for goes out before anything else can take it.
    expect(
      bridge,
      contains('DartBridgeDevice.flushPendingRegistrationPost(),),)'),
    );
    expect(bridge, contains('awaitregistration;'));
    final device = withoutSpaces('lib/native/dart_bridge_device.dart');
    expect(
      "'rac_device_manager_set_callbacks'".allMatches(device),
      hasLength(1),
      reason: 'the wait is over then, and another isolate can have set its own',
    );

    final registry = File(
      'lib/native/dart_bridge_model_registry.dart',
    ).readAsStringSync();
    expect(registry, contains('whenNotRenewing(refresh)'));
    expect('_refresh('.allMatches(registry), hasLength(2));
  });
}

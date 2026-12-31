import 'dart:async';

import 'package:runanywhere/adapters/http_client_adapter.dart';
import 'package:runanywhere/foundation/logging/sdk_logger.dart';
import 'package:runanywhere/generated/ra_result_codes.dart';

/// The account commons keeps. Commons writes the token requests and reads the
/// answers.
abstract interface class AuthAccount {
  /// Changes when the account signs out, and when the SDK starts with another
  /// one.
  int get sessionId;

  /// The backend and the API key that the account belongs to.
  String? get baseURL;
  String? get apiKey;

  /// Null when nobody is signed in.
  String? get accessToken;

  /// Whether the access token is about to run out.
  bool get needsRefresh;

  /// Null when there is no refresh token.
  String? buildRefreshRequest();

  String? buildSignInRequest();

  /// Takes the tokens out of an answer and returns the `rac_result_t`. An answer
  /// that comes after [session] ended is dropped.
  int handleAnswer(int session, String answer, {required bool isRefresh});

  /// Drops the tokens, unless [session] ended.
  void clear(int session);

  /// Runs [action], whose calls into commons fail once [session] ended. It has
  /// to be synchronous, because the isolate can be on another thread after an
  /// `await`.
  T inSession<T>(int session, T Function() action);
}

/// Commons has another account than this isolate: that one signed out, or another
/// isolate started the SDK.
class OtherAccountException implements Exception {
  @override
  String toString() => 'Signed out, or started with another account';
}

/// Renews the access token without blocking the isolate.
///
/// Commons renews it too, but its call returns only when the backend has
/// answered. A helper isolate cannot make that call, because it uses callbacks
/// that work only on the isolate that registered them (secure storage and the
/// device). So Dart sends the requests, in the order commons would.
class TokenRenewal {
  TokenRenewal(this._account);

  static const _refreshPath = '/api/v1/auth/sdk/refresh';
  static const _signInPath = '/api/v1/auth/sdk/authenticate';
  static final _logger = SDKLogger('DartBridge.Auth.HTTP');

  final AuthAccount _account;

  ({int session, Future<void> done})? _running;

  /// The access token, renewed first when it is about to run out. After a
  /// renewal that failed it is the token from before. It is null when nobody is
  /// signed in, because the API key that is kept does not bring back an account
  /// that signed out, and when commons has another account than the HTTP client.
  Future<String?> freshToken() async {
    final session = _account.sessionId;
    if (_account.accessToken != null && _account.needsRefresh) {
      await _renewOnce(session);
    }
    // The caller's request belongs to the account it asked for, not to the next
    // one.
    return _tokenOf(session);
  }

  /// The access token as it is, for what is sent after commons dropped it. Null
  /// when nobody is signed in, and when commons has another account than the HTTP
  /// client.
  String? tokenAsItIs() => _tokenOf(_account.sessionId);

  String? _tokenOf(int session) {
    final token = _account.accessToken;
    return _isOurAccount(session) ? token : null;
  }

  /// Waits until no renewal is on its way.
  Future<void> idle() async {
    for (var running = _running; running != null; running = _running) {
      await running.done;
    }
  }

  /// Runs [action] when no renewal is on its way. It is for what commons does
  /// with the token itself: it would send the same refresh token. [action] is
  /// for the account that is signed in now, so it does not run when that signed
  /// out meanwhile, or when commons has another account than the HTTP client.
  Future<T> whenIdle<T>(T Function() action) async {
    final session = _account.sessionId;
    while (_running != null) {
      await idle();
    }
    _requireOurAccount(session);
    return _account.inSession(session, action);
  }

  /// Callers that ask while a renewal of their session is running share it.
  Future<void> _renewOnce(int session) {
    final running = _running;
    if (running != null && running.session == session) return running.done;

    final done = _renew(session)
        .catchError((Object _) => _logger.warning('Token request not sent'))
        .whenComplete(() {
          if (_running?.session == session) _running = null;
        });
    _running = (session: session, done: done);
    return done;
  }

  Future<void> _renew(int session) async {
    final expiring = _account.accessToken;
    // The account can sign out while a request is on its way, and commons can
    // renew the token itself. The answer is of no use then.
    bool isCurrent() =>
        _account.sessionId == session && _account.accessToken == expiring;

    final refreshRequest = _account.buildRefreshRequest();
    if (refreshRequest != null) {
      final answer = await _post(session, _refreshPath, refreshRequest);
      // A busy or broken backend says nothing about the refresh token.
      if (!isCurrent() || _isTemporaryFailure(answer.statusCode)) return;
      if (answer.isSuccess &&
          _endsRenewal(
            _account.handleAnswer(session, answer.body, isRefresh: true),
          )) {
        return;
      }
    }

    // The backend does not take the refresh token any more: sign in with the key.
    final signInRequest = _account.buildSignInRequest();
    if (signInRequest == null) return;
    final answer = await _post(session, _signInPath, signInRequest);
    if (!isCurrent()) return;
    if (answer.isSuccess) {
      _account.handleAnswer(session, answer.body, isRefresh: false);
    } else if (answer.statusCode == 401 || answer.statusCode == 403) {
      // It takes neither the tokens nor the key.
      _account.clear(session);
    }
  }

  /// Whether what commons gave out since [session] was read is for the HTTP client.
  /// Commons is shared by the whole process, the client only by this isolate:
  /// another one can start the SDK with another account at any moment. So the
  /// session is compared last.
  bool _isOurAccount(int session) {
    final client = HTTPClientAdapter.shared;
    return (_account.baseURL ?? '') == client.baseURL &&
        (_account.apiKey ?? '') == client.apiKey &&
        _account.sessionId == session;
  }

  void _requireOurAccount(int session) {
    if (!_isOurAccount(session)) throw OtherAccountException();
  }

  /// [body] is built before the check, so the credentials in it never go to the
  /// backend of another account.
  Future<HttpClientResponse> _post(
    int session,
    String path,
    String body,
  ) async {
    _requireOurAccount(session);
    // The credentials must never be replayed to a redirect target.
    final response = await HTTPClientAdapter.shared.send(
      method: 'POST',
      path: path,
      body: body,
      followRedirects: false,
    );
    if (!response.isSuccess) {
      _logger.warning('Token request failed (status=${response.statusCode})');
    }
    return response;
  }

  bool _isTemporaryFailure(int status) =>
      status == 408 || status == 429 || status >= 500;

  /// Whether signing in with the key would not help after this result: the
  /// tokens are there, they cannot be stored, or the session is over.
  bool _endsRenewal(int result) =>
      result == RacResultCodes.success ||
      result == RacResultCodes.errorSecureStorageFailed ||
      result == RacResultCodes.errorCancelled;
}

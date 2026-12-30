// SPDX-License-Identifier: Apache-2.0
//
// http_client_adapter.dart — thin Dart wrapper around the Phase H
// commons HTTP client C ABI (`rac_http_client_*`,
// `rac_http_request_send`). Replaces the per-SDK libcurl / URLSession
// / HttpURLConnection transports (`HTTPService`, `APIClient`).
//
// Design:
//   * Single curl-backed client handle, created lazily and destroyed
//     on `shutdown()`.
//   * Each `request()` runs on a background isolate via `Isolate.run`
//     so the blocking libcurl call never stalls the UI thread.
//   * The adapter carries the SDK-level request config (baseURL,
//     apiKey, env, access token, default headers) so call sites don't
//     have to reconstruct `Authorization` / `apikey` headers
//     themselves.

import 'dart:async';
import 'dart:convert';
import 'dart:ffi' as ffi;
import 'dart:isolate';
import 'dart:typed_data';

import 'package:ffi/ffi.dart';
import 'package:flutter/foundation.dart' show visibleForTesting;
import 'package:runanywhere/core/native/rac_native.dart';
import 'package:runanywhere/foundation/constants/sdk_constants.dart';
import 'package:runanywhere/foundation/logging/sdk_logger.dart';
import 'package:runanywhere/generated/ra_defaults_pool.dart';
import 'package:runanywhere/generated/ra_result_codes.dart';
import 'package:runanywhere/public/configuration/sdk_environment.dart';

/// Split-header auth overlay, FFI-free so it can be unit-tested without a
/// native library: `apikey` always travels independently of `Authorization`,
/// and `Authorization: Bearer` carries only a JWT access token. A missing
/// token omits the header entirely rather than falling back to the API key
/// (matches Kotlin's `HTTPClientAdapter.buildHeaders`) — collapsing the two
/// turns a missing/expired-token failure into the backend's misleading
/// "Invalid JWT token: Not enough segments".
@visibleForTesting
Map<String, String> buildAuthHeaders({
  required String apiKey,
  String? accessToken,
}) {
  final headers = <String, String>{};
  if (apiKey.isNotEmpty) {
    headers['apikey'] = apiKey;
  }
  if (accessToken != null && accessToken.isNotEmpty) {
    headers['Authorization'] = 'Bearer $accessToken';
  }
  return headers;
}

/// Resolve the bearer token for a request. Requests that do not require auth
/// never attempt token resolution and never send `Authorization`. Exposed
/// for testing — pure aside from the injected [tokenResolver] callback, so
/// the API-key-only / JWT-only / keyless / expired-token /
/// resolver-failure matrix can be characterized without FFI.
@visibleForTesting
Future<String?> resolveAccessToken({
  required bool requiresAuth,
  String? cachedAccessToken,
  Future<String?> Function({required bool requiresAuth})? tokenResolver,
  void Function(Object error)? onResolverError,
}) async {
  if (!requiresAuth) return null;
  if (tokenResolver == null) return cachedAccessToken;
  try {
    return await tokenResolver(requiresAuth: true);
  } catch (error) {
    onResolverError?.call(error);
    return null;
  }
}

/// Minimal response container, platform-agnostic.
class HttpClientResponse {
  HttpClientResponse({
    required this.statusCode,
    required this.headers,
    required this.bodyBytes,
    this.elapsedMs = 0,
  });

  final int statusCode;
  final Map<String, String> headers;
  final Uint8List bodyBytes;
  final int elapsedMs;

  /// Lazily-decoded UTF-8 body. Safe on binary payloads (returns
  /// replacement chars), but callers that need bytes should use
  /// [bodyBytes] directly.
  String get body => utf8.decode(bodyBytes, allowMalformed: true);

  bool get isSuccess => statusCode >= 200 && statusCode < 300;
}

/// One request as it goes to the native client: immutable, so it can be shipped
/// to the worker isolate.
class HttpRequestSpec {
  const HttpRequestSpec({
    required this.method,
    required this.url,
    required this.headers,
    required this.body,
    required this.timeoutMs,
    required this.followRedirects,
  });

  final String method;
  final String url;
  final Map<String, String> headers;
  final Uint8List? body;
  final int timeoutMs;
  final bool followRedirects;
}

class _HttpRequestResult {
  const _HttpRequestResult({
    required this.rc,
    required this.status,
    required this.headers,
    required this.body,
    required this.elapsedMs,
  });

  final int rc;
  final int status;
  final Map<String, String> headers;
  final Uint8List body;
  final int elapsedMs;
}

/// Sends one request through the native HTTP client.
typedef HttpTransport =
    Future<HttpClientResponse> Function(HttpRequestSpec request);

class _HttpAdapterSnapshot {
  const _HttpAdapterSnapshot({
    required this.generation,
    required this.baseURL,
    required this.apiKey,
    required this.environment,
    required this.accessToken,
    required this.timeoutMs,
    required this.tokenResolver,
    required this.refreshTokenCallback,
  });

  final int generation;
  final String baseURL;
  final String apiKey;
  final SDKEnvironment environment;
  final String? accessToken;
  final int timeoutMs;
  final Future<String?> Function({required bool requiresAuth})? tokenResolver;
  final Future<String?> Function()? refreshTokenCallback;
}

/// High-level HTTP client shared across the Flutter SDK.
///
/// Usage:
/// ```dart
/// HTTPClientAdapter.shared.configure(
///   baseURL: 'https://api.runanywhere.ai',
///   apiKey: '...',
///   environment: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
/// );
/// final resp = await HTTPClientAdapter.shared.post(
///   '/api/v1/devices/register',
///   body: {'device_id': 'abc'},
/// );
/// ```
class HTTPClientAdapter {
  HTTPClientAdapter._();

  static final HTTPClientAdapter shared = HTTPClientAdapter._();

  static const int defaultTimeoutMs = RADefaultsNetwork.adapterTimeoutMs;

  final SDKLogger _logger = SDKLogger('HTTPClientAdapter');

  String _baseURL = '';
  String _apiKey = '';
  SDKEnvironment _environment = SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION;
  String? _accessToken;
  int _timeoutMs = defaultTimeoutMs;

  int _configurationGeneration = 0;

  /// The adapter's two native calls. Unit tests replace them because they run
  /// without the native library.
  @visibleForTesting
  HttpTransport transport = _sendNative;
  @visibleForTesting
  Map<String, String> Function() defaultHeaders = _commonsDefaultHeaders;

  // Per-request token resolver (injected by auth bridge to avoid a
  // cyclic import between this adapter and DartBridgeAuth).
  Future<String?> Function({required bool requiresAuth})? _tokenResolver;
  Future<String?> Function()? _refreshTokenCallback;

  // --------------------------------------------------------------------------
  // Configuration
  // --------------------------------------------------------------------------

  void configure({
    required String baseURL,
    required String apiKey,
    SDKEnvironment environment = SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
    int timeoutMs = defaultTimeoutMs,
  }) {
    _configurationGeneration++;
    _baseURL = baseURL;
    _apiKey = apiKey;
    _environment = environment;
    _timeoutMs = timeoutMs;
    _logger.info('Configured for ${environment.name} environment');
  }

  void setToken(String? token) {
    _accessToken = token;
  }

  String? get accessToken => _accessToken;

  String get baseURL => _baseURL;

  SDKEnvironment get environment => _environment;

  String get apiKey => _apiKey;

  bool get isConfigured => _baseURL.isNotEmpty;

  /// Wire in a token resolver so `requiresAuth: true` requests can
  /// trigger token refresh without this adapter importing the auth
  /// bridge directly.
  void setTokenResolver(
    Future<String?> Function({required bool requiresAuth}) resolver,
  ) {
    _tokenResolver = resolver;
  }

  /// Hook invoked after a 401 to let the auth bridge refresh the
  /// token and return a new one.
  void setRefreshCallback(Future<String?> Function() onRefresh) {
    _refreshTokenCallback = onRefresh;
  }

  // --------------------------------------------------------------------------
  // Public request API
  // --------------------------------------------------------------------------

  /// Low-level raw request. Caller owns URL + headers + body.
  Future<HttpClientResponse> rawRequest({
    required String method,
    required String url,
    Map<String, String>? headers,
    Uint8List? body,
    int? timeoutMs,
    bool followRedirects = true,
  }) async {
    final requestHeaders = headers ?? const <String, String>{};
    final spec = HttpRequestSpec(
      method: method.toUpperCase(),
      url: url,
      headers: requestHeaders,
      body: body,
      timeoutMs: timeoutMs ?? _timeoutMs,
      // Enforce the credential policy at the lowest Dart transport boundary.
      // This also protects internal callers that intentionally use rawRequest.
      followRedirects: _redirectsAllowedForHeaders(
        followRedirects,
        requestHeaders,
      ),
    );
    _logger.debug('${spec.method} HTTP request');
    return transport(spec);
  }

  /// Send a request resolving SDK URL / auth / default header rules.
  ///
  /// [heldToken] is an access token the caller kept from earlier. It is used
  /// only when there is no current one, as after a shutdown.
  Future<HttpClientResponse> send({
    required String method,
    required String path,
    Map<String, String>? headers,
    Object? body,
    bool requiresAuth = false,
    int? timeoutMs,
    bool followRedirects = true,
    String? heldToken,
  }) async {
    final snapshot = _snapshot();
    if (snapshot.baseURL.isEmpty) {
      throw HttpClientException('HTTPClientAdapter not configured');
    }

    final url = _buildFullURL(path, snapshot.baseURL);
    final resolvedHeaders = await _buildHeaders(
      snapshot: snapshot,
      path: path,
      extra: headers,
      requiresAuth: requiresAuth,
      heldToken: heldToken,
    );
    _requireCurrentConfiguration(snapshot.generation);
    final encodedBody = _encodeBody(body);

    var response = await rawRequest(
      method: method,
      url: url,
      headers: resolvedHeaders,
      body: encodedBody,
      timeoutMs: timeoutMs ?? snapshot.timeoutMs,
      followRedirects: _redirectsAllowedForHeaders(
        followRedirects,
        resolvedHeaders,
      ),
    );
    _requireCurrentConfiguration(snapshot.generation);

    // Retry-once on 401 after a token refresh.
    if (response.statusCode == 401 &&
        requiresAuth &&
        snapshot.refreshTokenCallback != null) {
      try {
        _requireCurrentConfiguration(snapshot.generation);
        final newToken = await snapshot.refreshTokenCallback!.call();
        _requireCurrentConfiguration(snapshot.generation);
        if (newToken != null && newToken.isNotEmpty) {
          _accessToken = newToken;
          final retryHeaders = Map<String, String>.from(resolvedHeaders);
          retryHeaders['Authorization'] = 'Bearer $newToken';
          response = await rawRequest(
            method: method,
            url: url,
            headers: retryHeaders,
            body: encodedBody,
            timeoutMs: timeoutMs ?? snapshot.timeoutMs,
            followRedirects: _redirectsAllowedForHeaders(
              followRedirects,
              retryHeaders,
            ),
          );
          _requireCurrentConfiguration(snapshot.generation);
        }
      } catch (_) {
        _requireCurrentConfiguration(snapshot.generation);
        _logger.warning('Token refresh failed');
      }
    }

    return response;
  }

  Future<HttpClientResponse> post(
    String path, {
    Object? body,
    Map<String, String>? headers,
    bool requiresAuth = false,
    int? timeoutMs,
  }) => send(
    method: 'POST',
    path: path,
    body: body,
    headers: headers,
    requiresAuth: requiresAuth,
    timeoutMs: timeoutMs,
  );

  Future<HttpClientResponse> get(
    String path, {
    Map<String, String>? headers,
    bool requiresAuth = false,
    int? timeoutMs,
  }) => send(
    method: 'GET',
    path: path,
    headers: headers,
    requiresAuth: requiresAuth,
    timeoutMs: timeoutMs,
  );

  Future<HttpClientResponse> put(
    String path, {
    Object? body,
    Map<String, String>? headers,
    bool requiresAuth = false,
    int? timeoutMs,
  }) => send(
    method: 'PUT',
    path: path,
    body: body,
    headers: headers,
    requiresAuth: requiresAuth,
    timeoutMs: timeoutMs,
  );

  Future<HttpClientResponse> delete(
    String path, {
    Map<String, String>? headers,
    bool requiresAuth = false,
    int? timeoutMs,
  }) => send(
    method: 'DELETE',
    path: path,
    headers: headers,
    requiresAuth: requiresAuth,
    timeoutMs: timeoutMs,
  );

  /// Clear every lifetime-scoped endpoint, credential, and auth callback.
  void shutdown() {
    _configurationGeneration++;
    _baseURL = '';
    _apiKey = '';
    _environment = SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION;
    _accessToken = null;
    _timeoutMs = defaultTimeoutMs;
    _tokenResolver = null;
    _refreshTokenCallback = null;
  }

  // --------------------------------------------------------------------------
  // Internal helpers
  // --------------------------------------------------------------------------

  String _buildFullURL(String path, String configuredBaseURL) {
    if (path.startsWith('http://') || path.startsWith('https://')) {
      return path;
    }
    final base = configuredBaseURL.endsWith('/')
        ? configuredBaseURL.substring(0, configuredBaseURL.length - 1)
        : configuredBaseURL;
    final endpoint = path.startsWith('/') ? path : '/$path';
    return '$base$endpoint';
  }

  bool _redirectsAllowedForHeaders(
    bool requested,
    Map<String, String> headers,
  ) {
    if (!requested) return false;
    const credentialHeaders = <String>{
      'authorization',
      'proxy-authorization',
      'apikey',
      'x-api-key',
      'cookie',
    };
    return !headers.keys.any(
      (name) => credentialHeaders.contains(name.toLowerCase()),
    );
  }

  Future<Map<String, String>> _buildHeaders({
    required _HttpAdapterSnapshot snapshot,
    required String path,
    required Map<String, String>? extra,
    required bool requiresAuth,
    required String? heldToken,
  }) async {
    // flutter-core-006: pull canonical SDK headers from commons via FFI
    // (`rac_http_default_headers`) so every SDK ships the same
    // X-SDK-Client / X-SDK-Version / Content-Type / Accept set. X-Platform
    // is intentionally not in the commons list (it is platform-specific) so
    // we apply it here.
    final headers = defaultHeaders();
    headers['X-Platform'] = SDKConstants.platform;

    final currentToken = await resolveAccessToken(
      requiresAuth: requiresAuth,
      cachedAccessToken: snapshot.accessToken,
      tokenResolver: snapshot.tokenResolver,
      onResolverError: (_) => _logger.debug('Token resolver failed'),
    );
    final hasCurrentToken = currentToken != null && currentToken.isNotEmpty;
    final token = !requiresAuth || hasCurrentToken ? currentToken : heldToken;
    if (requiresAuth && (token == null || token.isEmpty)) {
      throw HttpClientException('Not signed in');
    }
    headers.addAll(
      buildAuthHeaders(apiKey: snapshot.apiKey, accessToken: token),
    );

    if (extra != null) headers.addAll(extra);
    return headers;
  }

  _HttpAdapterSnapshot _snapshot() => _HttpAdapterSnapshot(
    generation: _configurationGeneration,
    baseURL: baseURL,
    apiKey: _apiKey,
    environment: _environment,
    accessToken: _accessToken,
    timeoutMs: _timeoutMs,
    tokenResolver: _tokenResolver,
    refreshTokenCallback: _refreshTokenCallback,
  );

  void _requireCurrentConfiguration(int generation) {
    if (_configurationGeneration != generation) {
      throw HttpClientException(
        'HTTP adapter lifetime changed before request dispatch',
      );
    }
  }

  Uint8List? _encodeBody(Object? body) {
    if (body == null) return null;
    if (body is Uint8List) return body;
    if (body is String) return Uint8List.fromList(utf8.encode(body));
    if (body is List<int>) return Uint8List.fromList(body);
    // Map / List / toJson object — JSON-encode. The `toJson` dispatch is
    // intentionally dynamic because the caller may pass an arbitrary
    // user-defined model class; suppress avoid_dynamic_calls just for that
    // one call.
    try {
      final dynamic jsonable = (body is Map || body is List)
          ? body
          // ignore: avoid_dynamic_calls
          : (body as dynamic).toJson();
      return Uint8List.fromList(utf8.encode(json.encode(jsonable)));
    } catch (_) {
      throw ArgumentError(
        'HTTPClientAdapter: unsupported body type ${body.runtimeType}',
      );
    }
  }
}

/// Thrown when the underlying libcurl call fails before we have a
/// server status (DNS, TLS, connect, cancel, etc.) or when the caller
/// has not configured the adapter yet.
class HttpClientException implements Exception {
  HttpClientException(this.message, {this.statusCode = 0});
  final String message;
  final int statusCode;

  @override
  String toString() => 'HttpClientException($statusCode): $message';
}

// ============================================================================
// Native calls
// ============================================================================

/// Snapshot of commons' canonical `rac_http_default_headers` list.
///
/// The returned map is mutable; callers append `X-Platform` and per-request
/// overlays.
Map<String, String> _commonsDefaultHeaders() {
  final defaultHeadersFn = RacNative.bindings.rac_http_default_headers;
  final kvsOut = calloc<ffi.Pointer<RacHttpHeaderKv>>();
  final countOut = calloc<ffi.Size>();
  try {
    final rc = defaultHeadersFn(kvsOut, countOut);
    if (rc != RacResultCodes.success) {
      throw StateError('rac_http_default_headers failed: $rc');
    }
    final kvs = kvsOut.value;
    if (kvs == ffi.nullptr) {
      throw StateError('rac_http_default_headers returned a null list');
    }
    final count = countOut.value;
    final headers = <String, String>{};
    for (var i = 0; i < count; i++) {
      final kv = (kvs + i).ref;
      if (kv.name == ffi.nullptr || kv.value == ffi.nullptr) continue;
      headers[kv.name.toDartString()] = kv.value.toDartString();
    }
    if (headers.isEmpty) {
      throw StateError('rac_http_default_headers returned an empty list');
    }
    return headers;
  } finally {
    calloc.free(kvsOut);
    calloc.free(countOut);
  }
}

/// Commons routes the request to the platform transport: URLSession on iOS,
/// OkHttp on Android, libcurl on desktop.
Future<HttpClientResponse> _sendNative(HttpRequestSpec request) async {
  final res = await Isolate.run<_HttpRequestResult>(
    () => _sendBlocking(request),
  );
  if (res.rc != 0) {
    throw HttpClientException(
      'rac_http_request_send failed with code ${res.rc}',
      statusCode: res.status,
    );
  }
  return HttpClientResponse(
    statusCode: res.status,
    headers: res.headers,
    bodyBytes: res.body,
    elapsedMs: res.elapsedMs,
  );
}

/// Runs on a helper isolate because the native call blocks.
_HttpRequestResult _sendBlocking(HttpRequestSpec spec) {
  final bindings = RacNative.bindings;

  final clientOut = calloc<ffi.Pointer<ffi.Void>>();
  final createRc = bindings.rac_http_client_create(clientOut);
  if (createRc != 0 || clientOut.value == ffi.nullptr) {
    calloc.free(clientOut);
    return _HttpRequestResult(
      rc: createRc != 0 ? createRc : -1,
      status: 0,
      headers: const <String, String>{},
      body: Uint8List(0),
      elapsedMs: 0,
    );
  }
  final client = clientOut.value;
  calloc.free(clientOut);

  final methodPtr = spec.method.toNativeUtf8();
  final urlPtr = spec.url.toNativeUtf8();

  final headerEntries = spec.headers.entries.toList();
  final headerArray = headerEntries.isEmpty
      ? ffi.nullptr.cast<RacHttpHeaderKv>()
      : calloc<RacHttpHeaderKv>(headerEntries.length);
  final headerNamePtrs = <ffi.Pointer<Utf8>>[];
  final headerValuePtrs = <ffi.Pointer<Utf8>>[];
  for (var i = 0; i < headerEntries.length; i++) {
    final kv = headerEntries[i];
    final namePtr = kv.key.toNativeUtf8();
    final valPtr = kv.value.toNativeUtf8();
    headerNamePtrs.add(namePtr);
    headerValuePtrs.add(valPtr);
    headerArray[i]
      ..name = namePtr
      ..value = valPtr;
  }

  final body = spec.body;
  final bodyLen = body?.length ?? 0;
  final bodyPtr = bodyLen == 0
      ? ffi.nullptr.cast<ffi.Uint8>()
      : calloc<ffi.Uint8>(bodyLen);
  if (bodyLen > 0 && body != null) {
    bodyPtr.asTypedList(bodyLen).setAll(0, body);
  }

  final reqPtr = calloc<RacHttpRequest>();
  reqPtr.ref
    ..method = methodPtr
    ..url = urlPtr
    ..headers = headerArray
    ..headerCount = headerEntries.length
    ..bodyBytes = bodyPtr
    ..bodyLen = bodyLen
    ..timeoutMs = spec.timeoutMs
    ..followRedirects = spec.followRedirects ? 1 : 0
    ..expectedChecksumHex = ffi.nullptr.cast<Utf8>();

  final respPtr = calloc<RacHttpResponse>();

  int rc;
  int status = 0;
  var headers = const <String, String>{};
  var bodyBytes = Uint8List(0);
  int elapsedMs = 0;
  try {
    rc = bindings.rac_http_request_send(client, reqPtr, respPtr);
    if (rc == 0) {
      final ref = respPtr.ref;
      status = ref.status;
      elapsedMs = ref.elapsedMs;
      if (ref.bodyBytes != ffi.nullptr && ref.bodyLen > 0) {
        bodyBytes = Uint8List.fromList(ref.bodyBytes.asTypedList(ref.bodyLen));
      }
      if (ref.headers != ffi.nullptr && ref.headerCount > 0) {
        final h = <String, String>{};
        for (var i = 0; i < ref.headerCount; i++) {
          final entry = ref.headers[i];
          if (entry.name == ffi.nullptr || entry.value == ffi.nullptr) continue;
          h[entry.name.toDartString().toLowerCase()] = entry.value
              .toDartString();
        }
        headers = h;
      }
      bindings.rac_http_response_free(respPtr);
    }
  } finally {
    calloc.free(respPtr);
    calloc.free(reqPtr);
    if (bodyLen > 0) {
      calloc.free(bodyPtr);
    }
    for (final p in headerNamePtrs) {
      calloc.free(p);
    }
    for (final p in headerValuePtrs) {
      calloc.free(p);
    }
    if (headerEntries.isNotEmpty) {
      calloc.free(headerArray);
    }
    calloc.free(methodPtr);
    calloc.free(urlPtr);
    bindings.rac_http_client_destroy(client);
  }

  return _HttpRequestResult(
    rc: rc,
    status: status,
    headers: headers,
    body: bodyBytes,
    elapsedMs: elapsedMs,
  );
}

// ignore_for_file: avoid_classes_with_only_static_members

import 'dart:ffi';

import 'package:ffi/ffi.dart';

import 'package:runanywhere/adapters/http_client_adapter.dart';
import 'package:runanywhere/foundation/errors/sdk_exception.dart';
import 'package:runanywhere/foundation/logging/sdk_logger.dart';
import 'package:runanywhere/generated/ra_result_codes.dart';
import 'package:runanywhere/native/dart_bridge_secure_storage.dart';
import 'package:runanywhere/native/dart_bridge_state.dart';
import 'package:runanywhere/native/platform_loader.dart';
import 'package:runanywhere/native/token_renewal.dart';
import 'package:runanywhere/public/configuration/sdk_environment.dart';

// =============================================================================
// Secure Storage Callbacks
// =============================================================================

const int _exceptionalReturnInt = -333; // RAC_ERROR_SECURE_STORAGE_FAILED

// =============================================================================
// Auth Manager Bridge
// =============================================================================

/// Authentication bridge for C++ auth operations.
/// Matches Swift's `CppBridge+Auth.swift`.
///
/// C++ handles:
/// - Token expiry/refresh logic
/// - JSON building for auth requests
/// - Auth state management
///
/// Dart provides:
/// - Synchronous platform-native secure storage callbacks
/// - The HTTP requests that renew the token, see [TokenRenewal]
class DartBridgeAuth {
  DartBridgeAuth._();

  static final _logger = SDKLogger('DartBridge.Auth');
  static final DartBridgeAuth instance = DartBridgeAuth._();

  static bool _isInitialized = false;

  final _renewal = TokenRenewal(const _CommonsAccount());

  // ============================================================================
  // Initialization
  // ============================================================================

  /// Initialize auth manager with secure storage callbacks. Within
  /// [whenNotRenewing] it leaves the account of another isolate signed in.
  static void initialize({required SDKEnvironment environment}) {
    if (_isInitialized) return;

    try {
      final lib = PlatformLoader.loadCommons();
      // Resolve the synchronous helper before installing callbacks. Missing
      // native storage is an initialization error, not an in-memory fallback.
      DartBridgeSecureStorage.instance;

      final initAuth = lib
          .lookupFunction<
            Void Function(Pointer<RacSecureStorageCallbacksStruct>),
            void Function(Pointer<RacSecureStorageCallbacksStruct>)
          >('rac_auth_init');

      // Allocate and set up secure storage callbacks
      final storagePtr = calloc<RacSecureStorageCallbacksStruct>();
      storagePtr.ref.store = Pointer.fromFunction<RacSecureStoreCallbackNative>(
        _secureStoreCallback,
        _exceptionalReturnInt,
      );
      storagePtr.ref.retrieve =
          Pointer.fromFunction<RacSecureRetrieveCallbackNative>(
            _secureRetrieveCallback,
            _exceptionalReturnInt,
          );
      storagePtr.ref.deleteKey =
          Pointer.fromFunction<RacSecureDeleteCallbackNative>(
            _secureDeleteCallback,
            _exceptionalReturnInt,
          );
      storagePtr.ref.context = nullptr;

      // Commons copies the vtable, so the temporary struct can be released.
      try {
        initAuth(storagePtr);
      } finally {
        calloc.free(storagePtr);
      }

      final loadFn = lib.lookupFunction<Int32 Function(), int Function()>(
        'rac_auth_load_stored_tokens',
      );
      final loadResult = loadFn();
      if (loadResult == RacResultCodes.errorCancelled) {
        throw OtherAccountException();
      }
      if (loadResult != RacResultCodes.success &&
          loadResult != RacResultCodes.errorFileNotFound) {
        SDKException.throwIfError(loadResult);
      }

      // Wire token refresh hooks into the shared HTTP client so any
      // request with `requiresAuth: true` can pick up / refresh tokens
      // without a direct dependency on this bridge.
      HTTPClientAdapter.shared.setTokenResolver(instance._resolveToken);
      HTTPClientAdapter.shared.setRefreshCallback(instance._refreshForAdapter);

      _isInitialized = true;
      _logger.debug(
        'Auth manager initialized',
        metadata: {'environment': environment.toString()},
      );
    } catch (_) {
      _isInitialized = false;
      _logger.error('Auth initialization failed');
      rethrow;
    }
  }

  /// Reset auth manager
  static void reset() {
    try {
      final lib = PlatformLoader.loadCommons();
      final resetFn = lib.lookupFunction<Void Function(), void Function()>(
        'rac_auth_reset',
      );
      resetFn();
    } catch (_) {
      _logger.debug('Auth reset bridge unavailable');
    }
    // Mirror Swift CppBridge.State.shutdown() which resets authStorageInstalled
    // so that a subsequent initialize() re-wires the secure-storage vtable.
    // Without this, initialize()'s early-return guard fires and token
    // persistence silently breaks on logout→login re-init flows.
    _isInitialized = false;
  }

  // ============================================================================
  // Authentication Flow
  // ============================================================================

  /// Commons signs in through `rac_sdk_init_phase2_proto`, and it writes and reads
  /// every token request. Dart installs the secure-storage callbacks and sends the
  /// requests that renew the token later.

  /// Clear all auth state (in-memory + persisted via the secure-storage
  /// vtable installed at `rac_auth_init`). Delegates fully to the native
  /// auth manager — matches Swift `CppBridge.State.clearAuth`.
  Future<void> clearAuth() async {
    final lib = PlatformLoader.loadCommons();
    final clearFn = lib.lookupFunction<Int32 Function(), int Function()>(
      'rac_auth_clear',
    );
    SDKException.throwIfError(clearFn());
  }

  // ============================================================================
  // Token Accessors
  // ============================================================================

  /// Check if authenticated
  bool isAuthenticated() {
    try {
      final lib = PlatformLoader.loadCommons();
      final isAuth = lib.lookupFunction<Int32 Function(), int Function()>(
        'rac_auth_is_authenticated',
      );
      return isAuth() != 0;
    } catch (e) {
      return false;
    }
  }

  /// Get current access token
  String? getAccessToken() {
    try {
      final lib = PlatformLoader.loadCommons();
      final getToken = lib
          .lookupFunction<Pointer<Utf8> Function(), Pointer<Utf8> Function()>(
            'rac_auth_get_access_token',
          );

      final result = getToken();
      if (result == nullptr) return null;
      return result.toDartString();
    } catch (e) {
      return null;
    }
  }

  /// Get device ID
  String? getDeviceId() {
    try {
      final lib = PlatformLoader.loadCommons();
      final getId = lib
          .lookupFunction<Pointer<Utf8> Function(), Pointer<Utf8> Function()>(
            'rac_auth_get_device_id',
          );

      final result = getId();
      if (result == nullptr) return null;
      return result.toDartString();
    } catch (e) {
      return null;
    }
  }

  /// Get user ID
  String? getUserId() {
    try {
      final lib = PlatformLoader.loadCommons();
      final getId = lib
          .lookupFunction<Pointer<Utf8> Function(), Pointer<Utf8> Function()>(
            'rac_auth_get_user_id',
          );

      final result = getId();
      if (result == nullptr) return null;
      return result.toDartString();
    } catch (e) {
      return null;
    }
  }

  /// Get organization ID
  String? getOrganizationId() {
    try {
      final lib = PlatformLoader.loadCommons();
      final getId = lib
          .lookupFunction<Pointer<Utf8> Function(), Pointer<Utf8> Function()>(
            'rac_auth_get_organization_id',
          );

      final result = getId();
      if (result == nullptr) return null;
      return result.toDartString();
    } catch (e) {
      return null;
    }
  }

  // ============================================================================
  // HTTP Client Integration
  // ============================================================================

  /// Token resolver consumed by [HTTPClientAdapter] to attach a valid
  /// bearer on `requiresAuth: true` requests. Returns null when no
  /// token is available (the adapter does not send the request then).
  Future<String?> _resolveToken({required bool requiresAuth}) async {
    return requiresAuth ? _renewal.freshToken() : null;
  }

  /// Adapter-facing refresh hook, for a token that the backend refused.
  Future<String?> _refreshForAdapter() => _renewal.freshToken();

  /// The access token for the last telemetry batch of a shutdown. See
  /// [TokenRenewal.tokenAsItIs].
  String? tokenForShutdown() {
    try {
      return _renewal.tokenAsItIs();
    } catch (_) {
      return null; // without the native library nobody is signed in
    }
  }

  /// Waits until no token renewal is on its way.
  Future<void> renewalsDone() => _renewal.idle();

  /// Runs [action] for the account that is signed in now, when no token renewal
  /// is on its way. See [TokenRenewal.whenIdle].
  Future<T> whenNotRenewing<T>(T Function() action) =>
      _renewal.whenIdle(action);
}

/// The native auth manager, for [TokenRenewal].
class _CommonsAccount implements AuthAccount {
  const _CommonsAccount();

  static DynamicLibrary get _lib => PlatformLoader.loadCommons();

  /// False with the native files of 0.20.37, which the pins name until 0.21.0.
  /// The SDK starts and signs in with them too, but does not renew the token.
  static bool get _hasSessions => _lib.providesSymbol('rac_auth_bind_session');

  @override
  int get sessionId => _hasSessions
      ? _lib.lookupFunction<Uint64 Function(), int Function()>(
          'rac_auth_get_session_id',
        )()
      : 0;

  @override
  String? get baseURL => DartBridgeState.instance.baseURL;

  @override
  String? get apiKey => DartBridgeState.instance.apiKey;

  @override
  String? get accessToken => DartBridgeAuth.instance.getAccessToken();

  @override
  bool get needsRefresh =>
      _lib.lookupFunction<Bool Function(), bool Function()>(
        'rac_auth_needs_refresh',
      )();

  @override
  String? buildRefreshRequest() {
    final build = _lib
        .lookupFunction<Pointer<Utf8> Function(), Pointer<Utf8> Function()>(
          'rac_auth_build_refresh_request',
        );
    return _takeString(build());
  }

  @override
  String? buildSignInRequest() {
    final getConfig = _lib
        .lookupFunction<Pointer<Void> Function(), Pointer<Void> Function()>(
          'rac_sdk_get_config',
        );
    final build = _lib
        .lookupFunction<
          Pointer<Utf8> Function(Pointer<Void>),
          Pointer<Utf8> Function(Pointer<Void>)
        >('rac_auth_build_authenticate_request');
    return _takeString(build(getConfig()));
  }

  @override
  int handleAnswer(int session, String answer, {required bool isRefresh}) {
    final handle = _lib
        .lookupFunction<
          Int32 Function(Uint64, Pointer<Utf8>, Int32),
          int Function(int, Pointer<Utf8>, int)
        >('rac_auth_handle_session_response');
    final answerPtr = answer.toNativeUtf8();
    try {
      return handle(session, answerPtr, isRefresh ? 1 : 0);
    } finally {
      calloc.free(answerPtr);
    }
  }

  @override
  void clear(int session) {
    final clear = _lib
        .lookupFunction<Int32 Function(Uint64), int Function(int)>(
          'rac_auth_clear_session',
        );
    final result = clear(session);
    // Another isolate can have started the SDK with another account.
    if (result == RacResultCodes.errorCancelled) return;
    SDKException.throwIfError(result);
  }

  @override
  T inSession<T>(int session, T Function() action) {
    if (!_hasSessions) return action();
    final bind = _lib.lookupFunction<Void Function(Uint64), void Function(int)>(
      'rac_auth_bind_session',
    );
    bind(session);
    try {
      return action();
    } finally {
      bind(0);
    }
  }

  /// A string that commons allocated for the caller.
  String? _takeString(Pointer<Utf8> pointer) {
    if (pointer == nullptr) return null;
    try {
      return pointer.toDartString();
    } finally {
      final free = _lib
          .lookupFunction<
            Void Function(Pointer<Utf8>),
            void Function(Pointer<Utf8>)
          >('rac_free');
      free(pointer);
    }
  }
}

// =============================================================================
// Secure Storage Callbacks
// =============================================================================

/// Store callback
int _secureStoreCallback(
  Pointer<Utf8> key,
  Pointer<Utf8> value,
  Pointer<Void> context,
) {
  if (key == nullptr || value == nullptr) {
    return RacResultCodes.errorInvalidArgument;
  }

  try {
    return DartBridgeSecureStorage.instance.storePointers(key, value);
  } catch (_) {
    return RacResultCodes.errorSecureStorageFailed;
  }
}

/// Retrieve callback
int _secureRetrieveCallback(
  Pointer<Utf8> key,
  Pointer<Utf8> outValue,
  int bufferSize,
  Pointer<Void> context,
) {
  if (key == nullptr || outValue == nullptr || bufferSize <= 0) {
    return RacResultCodes.errorInvalidArgument;
  }

  try {
    return DartBridgeSecureStorage.instance.retrievePointers(
      key,
      outValue,
      bufferSize,
    );
  } catch (_) {
    return RacResultCodes.errorSecureStorageFailed;
  }
}

/// Delete callback
int _secureDeleteCallback(Pointer<Utf8> key, Pointer<Void> context) {
  if (key == nullptr) return RacResultCodes.errorInvalidArgument;

  try {
    return DartBridgeSecureStorage.instance.deletePointer(key);
  } catch (_) {
    return RacResultCodes.errorSecureStorageFailed;
  }
}

// =============================================================================
// FFI Types
// =============================================================================

/// Secure storage store callback
typedef RacSecureStoreCallbackNative =
    Int32 Function(
      Pointer<Utf8> key,
      Pointer<Utf8> value,
      Pointer<Void> context,
    );

/// Secure storage retrieve callback
typedef RacSecureRetrieveCallbackNative =
    Int32 Function(
      Pointer<Utf8> key,
      Pointer<Utf8> outValue,
      IntPtr bufferSize,
      Pointer<Void> context,
    );

/// Secure storage delete callback
typedef RacSecureDeleteCallbackNative =
    Int32 Function(Pointer<Utf8> key, Pointer<Void> context);

/// Secure storage callbacks struct
base class RacSecureStorageCallbacksStruct extends Struct {
  external Pointer<NativeFunction<RacSecureStoreCallbackNative>> store;
  external Pointer<NativeFunction<RacSecureRetrieveCallbackNative>> retrieve;
  external Pointer<NativeFunction<RacSecureDeleteCallbackNative>> deleteKey;
  external Pointer<Void> context;
}

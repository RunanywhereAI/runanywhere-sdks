// Phase C-prime FLUTTER:
//
// `SDKException` is the Dart-throwable wrapper around the canonical proto
// `SDKError` (`generated/errors.pb.dart`). The proto type carries the
// machine-readable shape (code/category/message/cAbiCode); this class adds
// the `implements Exception` marker plus ergonomic factory constructors
// while flowing proto messages end-to-end.
//
// `SDKError.context` (`ErrorContext`, the typed field-path carrier) was
// deleted outright (idl/errors.proto) — [fieldPath] is stored Dart-side only
// now (folded into the human-readable message on the wire) rather than
// round-tripped through a proto field.

import 'package:runanywhere/core/native/rac_native.dart';
import 'package:runanywhere/generated/errors.pb.dart' as pb;
import 'package:runanywhere/generated/errors.pbenum.dart' as pb_enum;
import 'package:runanywhere/generated/tool_calling.pb.dart'
    show ToolCallingResult;
import 'package:runanywhere/native/dart_bridge_proto_utils.dart';

/// Throwable wrapper around the canonical [pb.SDKError] proto.
class SDKException implements Exception {
  /// Underlying proto carrying code, category, message, ABI code.
  final pb.SDKError error;

  /// Optional underlying cause.
  final Object? underlyingError;

  /// Dot-separated path to the field that triggered a validation failure
  /// (e.g. `"STTOptions.sampleRate"`), when this exception was built by
  /// [validationFailed]. `SDKError.context` (the former wire carrier) was
  /// deleted outright (idl/errors.proto), so this is Dart-local only —
  /// callers on other SDKs read the equivalent info out of the message text.
  final String? fieldPath;

  /// Failed tool-calling result carrying the calls and results that completed
  /// before the session stopped (e.g. a queued batch call was rejected). Set
  /// by [fromToolCallingResult]; null otherwise.
  final ToolCallingResult? partialResult;

  SDKException(
    this.error, {
    this.underlyingError,
    this.fieldPath,
    this.partialResult,
  });

  /// Convenience: human-readable message from the underlying proto.
  String get message => error.message;

  /// Convenience: error code from the underlying proto.
  pb_enum.ErrorCode get code => error.code;

  /// Convenience: error category from the underlying proto.
  pb_enum.ErrorCategory get category => error.category;

  @override
  String toString() => 'SDKException(${error.code.name}): ${error.message}';

  // ---------------------------------------------------------------------------
  // Readable factory constructors (`throw SDKException.notInitialized()`).
  // ---------------------------------------------------------------------------

  static SDKException _build({
    required pb_enum.ErrorCode code,
    required pb_enum.ErrorCategory category,
    required String message,
    Object? underlyingError,
    String? fieldPath,
  }) {
    final err = pb.SDKError(code: code, category: category, message: message);
    // Round-trip C ABI code: positive proto code ↔ negative rac_result_t.
    // Mirrors Swift: `if raw > 0 && raw <= 899 { proto.cAbiCode = -Int32(raw) }`.
    final raw = code.value;
    if (raw > 0 && raw <= 899) {
      err.cAbiCode = -raw;
    }
    return SDKException(
      err,
      underlyingError: underlyingError,
      fieldPath: fieldPath,
    );
  }

  static SDKException notInitialized([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_NOT_INITIALIZED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message:
        message ??
        'RunAnywhere SDK is not initialized. Call initialize() first.',
  );

  static SDKException alreadyInitialized([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_ALREADY_INITIALIZED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: message ?? 'RunAnywhere SDK is already initialized.',
  );

  static SDKException invalidAPIKey([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INVALID_API_KEY,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_AUTH,
    message: message ?? 'Invalid or missing API key.',
  );

  static SDKException invalidConfiguration(String detail) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INVALID_CONFIGURATION,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_CONFIGURATION,
    message: 'Invalid configuration: $detail',
  );

  static SDKException environmentMismatch(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_ENVIRONMENT_MISMATCH,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_CONFIGURATION,
    message: 'Environment configuration mismatch: $reason',
  );

  static SDKException modelNotFound(String modelId) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_MODEL_NOT_FOUND,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
    message: "Model '$modelId' not found.",
  );

  static SDKException modelLoadFailed(String modelId, [Object? error]) =>
      _build(
        code: pb_enum.ErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
        category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
        message: error != null
            ? "Failed to load model '$modelId': $error"
            : "Failed to load model '$modelId'",
        underlyingError: error,
      );

  static SDKException loadingFailed(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
    message: 'Failed to load: $reason',
  );

  static SDKException modelValidationFailed(
    String modelId,
    List<String> errors,
  ) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_MODEL_VALIDATION_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
    message: "Model '$modelId' validation failed: ${errors.join(', ')}",
  );

  static SDKException modelIncompatible(String modelId, String reason) =>
      _build(
        code: pb_enum.ErrorCode.ERROR_CODE_MODEL_INCOMPATIBLE,
        category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
        message: "Model '$modelId' is incompatible: $reason",
      );

  static SDKException modelNotDownloaded(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_MODEL_NOT_FOUND,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
    message: message,
  );

  static SDKException sttNotAvailable(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_SERVICE_NOT_AVAILABLE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: message,
  );

  static SDKException ttsNotAvailable(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_SERVICE_NOT_AVAILABLE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: message,
  );

  static SDKException generationFailed(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_GENERATION_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: 'Text generation failed: $reason',
  );

  static SDKException generationTimeout([String? reason]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_GENERATION_TIMEOUT,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: reason != null
        ? 'Generation timed out: $reason'
        : 'Text generation timed out.',
  );

  static SDKException contextTooLong(int provided, int maximum) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_CONTEXT_TOO_LONG,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: 'Context too long: $provided tokens (maximum: $maximum)',
  );

  static SDKException tokenLimitExceeded(int requested, int maximum) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_TOKEN_LIMIT_EXCEEDED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: 'Token limit exceeded: requested $requested, maximum $maximum',
  );

  static SDKException costLimitExceeded(
    double estimated,
    double limit,
  ) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_COST_LIMIT_EXCEEDED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message:
        'Cost limit exceeded: estimated \$${estimated.toStringAsFixed(2)}, limit \$${limit.toStringAsFixed(2)}',
  );

  static SDKException networkUnavailable([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_NETWORK_UNAVAILABLE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: message ?? 'Network connection unavailable.',
  );

  static SDKException networkError(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_NETWORK_ERROR,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: 'Network error: $reason',
  );

  static SDKException requestFailed(Object error) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_REQUEST_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: 'Request failed: $error',
    underlyingError: error,
  );

  static SDKException downloadFailed(String url, [Object? error]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_DOWNLOAD_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: error != null
        ? "Failed to download from '$url': $error"
        : "Failed to download from '$url'",
    underlyingError: error,
  );

  static SDKException serverError(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_SERVER_ERROR,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: 'Server error: $reason',
  );

  static SDKException timeout(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_TIMEOUT,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: 'Operation timed out: $reason',
  );

  static SDKException insufficientStorage(
    int required,
    int available,
  ) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INSUFFICIENT_STORAGE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_IO,
    message:
        'Insufficient storage: ${_formatBytes(required)} required, ${_formatBytes(available)} available',
  );

  static SDKException storageFull([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_STORAGE_FULL,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_IO,
    message: message ?? 'Device storage is full.',
  );

  static SDKException storageError(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_STORAGE_ERROR,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_IO,
    message: 'Storage error: $reason',
  );

  static SDKException hardwareUnsupported(String feature) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_HARDWARE_UNSUPPORTED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: 'Hardware does not support $feature.',
  );

  static SDKException componentNotInitialized(String component) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_COMPONENT_NOT_READY,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: 'Component not initialized: $component',
  );

  static SDKException componentNotReady(String component) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_COMPONENT_NOT_READY,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: 'Component not ready: $component',
  );

  static SDKException invalidState(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INVALID_STATE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: 'Invalid state: $reason',
  );

  /// Validation failure.
  ///
  /// [fieldPath] (e.g. `"STTOptions.sampleRate"`) is stored Dart-local on
  /// [SDKException.fieldPath] — `SDKError.context` (the former wire carrier)
  /// was deleted outright (idl/errors.proto).
  static SDKException validationFailed(
    String reason, {
    required String fieldPath,
  }) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INVALID_ARGUMENT,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_VALIDATION,
    message: reason,
    fieldPath: fieldPath,
  );

  static SDKException unsupportedModality(String modality) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_UNSUPPORTED_MODALITY,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_VALIDATION,
    message: 'Unsupported modality: $modality',
  );

  static SDKException authenticationFailed(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_AUTHENTICATION_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_AUTH,
    message: 'Authentication failed: $reason',
  );

  static SDKException frameworkNotAvailable(String framework) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_FRAMEWORK_NOT_AVAILABLE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: 'Framework $framework not available',
  );

  static SDKException databaseInitializationFailed(Object error) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INITIALIZATION_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: 'Database initialization failed: $error',
    underlyingError: error,
  );

  static SDKException featureNotAvailable(String feature) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_FEATURE_NOT_AVAILABLE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: "Feature '$feature' is not available.",
  );

  static SDKException notImplemented(String feature) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_NOT_IMPLEMENTED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: "Feature '$feature' is not yet implemented.",
  );

  static SDKException rateLimitExceeded([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_REQUEST_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_NETWORK,
    message: message ?? 'Rate limit exceeded.',
  );

  static SDKException serviceUnavailable([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_SERVICE_NOT_AVAILABLE,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: message ?? 'Service is currently unavailable.',
  );

  static SDKException invalidInput(String reason) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INVALID_INPUT,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_VALIDATION,
    message: 'Invalid input: $reason',
  );

  static SDKException resourceExhausted([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INSUFFICIENT_MEMORY,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_IO,
    message: message ?? 'Resource exhausted.',
  );

  static SDKException internalError([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INTERNAL,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: message ?? 'An internal error occurred.',
  );

  static SDKException voiceAgentNotReady(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_COMPONENT_NOT_READY,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: message,
  );

  // VLM errors
  static SDKException vlmNotInitialized([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_NOT_INITIALIZED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    message: message ?? 'VLM model not loaded. Call loadVLMModel() first.',
  );

  static SDKException vlmModelLoadFailed(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_MODEL,
    message: 'VLM model load failed: $message',
  );

  static SDKException processingFailed(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_PROCESSING_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: message,
  );

  static SDKException vlmProcessingFailed(String message) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_PROCESSING_FAILED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: 'VLM processing failed: $message',
  );

  static SDKException vlmInvalidImage([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_INVALID_INPUT,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_VALIDATION,
    message: message ?? 'Invalid image input for VLM processing.',
  );

  static SDKException vlmCancelled([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_CANCELLED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: message ?? 'VLM generation was cancelled.',
  );

  // ---------------------------------------------------------------------------
  // Swift-parity helpers
  // ---------------------------------------------------------------------------

  /// Generic factory (mirrors Swift `SDKException.make`).
  ///
  /// `category` defaults to COMPONENT to match Swift's default. Useful when the
  /// specific factories above don't cover the desired (code, category) pair.
  static SDKException make({
    required pb_enum.ErrorCode code,
    required String message,
    pb_enum.ErrorCategory category =
        pb_enum.ErrorCategory.ERROR_CATEGORY_COMPONENT,
    Object? underlyingError,
  }) => _build(
    code: code,
    category: category,
    message: message,
    underlyingError: underlyingError,
  );

  /// Common shortcut: cancelled (mirrors Swift `SDKException.cancelled`).
  static SDKException cancelled([String message = 'Operation cancelled']) =>
      _build(
        code: pb_enum.ErrorCode.ERROR_CODE_CANCELLED,
        category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
        message: message,
      );

  /// Common shortcut: unknown (mirrors Swift wrapping path for arbitrary
  /// non-SDK errors).
  static SDKException unknown([String? message]) => _build(
    code: pb_enum.ErrorCode.ERROR_CODE_UNSPECIFIED,
    category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
    message: message ?? 'Unknown error',
  );

  /// Convert any error into an `SDKException` (mirrors Swift `from(_:)`).
  ///
  /// If [error] is already an `SDKException`, returns it unchanged. Otherwise
  /// wraps the underlying value in a generic INTERNAL-category exception so
  /// call sites can propagate uniformly.
  static SDKException from(
    Object? error, {
    pb_enum.ErrorCategory category =
        pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
  }) {
    if (error is SDKException) return error;
    if (error == null) {
      return _build(
        code: pb_enum.ErrorCode.ERROR_CODE_UNSPECIFIED,
        category: category,
        message: 'Unknown error',
      );
    }
    return _build(
      code: pb_enum.ErrorCode.ERROR_CODE_UNSPECIFIED,
      category: category,
      message: error.toString(),
      underlyingError: error,
    );
  }

  /// Map a `rac_result_t` (signed C ABI error [code]) to an [SDKException] via
  /// the canonical commons helper `rac_result_to_proto_error`, deserializing
  /// the returned `SDKError` proto. Returns `null` for `RAC_SUCCESS` (0).
  ///
  /// Mirrors Swift's `SDKException.from(rcResult:)` so the rac_result_t → proto
  /// translation lives in one place (commons) across every SDK instead of
  /// being re-mapped here. Falls back to an `ERROR_CODE_UNSPECIFIED` envelope
  /// if deserialization fails.
  static SDKException? fromResult(int code) {
    if (code == 0) return null;
    final bind = RacNative.bindings.rac_result_to_proto_error;
    try {
      final proto = DartBridgeProtoUtils.callOut<pb.SDKError>(
        invoke: (out) => bind(code, out),
        decode: pb.SDKError.fromBuffer,
        symbol: 'rac_result_to_proto_error',
      );
      return SDKException(proto);
    } catch (_) {
      // Fall through to the generic envelope below.
    }
    final err = pb.SDKError(
      code: pb_enum.ErrorCode.ERROR_CODE_UNSPECIFIED,
      category: pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
      message: 'Unknown error code: $code',
      cAbiCode: code,
    );
    return SDKException(err);
  }

  /// Throw an [SDKException] if [code] indicates failure (non-zero). Mirrors
  /// Swift's `SDKException.throwIfError(_:)`.
  static void throwIfError(int code) {
    final ex = fromResult(code);
    if (ex != null) throw ex;
  }

  /// Build an exception from a failed tool-calling result (`errorCode != 0`),
  /// keeping the calls and results completed before the failure on
  /// [partialResult]. Mirrors the Web SDK's
  /// `SDKException.fromToolCallingResult` and the run loop's result shape.
  static SDKException fromToolCallingResult(ToolCallingResult result) {
    final message = result.errorMessage.isNotEmpty
        ? result.errorMessage
        : 'Tool-calling session failed';
    final code = result.errorCode != 0
        ? result.errorCode
        : -pb_enum.ErrorCode.ERROR_CODE_BACKEND_ERROR.value;
    final base = fromResult(code);
    return SDKException(
      pb.SDKError(
        code: base?.error.code ?? pb_enum.ErrorCode.ERROR_CODE_UNSPECIFIED,
        category:
            base?.error.category ??
            pb_enum.ErrorCategory.ERROR_CATEGORY_INTERNAL,
        message: message,
        cAbiCode: code,
      ),
      partialResult: result,
    );
  }

  static String _formatBytes(int bytes) {
    if (bytes < 1024) return '$bytes B';
    if (bytes < 1024 * 1024) return '${(bytes / 1024).toStringAsFixed(1)} KB';
    if (bytes < 1024 * 1024 * 1024) {
      return '${(bytes / (1024 * 1024)).toStringAsFixed(1)} MB';
    }
    return '${(bytes / (1024 * 1024 * 1024)).toStringAsFixed(1)} GB';
  }
}

/// Mirrors Swift `RAErrorCode.isExpected`. Used by the logging pipeline to
/// suppress noisy entries for routine cancellation paths.
extension ErrorCodeClassification on pb_enum.ErrorCode {
  /// Whether this error is expected/routine and shouldn't be logged as error.
  bool get isExpected =>
      this == pb_enum.ErrorCode.ERROR_CODE_CANCELLED ||
      this == pb_enum.ErrorCode.ERROR_CODE_STREAM_CANCELLED;
}

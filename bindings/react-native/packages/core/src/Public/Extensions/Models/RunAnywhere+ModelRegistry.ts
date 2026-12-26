/**
 * RunAnywhere+ModelRegistry.ts
 *
 * Canonical model registration / discovery / download surface,
 * matching the Swift SDK.
 *
 * Wraps the proto-byte ABI on the core Nitro HybridObject:
 *   - registerModelProto              - register / registerMultiFile
 *   - getAvailableModelsProto         - listModels
 *   - getDownloadedModelsProto        - downloadedModels
 *   - downloadPlanProto               - downloadModelStream (plan)
 *   - downloadStartProto              - downloadModelStream (start)
 *   - setDownloadProgressCallbackProto - downloadModelStream (progress)
 *
 * Hermes constraint: download streaming returns an `AsyncIterable<DownloadProgress>`
 * that callers MUST drive with manual `iterator.next()` loops (see CLAUDE.md).
 */

import { requireNativeModule, isNativeModuleAvailable } from '../../../native';
import {
  isSDKInitialized,
  requireInitialized,
} from '../../../Foundation/Initialization/InitializedGuard';
import { ensureServicesReady, ensureServicesReadyOrIgnore } from '../../../Foundation/Initialization/ServicesReadyGuard';
import {
  asNativeSDKException,
  SDKException,
} from '../../../Foundation/Errors/SDKException';
import {
  ArchiveArtifact,
  ArchiveStructure,
  ArchiveType,
  ModelArtifactType,
  ModelCategory,
  ModelFileRole,
  ModelFormat,
  type ModelInfo,
  ModelInfo as ModelInfoCodec,
  ModelInfoList,
  ModelGetRequest,
  ModelGetResult,
  ModelImportRequest,
  ModelImportResult,
  ModelListRequest,
  ModelListResult,
  ModelQuery,
  ModelRegistryStatus,
  ModelSource,
  InferenceFramework,
  RegisterModelFromUrlRequest,
  RegisterMultiFileModelRequest,
} from '@runanywhere/proto-ts/model_types';
import { ThinkingTagPattern } from '@runanywhere/proto-ts/thinking_tag_pattern';
import {
  DownloadCancelRequest,
  DownloadPlanRequest,
  DownloadFailureReason,
  DownloadPlanResult,
  DownloadState,
  type DownloadProgress,
  DownloadProgress as DownloadProgressCodec,
  DownloadStartRequest,
  DownloadStartResult,
} from '@runanywhere/proto-ts/download_service';
import {
  ErrorCategory,
  ErrorCode,
} from '@runanywhere/proto-ts/errors';
import { arrayBufferToBytes } from '../../../services/ProtoBytes';
import { encodeProtoMessage } from '../../../services/ProtoWire';

// ---------------------------------------------------------------------------
// Public types — match the Swift signatures.
// ---------------------------------------------------------------------------

/**
 * Single-file registration shorthand. Mirrors Swift's
 * `RunAnywhere.registerModel(id:name:url:framework:...)` — keep the optional
 * fields in lock-step with `RunAnywhere+Storage.swift:19-72`.
 */
export interface RegisterModelInput {
  /**
   * Optional stable id. When omitted, commons' canonical
   * `rac_register_model_from_url_proto` derives it from the URL.
   */
  id?: string;
  name: string;
  url: string;
  framework: InferenceFramework;
  /** Estimated runtime RAM, used for compatibility checks. */
  memoryRequirement?: number;
  /** Exact remote artifact bytes, when known. */
  downloadSize?: number;
  contextLength?: number;
  source?: ModelSource;
  description?: string;
  /** Optional model category (Swift shorthand defaults to LANGUAGE). */
  modality?: ModelCategory;
  /** Optional artifact archive type hint. */
  artifactType?: ModelArtifactType;
  /** Optional thinking-tag support flag. */
  supportsThinking?: boolean;
  /** Optional LoRA adapter compatibility flag (Swift parity). */
  supportsLora?: boolean;
  /**
   * Optional Computer-Use-Agent profile id (see `RunAnywhere.cua.faraProfile`).
   * Lands on `ModelInfo.cuaProfile` so callers can discover which registered
   * models are drivable through `RunAnywhere.cua`.
   */
  cuaProfile?: string;
}

/**
 * Multi-file registration shorthand. Mirrors Swift's
 * `RunAnywhere.registerMultiFileModel(id:name:files:framework:...)`.
 */
export interface RegisterMultiFileModelInput {
  id: string;
  name: string;
  /**
   * Bundle files. `role` is optional: when omitted commons infers it from the
   * filename (`rac_infer_model_file_role`), which is correct for GGUF/ONNX
   * sidecars. Supply it explicitly when the filename heuristic can't pick the
   * entry point — e.g. QHexRT bundles whose primary is a `.json` manifest that
   * inference would otherwise treat like any other config sidecar.
   */
  files: Array<{
    url: string;
    filename: string;
    isRequired: boolean;
    role?: ModelFileRole;
  }>;
  framework: InferenceFramework;
  modality?: ModelCategory;
  memoryRequirement?: number;
  /** Exact aggregate artifact bytes, independent from runtime RAM. */
  downloadSize?: number;
  contextLength?: number;
  source?: ModelSource;
  description?: string;
  supportsThinking?: boolean;
  supportsLora?: boolean;
  /**
   * Optional Computer-Use-Agent profile id (see `RunAnywhere.cua.faraProfile`).
   * Lands on `ModelInfo.cuaProfile` so callers can discover which registered
   * models are drivable through `RunAnywhere.cua`.
   */
  cuaProfile?: string;
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

/**
 * Register a model in the native registry from a single download URL.
 *
 * Builds a complete `ModelInfo` from the caller's input — including every
 * capability field (id, framework, category, memory/download sizing, thinking
 * and LoRA flags, artifact type) — and persists it through the registry's
 * proto save path (`rac_model_registry_register_proto`) in a single call. That
 * plain register path already persists every capability field, so the prior
 * from-url-then-patch-then-resave dance is unnecessary.
 *
 * Returns the resolved `ModelInfo` proto so callers can pipe it straight into
 * `downloadModel(...)`.
 */
export async function registerModel(
  input: RegisterModelInput,
): Promise<ModelInfo> {
  // Swift parity: guard isInitialized (RunAnywhere+Storage.swift:31-33).
  requireInitialized();
  if (!isNativeModuleAvailable()) throw SDKException.nativeModuleUnavailable();
  const native = requireNativeModule();
  const modality = input.modality ?? ModelCategory.MODEL_CATEGORY_LANGUAGE;
  const memoryHint =
    input.memoryRequirement !== undefined && input.memoryRequirement > 0
      ? input.memoryRequirement
      : undefined;

  // Canonical commons factory: rac_register_model_from_url_proto derives
  // id/name/format/artifact, resolves hf.co/org/repo[:quant] refs (quant
  // selection, mmproj pairing, sharded GGUF sets, checksums), and preserves
  // prior download state when a catalog re-seeds on launch.
  const request = RegisterModelFromUrlRequest.fromPartial({
    url: input.url,
    name: input.name,
    framework: input.framework,
    category: modality,
    ...(input.source !== undefined ? { source: input.source } : {}),
    ...(input.id !== undefined ? { id: input.id } : {}),
    ...(memoryHint !== undefined
      ? { memoryRequiredBytes: memoryHint }
      : {}),
    ...(input.downloadSize !== undefined && input.downloadSize > 0
      ? { downloadSizeBytes: input.downloadSize }
      : {}),
    ...(input.contextLength !== undefined && input.contextLength > 0
      ? { contextLength: input.contextLength }
      : {}),
    ...(input.description ? { description: input.description } : {}),
    ...(input.supportsThinking ? { supportsThinking: true } : {}),
    ...(input.supportsLora ? { supportsLora: true } : {}),
    ...(input.artifactType !== undefined ? { artifactType: input.artifactType } : {}),
    ...(input.cuaProfile ? { cuaProfile: input.cuaProfile } : {}),
  });

  let saved: Uint8Array;
  try {
    saved = arrayBufferToBytes(
      await native.registerModelFromUrlProto(
        encodeProtoMessage(request, RegisterModelFromUrlRequest),
      ),
    );
  } catch (error) {
    throw await asNativeSDKException(error);
  }
  if (saved.byteLength === 0) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_INVALID_STATE,
      `Model registry rejected '${input.id ?? input.url}'. Ensure the SDK is initialized before calling registerModel().`,
      { category: ErrorCategory.ERROR_CATEGORY_INTERNAL },
    );
  }
  return ModelInfoCodec.decode(saved);
}

/**
 * URL-tail id derivation for archive registration, whose explicit ModelInfo
 * request requires an id before it reaches the registry.
 */
function deriveModelIdFromUrl(url: string, name: string): string {
  const tail = url.split('/').pop()?.split('?')[0]?.trim() ?? '';
  if (tail.length > 0) {
    const withoutExtension = tail.split('.')[0];
    if (withoutExtension && withoutExtension.length > 0) {
      return withoutExtension;
    }
  }
  const normalized = name.replace(/\s+/g, '-').toLowerCase();
  return normalized.length > 0 ? normalized : `model-${Date.now()}`;
}

/**
 * Archive registration shorthand. Mirrors Swift's
 * `RunAnywhere.registerModel(archive:structure:id:name:framework:...)`
 * (`RunAnywhere+Storage.swift:72`).
 */
export interface RegisterArchiveModelInput {
  /** Archive download URL (tar.gz / tar.bz2 / tar.xz / zip). */
  url: string;
  /** On-disk layout the URL alone cannot infer (directoryBased, nested, …). */
  structure: ArchiveStructure;
  id?: string;
  name: string;
  framework: InferenceFramework;
  modality?: ModelCategory;
  /** Caller override; inferred from the URL extension when omitted. */
  archiveType?: ArchiveType;
  memoryRequirement?: number;
  /** Exact remote archive bytes, independent from runtime RAM. */
  downloadSize?: number;
  contextLength?: number;
  source?: ModelSource;
  description?: string;
  supportsThinking?: boolean;
  supportsLora?: boolean;
  /** Optional Computer-Use-Agent profile id (see `RunAnywhere.cua.faraProfile`). */
  cuaProfile?: string;
}

/** Infer the archive type from a URL extension. Mirrors Swift `ArchiveType.from(url:)`. */
function inferArchiveType(url: string): ArchiveType {
  const lower = url.split('?')[0]?.toLowerCase() ?? '';
  if (lower.endsWith('.zip')) return ArchiveType.ARCHIVE_TYPE_ZIP;
  if (lower.endsWith('.tar.bz2') || lower.endsWith('.tbz2')) {
    return ArchiveType.ARCHIVE_TYPE_TAR_BZ2;
  }
  if (lower.endsWith('.tar.gz') || lower.endsWith('.tgz')) {
    return ArchiveType.ARCHIVE_TYPE_TAR_GZ;
  }
  if (lower.endsWith('.tar.xz') || lower.endsWith('.txz')) {
    return ArchiveType.ARCHIVE_TYPE_TAR_XZ;
  }
  return ArchiveType.ARCHIVE_TYPE_UNSPECIFIED;
}

/**
 * Register an archive-packaged model (tar.gz / tar.bz2 / tar.xz / zip) where
 * the caller needs to specify the on-disk layout the URL-form `registerModel`
 * cannot infer.
 *
 * Matches Swift: `RunAnywhere.registerModel(archive:structure:...)` — builds
 * the archive artifact (type + caller-specified structure) inline, layers on
 * the caller-supplied capability fields, and persists through the registry's
 * proto save path in a single call.
 */
export async function registerArchiveModel(
  input: RegisterArchiveModelInput,
): Promise<ModelInfo> {
  // Swift parity: guard isInitialized (RunAnywhere+Storage.swift:84-86).
  requireInitialized();
  if (!isNativeModuleAvailable()) throw SDKException.nativeModuleUnavailable();
  const native = requireNativeModule();
  const modality = input.modality ?? ModelCategory.MODEL_CATEGORY_LANGUAGE;
  const memoryHint =
    input.memoryRequirement !== undefined && input.memoryRequirement > 0
      ? input.memoryRequirement
      : undefined;

  const archive = ArchiveArtifact.fromPartial({
    type: input.archiveType ?? inferArchiveType(input.url),
    structure: input.structure,
  });

  const model = ModelInfoCodec.fromPartial({
    id: input.id ?? deriveModelIdFromUrl(input.url, input.name),
    name: input.name,
    category: modality,
    framework: input.framework,
    preferredFramework: input.framework,
    format: ModelFormat.MODEL_FORMAT_UNSPECIFIED,
    downloadUrl: input.url,
    // `ModelInfo.artifactType` is deleted outright — the oneof arm
    // (`archive` here) is itself the artifact-type signal now.
    archive,
    ...(input.source !== undefined ? { source: input.source } : {}),
    supportsThinking: input.supportsThinking ?? false,
    supportsLora: input.supportsLora ?? false,
    ...(memoryHint !== undefined
      ? { memoryRequiredBytes: memoryHint }
      : {}),
    ...(input.downloadSize !== undefined && input.downloadSize > 0
      ? { downloadSizeBytes: input.downloadSize }
      : {}),
    ...(input.contextLength !== undefined && input.contextLength > 0
      ? { contextLength: input.contextLength }
      : {}),
    ...(input.description !== undefined
      ? { metadata: { description: input.description } }
      : {}),
    ...(input.cuaProfile ? { cuaProfile: input.cuaProfile } : {}),
    ...(input.supportsThinking
      ? { thinkingPattern: ThinkingTagPattern.fromPartial({}) }
      : {}),
  });

  const accepted = await native.registerModelProto(
    encodeProtoMessage(model, ModelInfoCodec),
  );
  if (!accepted) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_INVALID_STATE,
      `Model registry rejected archive model '${model.id}'.`,
      { category: ErrorCategory.ERROR_CATEGORY_INTERNAL },
    );
  }
  return model;
}

/**
 * Register a multi-file model where the runtime needs more than one
 * artifact (e.g. VLM main + projector, embedding model + vocab).
 */
export async function registerMultiFileModel(
  input: RegisterMultiFileModelInput
): Promise<ModelInfo> {
  // Swift parity: guard isInitialized (RunAnywhere+Storage.swift:141-143).
  requireInitialized();
  if (!isNativeModuleAvailable()) throw SDKException.nativeModuleUnavailable();
  const native = requireNativeModule();
  const category = input.modality ?? ModelCategory.MODEL_CATEGORY_LANGUAGE;
  // Canonical commons factory: rac_register_multi_file_model_proto builds
  // the MultiFileArtifact ModelInfo and persists it with merge-on-reseed
  // semantics. Role inference stays commons-owned (rac_infer_model_file_role)
  // so tokenizer/config/vocab/mmproj sidecars resolve identically everywhere —
  // unless the caller pins a role explicitly (e.g. a QHexRT `.json` manifest
  // the filename heuristic can't distinguish from a config sidecar).
  const message = RegisterMultiFileModelRequest.fromPartial({
    id: input.id,
    name: input.name,
    framework: input.framework,
    category,
    format: ModelFormat.MODEL_FORMAT_GGUF,
    ...(input.memoryRequirement !== undefined && input.memoryRequirement > 0
      ? {
          memoryRequiredBytes: input.memoryRequirement,
        }
      : {}),
    ...(input.downloadSize !== undefined && input.downloadSize > 0
      ? { downloadSizeBytes: input.downloadSize }
      : {}),
    ...(input.contextLength !== undefined && input.contextLength > 0
      ? { contextLength: input.contextLength }
      : {}),
    ...(input.source !== undefined ? { source: input.source } : {}),
    ...(input.description !== undefined ? { description: input.description } : {}),
    ...(input.supportsThinking !== undefined
      ? { supportsThinking: input.supportsThinking }
      : {}),
    ...(input.supportsLora !== undefined
      ? { supportsLora: input.supportsLora }
      : {}),
    ...(input.cuaProfile ? { cuaProfile: input.cuaProfile } : {}),
    // ModelFileDescriptor.isRequired was renamed isOptional — NOT a bare
    // rename, the boolean polarity inverts too (required=true means
    // optional=false). This is a confirmed live bug when passed through
    // unchanged.
    files: input.files.map((file) => ({
      role:
        file.role ??
        (native.inferModelFileRole(file.filename, category) as ModelFileRole),
      url: file.url,
      filename: file.filename,
      isOptional: !file.isRequired,
    })),
  });
  let saved: Uint8Array;
  try {
    saved = arrayBufferToBytes(
      await native.registerMultiFileModelProto(
        encodeProtoMessage(message, RegisterMultiFileModelRequest),
      ),
    );
  } catch (error) {
    throw await asNativeSDKException(error);
  }
  if (saved.byteLength === 0) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_INVALID_STATE,
      `Model registry rejected multi-file model '${message.id}'.`,
      { category: ErrorCategory.ERROR_CATEGORY_INTERNAL },
    );
  }
  // Swift parity: registerModel(multiFile:) returns the saved RAModelInfo.
  return ModelInfoCodec.decode(saved);
}

// ---------------------------------------------------------------------------
// Listing
// ---------------------------------------------------------------------------

/**
 * Get all registered models. Mirrors Swift's `RunAnywhere.listModels(_:)`:
 * the request's `query` (when set) routes through the query path; an empty
 * request lists everything. Default request is empty — Swift's
 * `RAModelListRequest()` — so `includeCounts` stays at proto default (false).
 */
export async function listModels(
  request: ModelListRequest = ModelListRequest.fromPartial({})
): Promise<ModelListResult> {
  // Swift parity: guard isInitialized returns a failed result
  // (RunAnywhere+ModelRegistry.swift:11-16).
  if (!isSDKInitialized()) {
    return ModelListResult.fromPartial({
      error: SDKException.notInitialized().proto,
    });
  }
  if (!isNativeModuleAvailable()) {
    return ModelListResult.fromPartial({
      error: SDKException.nativeModuleUnavailable().proto,
    });
  }
  // Swift parity: `try? await ensureServicesReady()` (ModelRegistry.swift:17).
  await ensureServicesReadyOrIgnore();
  // Swift parity (CppBridge+ModelRegistry.swift list()): a request with a
  // query dispatches to the query path; otherwise list all.
  if (request.query !== undefined) {
    return queryModels(request.query);
  }
  const native = requireNativeModule();
  const buffer = await native.getAvailableModelsProto();
  const bytes = arrayBufferToBytes(buffer);
  if (bytes.byteLength === 0) {
    return ModelListResult.fromPartial({
      error: SDKException.protoDecodeFailed('getAvailableModelsProto').proto,
    });
  }
  return modelListResult(ModelInfoList.decode(bytes));
}

/**
 * Query registered models. Mirrors Swift's `RunAnywhere.queryModels(_:)`.
 */
export async function queryModels(query: ModelQuery): Promise<ModelListResult> {
  // Swift parity: queryModels delegates to listModels, whose isInitialized
  // guard returns a failed result (RunAnywhere+ModelRegistry.swift:11-25).
  if (!isSDKInitialized()) {
    return ModelListResult.fromPartial({
      error: SDKException.notInitialized().proto,
    });
  }
  if (!isNativeModuleAvailable()) {
    return ModelListResult.fromPartial({
      error: SDKException.nativeModuleUnavailable().proto,
    });
  }
  const native = requireNativeModule();
  const buffer = await native.queryModelsProto(
    encodeProtoMessage(query, ModelQuery)
  );
  const bytes = arrayBufferToBytes(buffer);
  if (bytes.byteLength === 0) {
    return ModelListResult.fromPartial({
      error: SDKException.protoDecodeFailed('queryModelsProto').proto,
    });
  }
  return modelListResult(ModelInfoList.decode(bytes));
}

/**
 * Get one registered model. Mirrors Swift's `RunAnywhere.getModel(_:)`.
 */
export async function getModel(request: ModelGetRequest): Promise<ModelGetResult> {
  // Swift parity: guard isInitialized returns found=false
  // (RunAnywhere+ModelRegistry.swift:28-33).
  if (!isSDKInitialized()) {
    return ModelGetResult.fromPartial({
      found: false,
      error: SDKException.notInitialized().proto,
    });
  }
  if (!isNativeModuleAvailable()) {
    return ModelGetResult.fromPartial({
      found: false,
      error: SDKException.nativeModuleUnavailable().proto,
    });
  }
  // Swift parity: `try? await ensureServicesReady()` (ModelRegistry.swift:34).
  await ensureServicesReadyOrIgnore();
  const native = requireNativeModule();
  const buffer = await native.getModelInfoProto(request.modelId);
  const bytes = arrayBufferToBytes(buffer);
  if (bytes.byteLength === 0) {
    return ModelGetResult.fromPartial({
      found: false,
      error: SDKException.modelNotFound(request.modelId).proto,
    });
  }
  return ModelGetResult.fromPartial({
    found: true,
    model: ModelInfoCodec.decode(bytes),
  });
}

/**
 * Get downloaded models. Mirrors Swift's `RunAnywhere.downloadedModels()`.
 */
export async function downloadedModels(): Promise<ModelListResult> {
  if (!isNativeModuleAvailable()) {
    return ModelListResult.fromPartial({
      error: SDKException.nativeModuleUnavailable().proto,
    });
  }
  const native = requireNativeModule();
  const buffer = await native.getDownloadedModelsProto();
  const bytes = arrayBufferToBytes(buffer);
  if (bytes.byteLength === 0) {
    return ModelListResult.fromPartial({
      error: SDKException.protoDecodeFailed('getDownloadedModelsProto').proto,
    });
  }
  return modelListResult(ModelInfoList.decode(bytes));
}

/**
 * Remove a model's catalog record. Callers must already have unloaded and
 * deleted its local artifacts.
 */
export async function removeModel(modelId: string): Promise<boolean> {
  requireInitialized();
  if (!isNativeModuleAvailable()) {
    throw SDKException.nativeModuleUnavailable();
  }
  const native = requireNativeModule();
  return native.removeModelProto(modelId);
}

/**
 * Import a stable, platform-normalized local model path into the native
 * registry. Mirrors Swift's `RunAnywhere.importModel(_:)`.
 */
export async function importModel(
  request: ModelImportRequest
): Promise<ModelImportResult> {
  // Swift parity: guard isInitialized throws (RunAnywhere+Storage.swift:287-289).
  requireInitialized();
  if (!isNativeModuleAvailable()) {
    return ModelImportResult.fromPartial({
      error: SDKException.nativeModuleUnavailable().proto,
    });
  }

  const native = requireNativeModule();
  const buffer = await native.importModelProto(
    encodeProtoMessage(request, ModelImportRequest)
  );
  const bytes = arrayBufferToBytes(buffer);
  if (bytes.byteLength === 0) {
    return ModelImportResult.fromPartial({
      error: SDKException.protoDecodeFailed('importModelProto').proto,
    });
  }
  return ModelImportResult.decode(bytes);
}

/**
 * `ModelListResult.totalCount`/`downloadedCount`/`availableCount`/
 * `filteredCount` are deleted outright — the message now carries only
 * `models`/`error`. `ModelInfo.isDownloaded` is likewise deleted;
 * `registryStatus` (`MODEL_REGISTRY_STATUS_DOWNLOADED`/`_LOADED`) is the
 * single downloaded-ness signal now (see `model_types.proto`'s
 * `ModelInfo.registry_status` comment).
 */
function modelListResult(models: ModelInfoList): ModelListResult {
  return ModelListResult.fromPartial({
    models,
  });
}

// ---------------------------------------------------------------------------
// Download progress multiplexer (HOTSPOT-RN-CORE-003)
// ---------------------------------------------------------------------------
//
// The native side exposes a single process-wide
// `setDownloadProgressCallbackProto` slot. Concurrent `downloadModel(id)`
// iterators must share that slot, otherwise the most recent caller would
// overwrite the previous iterator's callback and strand its progress events.
//
// This multiplexer registers the native callback exactly once, fan-outs each
// inbound `DownloadProgress` to every subscriber whose `modelId` filter
// matches, and only clears the native slot when the last subscriber leaves.
// Subscribers are responsible for their own filtering/queueing semantics.
type DownloadProgressSubscriber = (progress: DownloadProgress) => void;

interface DownloadProgressEntry {
  modelId: string;
  callback: DownloadProgressSubscriber;
}

const downloadProgressSubscribers = new Set<DownloadProgressEntry>();
let downloadProgressCallbackInstalled: Promise<void> | null = null;

function dispatchDownloadProgress(progressBytes: ArrayBuffer): void {
  const progress = DownloadProgressCodec.decode(arrayBufferToBytes(progressBytes));
  // Snapshot the subscriber set before dispatch — handlers may unsubscribe
  // synchronously on their terminal event, mutating the live set.
  const snapshot = Array.from(downloadProgressSubscribers);
  for (const entry of snapshot) {
    if (progress.modelId && entry.modelId !== progress.modelId) continue;
    try {
      entry.callback(progress);
    } catch {
      // A misbehaving subscriber must not break the fan-out.
    }
  }
}

async function ensureNativeDownloadCallback(): Promise<void> {
  if (downloadProgressCallbackInstalled) {
    await downloadProgressCallbackInstalled;
    return;
  }
  const native = requireNativeModule();
  const pending = native
    .setDownloadProgressCallbackProto(dispatchDownloadProgress)
    .then(() => undefined)
    .catch((err: unknown) => {
      downloadProgressCallbackInstalled = null;
      throw err;
    });
  downloadProgressCallbackInstalled = pending;
  await pending;
}

async function clearNativeDownloadCallbackIfIdle(): Promise<void> {
  if (downloadProgressSubscribers.size > 0) return;
  if (!downloadProgressCallbackInstalled) return;
  downloadProgressCallbackInstalled = null;
  const native = requireNativeModule();
  await native.clearDownloadProgressCallbackProto().catch(() => {});
}

async function subscribeToDownloadProgress(
  entry: DownloadProgressEntry,
): Promise<void> {
  downloadProgressSubscribers.add(entry);
  try {
    await ensureNativeDownloadCallback();
  } catch (err) {
    downloadProgressSubscribers.delete(entry);
    await clearNativeDownloadCallbackIfIdle();
    throw err;
  }
}

async function unsubscribeFromDownloadProgress(
  entry: DownloadProgressEntry,
): Promise<void> {
  downloadProgressSubscribers.delete(entry);
  await clearNativeDownloadCallbackIfIdle();
}

// ---------------------------------------------------------------------------
// Download (canonical async iterable)
// ---------------------------------------------------------------------------

/**
 * `DownloadStage` is deleted from `download_service.proto` outright —
 * `DownloadProgress.state` (`DownloadState`) is the single phase signal now.
 */
function isTerminalProgress(progress: DownloadProgress): boolean {
  return (
    progress.state === DownloadState.DOWNLOAD_STATE_COMPLETED ||
    progress.state === DownloadState.DOWNLOAD_STATE_FAILED ||
    progress.state === DownloadState.DOWNLOAD_STATE_CANCELLED
  );
}

function isCompletedProgress(progress: DownloadProgress): boolean {
  if (progress.state === DownloadState.DOWNLOAD_STATE_FAILED) {
    throw progress.error
      ? new SDKException(progress.error)
      : SDKException.of(
          ErrorCode.ERROR_CODE_DOWNLOAD_FAILED,
          'Download failed',
          { category: ErrorCategory.ERROR_CATEGORY_NETWORK }
        );
  }
  if (progress.state === DownloadState.DOWNLOAD_STATE_CANCELLED) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_CANCELLED,
      'Download cancelled',
      { category: ErrorCategory.ERROR_CATEGORY_NETWORK }
    );
  }
  return progress.state === DownloadState.DOWNLOAD_STATE_COMPLETED;
}

/**
 * Plan a download and retry once after clearing oversize partial bytes.
 *
 * Mirrors Swift's `RunAnywhere+Storage.swift` `planDownload(...)` self-heal:
 * when a previous interrupted download left more bytes on disk than the new
 * plan expects (e.g. a CDN swap shrank Content-Length), commons rejects with
 * "existing partial bytes exceed". Instead of surfacing that as a permanent
 * stuck state, delete the oversize partials and re-plan once. `react-native-fs`
 * is an optional dependency; if it is unavailable we fall back to the original
 * rejection so callers still see a deterministic error.
 */
async function planDownload(
  native: ReturnType<typeof requireNativeModule>,
  request: DownloadPlanRequest
): Promise<DownloadPlanResult> {
  const planBytes = await native.downloadPlanProto(
    encodeProtoMessage(request, DownloadPlanRequest)
  );
  const plan = DownloadPlanResult.decode(arrayBufferToBytes(planBytes));
  if (
    plan.canStart ||
    plan.failureReason !== DownloadFailureReason.DOWNLOAD_FAILURE_REASON_OVERSIZE_PARTIAL_BYTES
  ) {
    return plan;
  }

  // react-native-fs is an optional peer dependency and the require() below is
  // guarded. Type it with a minimal local interface (only the members used) so
  // the SDK source type-checks even when the module's declarations are not
  // resolvable from the consumer's resolution context (e.g. an app that maps
  // the SDK to source rather than its built types).
  let RNFS: {
    exists(path: string): Promise<boolean>;
    unlink(path: string): Promise<void>;
  };
  try {
    RNFS = require('react-native-fs');
  } catch {
    return plan;
  }

  for (const file of plan.files) {
    if (!file.destinationPath) continue;
    if (await RNFS.exists(file.destinationPath)) {
      await RNFS.unlink(file.destinationPath).catch(() => {});
    }
  }

  const retryBytes = await native.downloadPlanProto(
    encodeProtoMessage(request, DownloadPlanRequest)
  );
  return DownloadPlanResult.decode(arrayBufferToBytes(retryBytes));
}

async function persistDownloadCompletion(
  model: ModelInfo,
  progress: DownloadProgress
): Promise<void> {
  const localPath = progress.localPath || model.localPath;
  if (!localPath) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_INVALID_STATE,
      'Download completed without a local_path; cannot import completion into the model registry',
      { category: ErrorCategory.ERROR_CATEGORY_NETWORK }
    );
  }

  // ModelInfo.isDownloaded is deleted outright; registryStatus is the single
  // downloaded-ness signal now.
  const importedModel = ModelInfoCodec.fromPartial({
    ...model,
    localPath,
    registryStatus: ModelRegistryStatus.MODEL_REGISTRY_STATUS_DOWNLOADED,
    isAvailable: true,
    updatedAtUnixMs: Date.now(),
  });
  const result = await importModel(
    ModelImportRequest.fromPartial({
      model: importedModel,
      sourcePath: localPath,
      overwriteExisting: true,
      copyIntoManagedStorage: false,
      validateBeforeRegister: false,
      files: importedModel.multiFile?.files ?? [],
    })
  );

  if (result.error) {
    throw new SDKException(result.error);
  }
}

/**
 * Streaming download of a registered model. Yields proto-canonical
 * `DownloadProgress` events from the native download service.
 *
 * Matches Swift: `RunAnywhere.downloadModelStream(_ model:) ->
 * AsyncThrowingStream<RADownloadProgress, Error>`.
 *
 * Hermes-safe: callers MUST iterate via `iterator.next()` (see CLAUDE.md).
 */
export function downloadModelStream(model: ModelInfo): AsyncIterable<DownloadProgress> {
  const modelId = model.id;
  if (!isNativeModuleAvailable()) {
    return {
      [Symbol.asyncIterator](): AsyncIterator<DownloadProgress> {
        return {
          async next(): Promise<IteratorResult<DownloadProgress>> {
            throw SDKException.nativeModuleUnavailable();
          },
        };
      },
    };
  }

  const native = requireNativeModule();

  return {
    [Symbol.asyncIterator](): AsyncIterator<DownloadProgress> {
      let started = false;
      let completed = false;
      let subscribed = false;
      let activeTaskId: string | undefined;
      let modelForImport: ModelInfo | undefined;
      let completionImported = false;
      const queue: DownloadProgress[] = [];
      let resolver:
        | ((value: IteratorResult<DownloadProgress>) => void)
        | null = null;
      let streamError: Error | null = null;

      const onProgress: DownloadProgressSubscriber = (progress) => {
        try {
          if (resolver) {
            resolver({ value: progress, done: false });
            resolver = null;
          } else {
            queue.push(progress);
          }
        } catch (err) {
          streamError = err instanceof Error ? err : new Error(String(err));
          finish();
        }
      };

      const subscriberEntry: DownloadProgressEntry = {
        modelId,
        callback: onProgress,
      };

      const teardownSubscription = async (): Promise<void> => {
        if (!subscribed) return;
        subscribed = false;
        await unsubscribeFromDownloadProgress(subscriberEntry);
      };

      const finish = () => {
        completed = true;
        if (resolver) {
          resolver({
            value: undefined as unknown as DownloadProgress,
            done: true,
          });
          resolver = null;
        }
      };

      const start = async (): Promise<void> => {
        if (started) return;
        started = true;
        try {
          await ensureServicesReady();
          await subscribeToDownloadProgress(subscriberEntry);
          subscribed = true;
          const modelBuffer = await native.getModelInfoProto(modelId);
          const modelBytes = arrayBufferToBytes(modelBuffer);
          if (modelBytes.byteLength === 0) {
            streamError = new Error(`model ${modelId} is not registered`);
            await teardownSubscription();
            finish();
            return;
          }
          const model = ModelInfoCodec.decode(modelBytes);
          modelForImport = model;
          // Plan fields mirror Swift RunAnywhere+Storage.swift:183-188.
          // `resumeExisting`/`verifyChecksums` are deleted outright:
          // `validateExistingBytes` covers resume validation, and checksums
          // are "verified whenever the catalog has one" by default — there
          // is no separate opt-in field, only `skipChecksumVerification` to
          // opt OUT.
          const planRequest = DownloadPlanRequest.fromPartial({
            modelId,
            model,
            validateExistingBytes: true,
          });
          const plan = await planDownload(native, planRequest);
          if (!plan.canStart) {
            streamError = plan.error
              ? new SDKException(plan.error)
              : new Error(`download plan rejected for ${modelId}`);
            await teardownSubscription();
            finish();
            return;
          }
          // `update_registry_on_completion` was renamed
          // `skip_registry_update`, with INVERTED polarity: the old field's
          // zero value (false) meant "don't auto-update" (registry updates
          // were opt-in); the new field's zero value (false) means "do
          // update" (registry updates are opt-OUT via skip=true). This
          // call site wants commons to skip its own auto-update because
          // `persistDownloadCompletion` below does the registry write
          // itself via `importModel` — i.e. the same "I'll handle it"
          // intent as the old `false`, expressed here as `skip: true`.
          const startRequest = DownloadStartRequest.fromPartial({
            modelId,
            plan,
            skipRegistryUpdate: true,
          });
          const startBytes = await native.downloadStartProto(
            encodeProtoMessage(startRequest, DownloadStartRequest)
          );
          const startResult = DownloadStartResult.decode(
            arrayBufferToBytes(startBytes)
          );
          if (!startResult.accepted) {
            streamError = startResult.error
              ? new SDKException(startResult.error)
              : new Error(`download not accepted for ${modelId}`);
            await teardownSubscription();
            finish();
            return;
          }
          activeTaskId = startResult.taskId;
          if (startResult.initialProgress) {
            queue.push(startResult.initialProgress);
          }
        } catch (err) {
          streamError = err instanceof Error ? err : new Error(String(err));
          await teardownSubscription();
          finish();
        }
      };

      const handleProgress = async (
        progress: DownloadProgress
      ): Promise<void> => {
        if (!isCompletedProgress(progress) || completionImported) return;
        if (!modelForImport) {
          throw SDKException.modelNotFound(modelId);
        }
        await persistDownloadCompletion(modelForImport, progress);
        completionImported = true;
      };

      return {
        async next(): Promise<IteratorResult<DownloadProgress>> {
          if (!started) await start();
          if (queue.length > 0) {
            const value = queue.shift()!;
            if (isTerminalProgress(value)) {
              await handleProgress(value);
              finish();
              await teardownSubscription();
            }
            return { value, done: false };
          }
          if (streamError) throw streamError;
          if (completed) {
            return {
              value: undefined as unknown as DownloadProgress,
              done: true,
            };
          }
          return new Promise<IteratorResult<DownloadProgress>>((resolve) => {
            resolver = resolve;
          }).then(async (result) => {
            if (streamError) throw streamError;
            if (!result.done && isTerminalProgress(result.value)) {
              await handleProgress(result.value);
              finish();
              await teardownSubscription();
            }
            return result;
          });
        },
        async return(): Promise<IteratorResult<DownloadProgress>> {
          if (activeTaskId) {
            const cancelRequest = DownloadCancelRequest.fromPartial({
              taskId: activeTaskId,
              modelId,
              deletePartialBytes: false,
            });
            try {
              await native.downloadCancelProto(
                encodeProtoMessage(cancelRequest, DownloadCancelRequest)
              );
            } catch {
              /* noop */
            }
          }
          await teardownSubscription();
          finish();
          return {
            value: undefined as unknown as DownloadProgress,
            done: true,
          };
        },
      };
    },
  };
}

/**
 * Awaitable download that matches Swift's canonical shape:
 * `RunAnywhere.downloadModel(_ model, onProgress:) async throws -> DownloadProgress`.
 *
 * Drives the underlying `AsyncIterable<DownloadProgress>` internally and calls
 * `onProgress` for each event, returning the final terminal `DownloadProgress`
 * on success or throwing on failure/cancellation — mirroring
 * `RunAnywhere+Storage.swift:177-263`.
 *
 * Callers that prefer the streaming iterable can use
 * `downloadModelStream(model)` directly; both shapes are supported.
 */
export async function downloadModel(
  model: ModelInfo,
  onProgress?: (progress: DownloadProgress) => void,
): Promise<DownloadProgress> {
  // Swift parity: guard isInitialized throws .notInitialized with category
  // .network (RunAnywhere+Storage.swift:176-178).
  if (!isSDKInitialized()) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_NOT_INITIALIZED,
      'SDK not initialized',
      { category: ErrorCategory.ERROR_CATEGORY_NETWORK },
    );
  }
  const iterable = downloadModelStream(model);
  const iterator = iterable[Symbol.asyncIterator]();
  let last: DownloadProgress | undefined;
  while (true) {
    const result = await iterator.next();
    if (result.done) break;
    const progress = result.value;
    onProgress?.(progress);
    last = progress;
    if (isTerminalProgress(progress)) break;
  }
  if (!last) {
    throw SDKException.of(
      ErrorCode.ERROR_CODE_DOWNLOAD_FAILED,
      'Download completed without any progress event',
      { category: ErrorCategory.ERROR_CATEGORY_NETWORK },
    );
  }
  return last;
}

/**
 * Re-sync the native model registry with on-disk state and (optionally) the
 * remote catalog.
 *
 * Matches Swift: `RunAnywhere.refreshModelRegistry(rescanLocal:includeRemoteCatalog:pruneOrphans:)`
 * (`RunAnywhere+ModelRegistry.swift`). Non-throwing like Swift — a failed
 * refresh leaves the current registry contents in place.
 */
export async function refreshModelRegistry(
  options: {
    rescanLocal?: boolean;
    includeRemoteCatalog?: boolean;
    pruneOrphans?: boolean;
  } = {}
): Promise<void> {
  // Swift parity: `guard isInitialized else { return }`
  // (RunAnywhere+ModelRegistry.swift:51).
  if (!isSDKInitialized()) return;
  if (!isNativeModuleAvailable()) return;
  const {
    rescanLocal = true,
    includeRemoteCatalog = false,
    pruneOrphans = false,
  } = options;
  const native = requireNativeModule();
  try {
    await ensureServicesReadyOrIgnore();
    await native.refreshModelRegistry(
      includeRemoteCatalog,
      rescanLocal,
      pruneOrphans
    );
  } catch {
    // Mirrors Swift: refresh is best-effort; the registry keeps its
    // current contents when the native refresh cannot complete.
  }
}

/**
 * Framework the SDK falls back to when a category has no explicit model
 * framework resolved (e.g. a pending UI selection that has not yet matched a
 * catalogued model). Delegates to commons' `rac_model_category_default_framework`
 * — the same C ABI Swift's `RAModelCategory.defaultFramework` calls.
 */
export function getDefaultFramework(
  category: ModelCategory
): InferenceFramework {
  if (!isNativeModuleAvailable()) {
    return InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN;
  }
  return requireNativeModule().modelCategoryDefaultFramework(
    category
  ) as InferenceFramework;
}

/**
 * Infer the role a filename plays inside a multi-file model (primary
 * weights, vision projector, tokenizer/config sidecar, …). Delegates to
 * commons' `rac_infer_model_file_role`. Mirrors Swift
 * `RunAnywhere.inferModelFileRole` (RAModelFileRole+Inference.swift).
 */
export function inferModelFileRole(
  filename: string,
  modality: ModelCategory
): ModelFileRole {
  if (!isNativeModuleAvailable()) {
    return ModelFileRole.MODEL_FILE_ROLE_PRIMARY_MODEL;
  }
  return requireNativeModule().inferModelFileRole(
    filename,
    modality
  ) as ModelFileRole;
}

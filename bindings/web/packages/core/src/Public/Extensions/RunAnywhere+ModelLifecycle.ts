import type {
  CurrentModelRequest,
  CurrentModelResult,
  ModelCategory,
  ModelInfo,
  ModelLoadRequest,
  ModelLoadResult,
  ModelUnloadRequest,
  ModelUnloadResult,
} from '@runanywhere/proto-ts/model_types';
import {
  InferenceFramework,
  ModelCategory as ModelCategoryEnum,
  ModelInfo as ModelInfoCodec,
  ModelLoadRequest as ModelLoadRequestCodec,
  ModelLoadResult as ModelLoadResultCodec,
  ModelRegistryStatus,
  ModelUnloadRequest as ModelUnloadRequestCodec,
} from '@runanywhere/proto-ts/model_types';
import type {
  ComponentLifecycleSnapshot,
  SDKComponent,
} from '@runanywhere/proto-ts/sdk_events';
import { ComponentLifecycleState } from '@runanywhere/proto-ts/component_types';
import { ModelLifecycleAdapter } from '../../Adapters/ModelLifecycleAdapter.js';
import {
  Runtime,
  awaitInFlightAccelerationSwitch,
  hasInFlightAccelerationSwitch,
  prepareModelLoad,
  recoverModelLoadFailure,
  setActiveAccelerationMode,
} from '../../Foundation/RuntimeConfig.js';
import { ProtoErrorCode, SDKException } from '../../Foundation/SDKException.js';
import { ModelRegistry } from './RunAnywhere+ModelRegistry.js';
import { OPFSBridge } from '../../Infrastructure/OPFSBridge.js';
import {
  frameworkOPFSDir,
  isExtractedDirectoryArtifact,
  primaryFilenameFromModel,
} from '../../Infrastructure/FrameworkOPFSPaths.js';
import {
  getAllRegisteredModules,
  getCapabilityOwnerModules,
  getModuleForModel,
  getWasmModuleRecord,
  recordModelLifecycle,
} from '../../runtime/EmscriptenModule.js';
import type { EmscriptenRunanywhereModule, WasmCapability } from '../../runtime/EmscriptenModule.js';
import { getActiveBackendWorkerHost } from '../../runtime/BackendWorkerHost.js';
import { getBackendWorkerHost } from '../../runtime/BackendWorkerHostRegistry.js';
import type { BackendWorkerModality } from '../../runtime/BackendWorkerProtocol.js';
import {
  clearModelOwnedByBackendWorker,
  getBackendWorkerOwner,
  isModelOwnedByBackendWorker,
  listBackendWorkerOwnedModels,
  markModelOwnedByBackendWorker,
} from '../../runtime/BackendWorkerModelOwnership.js';

export type {
  CurrentModelRequest,
  CurrentModelResult,
  ModelLoadRequest,
  ModelLoadResult,
  ModelUnloadRequest,
  ModelUnloadResult,
} from '@runanywhere/proto-ts/model_types';
export type {
  ComponentLifecycleEvent,
  ComponentLifecycleSnapshot,
  SDKComponent,
} from '@runanywhere/proto-ts/sdk_events';
export { ComponentLifecycleState } from '@runanywhere/proto-ts/component_types';

function requireAdapter(
  framework?: InferenceFramework | null,
): ModelLifecycleAdapter {
  const adapter = (framework !== undefined && framework !== null)
    ? ModelLifecycleAdapter.tryDefaultForFramework(framework)
    : ModelLifecycleAdapter.tryDefault();
  if (!adapter) {
    throw SDKException.backendNotAvailable(
      'ModelLifecycle',
      'RunAnywhere model lifecycle proto adapter is not installed. Register a backend WASM module (e.g. LlamaCPP.register()) during app init.',
    );
  }
  return adapter;
}

interface ModelLoadRoute {
  adapter: ModelLifecycleAdapter;
  framework?: InferenceFramework;
}

function isConcreteFramework(
  framework: InferenceFramework | null | undefined,
): framework is InferenceFramework {
  return framework !== undefined
    && framework !== null
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_UNSPECIFIED
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN;
}

/** Map model categories to the primitive capabilities advertised by Web backends. */
function modelLoadCapability(category?: ModelCategory): WasmCapability | undefined {
  switch (category) {
    case ModelCategoryEnum.MODEL_CATEGORY_LANGUAGE: return 'llm';
    case ModelCategoryEnum.MODEL_CATEGORY_VISION:
    case ModelCategoryEnum.MODEL_CATEGORY_MULTIMODAL: return 'vlm';
    case ModelCategoryEnum.MODEL_CATEGORY_SPEECH_RECOGNITION: return 'stt';
    case ModelCategoryEnum.MODEL_CATEGORY_SPEECH_SYNTHESIS: return 'tts';
    case ModelCategoryEnum.MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION: return 'vad';
    case ModelCategoryEnum.MODEL_CATEGORY_EMBEDDING: return 'embedding';
    case ModelCategoryEnum.MODEL_CATEGORY_IMAGE_GENERATION: return 'diffusion';
    case ModelCategoryEnum.MODEL_CATEGORY_SPEAKER_DIARIZATION: return 'diarization';
    case ModelCategoryEnum.MODEL_CATEGORY_SEMANTIC_SEGMENTATION: return 'segmentation';
    case ModelCategoryEnum.MODEL_CATEGORY_RERANK: return 'rerank';
    default: return undefined;
  }
}

/** Select the first registered Web WASM that supports this ordered load request. */
function selectModelLoadRoute(
  request: ModelLoadRequest,
  model: ModelInfo | null,
): ModelLoadRoute {
  const capability = modelLoadCapability(model?.category ?? request.category);
  const candidates = [
    request.framework,
    ...(request.backendPreferences ?? []),
    model?.framework,
  ];
  const visited = new Set<InferenceFramework>();
  for (const framework of candidates) {
    if (!isConcreteFramework(framework) || visited.has(framework)) continue;
    visited.add(framework);
    const module = ModelLifecycleAdapter.moduleForFramework(framework);
    if (module) {
      const adapter = ModelLifecycleAdapter.fromModule(module);
      // Consult the candidate's own registration: a last-writer capability
      // slot can point at a sibling that implements the same primitive.
      const record = getWasmModuleRecord(lifecycleModuleAsEmscripten(adapter));
      if (capability && !record?.capabilities.includes(capability)) continue;
      return {
        adapter,
        framework,
      };
    }
  }

  const fallbackFramework = model?.framework ?? request.framework;
  const adapter = requireAdapter(fallbackFramework);
  const record = getWasmModuleRecord(lifecycleModuleAsEmscripten(adapter));
  if (capability && record && !record.capabilities.includes(capability)) {
    throw SDKException.backendNotAvailable(
      'ModelLifecycle',
      `No requested or catalog backend supports the '${capability}' capability. Register a compatible backend before loading this model.`,
    );
  }
  return {
    adapter,
    framework: isConcreteFramework(fallbackFramework) ? fallbackFramework : undefined,
  };
}

function lifecycleModuleAsEmscripten(
  adapter: ModelLifecycleAdapter,
): EmscriptenRunanywhereModule {
  return adapter.boundModule as unknown as EmscriptenRunanywhereModule;
}

function isLlamaWorkerEligible(
  model: ModelInfo | null,
  request: ModelLoadRequest,
  loadFramework?: InferenceFramework,
): boolean {
  const framework = loadFramework ?? request.framework ?? model?.framework;
  if (
    isConcreteFramework(framework)
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP
  ) {
    return false;
  }
  const category = model?.category ?? request.category;
  return (
    category === ModelCategoryEnum.MODEL_CATEGORY_LANGUAGE
    || category === ModelCategoryEnum.MODEL_CATEGORY_VISION
    || category === ModelCategoryEnum.MODEL_CATEGORY_MULTIMODAL
    || category === ModelCategoryEnum.MODEL_CATEGORY_EMBEDDING
    || category === undefined
  );
}

function onnxWorkerModality(
  model: ModelInfo | null,
  request: ModelLoadRequest,
  loadFramework?: InferenceFramework,
): 'stt' | 'tts' | 'vad' | 'embeddings' | null {
  const framework = loadFramework ?? request.framework ?? model?.framework;
  if (
    isConcreteFramework(framework)
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_ONNX
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_SHERPA
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_PIPER_TTS
  ) {
    return null;
  }
  const category = model?.category ?? request.category;
  switch (category) {
    case ModelCategoryEnum.MODEL_CATEGORY_SPEECH_RECOGNITION:
      return 'stt';
    case ModelCategoryEnum.MODEL_CATEGORY_SPEECH_SYNTHESIS:
      return 'tts';
    case ModelCategoryEnum.MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION:
      return 'vad';
    case ModelCategoryEnum.MODEL_CATEGORY_EMBEDDING:
      return 'embeddings';
    default:
      return null;
  }
}

interface BackendWorkerLoadRoute {
  backendId: 'llamacpp' | 'onnx';
  modality: BackendWorkerModality;
}

function backendWorkerLoadRoute(
  model: ModelInfo | null,
  request: ModelLoadRequest,
  loadFramework?: InferenceFramework,
): BackendWorkerLoadRoute | null {
  const onnxModality = onnxWorkerModality(model, request, loadFramework);
  if (onnxModality) return { backendId: 'onnx', modality: onnxModality };
  if (isLlamaWorkerEligible(model, request, loadFramework)) {
    const category = model?.category ?? request.category;
    return {
      backendId: 'llamacpp',
      modality: category === ModelCategoryEnum.MODEL_CATEGORY_EMBEDDING
        ? 'embeddings'
        : 'llm',
    };
  }
  return null;
}

/**
 * Resolved route snapshot for one load — the same id space
 * `BackendWorkerLoadRoute` uses, or `null` when no registered backend serves it.
 */
export interface ModelLoadBackendRoute {
  /** Owning backend id, or `null` when unknown/unregistered. */
  backendId: 'llamacpp' | 'onnx' | null;
  /** Serving framework the router picked, when resolvable. */
  framework?: InferenceFramework;
}

function backendIdForFramework(
  framework: InferenceFramework | null | undefined,
): ModelLoadBackendRoute['backendId'] {
  if (framework === InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP) return 'llamacpp';
  if (
    framework === InferenceFramework.INFERENCE_FRAMEWORK_ONNX
    || framework === InferenceFramework.INFERENCE_FRAMEWORK_SHERPA
    || framework === InferenceFramework.INFERENCE_FRAMEWORK_PIPER_TTS
  ) {
    return 'onnx';
  }
  return null;
}

/**
 * Which backend a load will execute through, without running it.
 *
 * Reuses the exact routing machinery the load itself uses
 * (`selectModelLoadRoute` + `backendWorkerLoadRoute` + the serving module's
 * recorded backend kind) — mirroring the ordered preferences/capability
 * selection here would drift and misname the owner. Public API callers use
 * this to scope per-load settings (e.g. the llama.cpp-only acceleration
 * switcher) to the backend that will actually serve the request.
 */
export function describeModelLoadBackend(
  request: ModelLoadRequest,
  model: ModelInfo | null,
): ModelLoadBackendRoute {
  let route: ModelLoadRoute | null;
  try {
    route = selectModelLoadRoute(request, model);
  } catch {
    route = null;
  }
  if (route) {
    const workerRoute = backendWorkerLoadRoute(model, request, route.framework);
    // Mirror `loadModelViaBackendWorker` dispatch exactly: when a live host
    // exists for the worker route, the load executes there, so describe that
    // backend — even if the last-writer module record would name a sibling.
    if (workerRoute && getActiveBackendWorkerHost(workerRoute.backendId)) {
      return { backendId: workerRoute.backendId, framework: route.framework };
    }
    // No live worker for that route: fall back to the module that will
    // execute the load — a health fallback can resolve a framework to a
    // module outside that framework's owner (e.g. an ONNX framework falling
    // back to the llama module), and only llama.cpp must ever receive
    // `Runtime.setAcceleration`. Falls back through the worker route and the
    // framework when the record is not a backend kind.
    const record = getWasmModuleRecord(lifecycleModuleAsEmscripten(route.adapter));
    const recordBackend = record?.backend === 'llamacpp'
      ? 'llamacpp'
      : record?.backend === 'onnx-sherpa'
        ? 'onnx'
        : null;
    return {
      backendId: recordBackend ?? workerRoute?.backendId ?? null,
      framework: route.framework,
    };
  }
  const fallbackFramework = request.framework ?? model?.framework;
  const fallbackBackend = backendIdForFramework(fallbackFramework);
  // Route selection failed. Suppress speculative switching only while a
  // llama.cpp module is still registered (a resident session must not be
  // disturbed before a doomed load). If no llama module remains, allow the
  // explicit accelerator request through so a direct-mode CPU retry can
  // rebuild it. ONNX/Sherpa/Piper keep their fallback routing.
  const llamaRegistered = ModelLifecycleAdapter.moduleForFramework(
    InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
  ) !== null;
  return {
    backendId: fallbackBackend === 'llamacpp' && llamaRegistered ? null : fallbackBackend,
    framework: fallbackFramework,
  };
}

/** Where a successfully loaded model actually runs, as its owner reports it. */
export interface LoadedModelPlacement {
  /** Owning backend id, or `null` when the owner cannot be determined. */
  backendId: ModelLoadBackendRoute['backendId'];
  /**
   * Device the owner reports (`'cpu'` | `'webgpu'`), or `null` when it
   * publishes no device diagnostics — never a fabricated default.
   */
  device: 'cpu' | 'webgpu' | null;
  /**
   * Execution context of the recorded model **owner**: `'worker'` when a
   * BackendWorker owns the model (Web-specific metadata about which module
   * records residency, not a health guarantee), `'main'` for a main-thread
   * WASM module, and `null` when the owner cannot be determined. The
   * owner's device (and any health caveat) travels separately in `device`.
   */
  executionContext: 'worker' | 'main' | null;
}

/** Deliberately narrow a health `details` blob to a validated device value. */
function deviceFromHealthDetails(details: unknown): 'cpu' | 'webgpu' | null {
  if (typeof details !== 'object' || details === null) return null;
  const acceleration = (details as { acceleration?: unknown }).acceleration;
  return acceleration === 'webgpu' || acceleration === 'cpu' ? acceleration : null;
}

/** Deliberately narrow a module-registration acceleration string. */
function deviceFromModuleRecord(acceleration: string | null | undefined): 'cpu' | 'webgpu' | null {
  return acceleration === 'webgpu' || acceleration === 'cpu' ? acceleration : null;
}

/**
 * Report where `modelId` runs right now, from the runtime that owns it.
 *
 * Worker-owned models are asked via `host.health()` — `Runtime.active` tracks
 * the main-thread llama bridge and drifts from the worker's device after a
 * bridge-side acceleration switch; ownership resolves to a `'worker'`
 * context even when that health probe is absent or unhealthy (device becomes
 * unknown, not a substitute mode). A main-thread llama model prefers the
 * owning module's validated registration acceleration — a llama BackendWorker
 * may share the backend with a direct-only model, so the global badge can lie
 * — and falls back to `Runtime.active` only when no llama worker exists.
 * Main-thread ONNX/Sherpa reads `Runtime.speech.acceleration`, fixed at
 * `ONNX.register()`. Everything else reports `null` so callers say "unknown"
 * instead of a fake CPU claim.
 */
export async function resolveLoadedModelPlacement(
  modelId: string,
  framework: InferenceFramework | null | undefined,
): Promise<LoadedModelPlacement> {
  for (const backendId of ['llamacpp', 'onnx'] as const) {
    if (isModelOwnedByBackendWorker(modelId, backendId)) {
      // Worker ownership stays authoritative even when its host or its
      // diagnostics are unavailable: never substitute the main bridge's
      // mode for a worker-owned model.
      const host = getActiveBackendWorkerHost(backendId);
      if (!host) return { backendId, device: null, executionContext: 'worker' };
      try {
        const health = await host.health();
        // Accept CPU/WebGPU only from a healthy response with a shaped
        // details object; anything else is unknown, never a fabricated mode.
        if (!health.healthy) return { backendId, device: null, executionContext: 'worker' };
        return {
          backendId,
          device: deviceFromHealthDetails(health.details),
          executionContext: 'worker',
        };
      } catch {
        // Device is a diagnostic, not a load contract: a failed health probe
        // reports unknown rather than a stale mode.
        return { backendId, device: null, executionContext: 'worker' };
      }
    }
  }
  const backendId = backendIdForFramework(framework);
  if (backendId === 'llamacpp') {
    // Direct llama: prefer the actual model-owning main module's validated
    // registration acceleration. A llama BackendWorker may still be
    // configured beside it (its CPU companion bridge shares the backend),
    // so the global `Runtime.active` badge — which can describe the
    // worker — must not stand in for a direct-only model. A model without
    // a recorded main owner keeps the `Runtime.active` fallback only when
    // no llama worker exists at all; otherwise the device is unknown.
    const owningModule = getModuleForModel(modelId);
    if (owningModule) {
      return {
        backendId,
        device: deviceFromModuleRecord(getWasmModuleRecord(owningModule)?.acceleration),
        executionContext: 'main',
      };
    }
    if (getBackendWorkerHost('llamacpp') === null) {
      return { backendId, device: Runtime.active, executionContext: 'main' };
    }
    return { backendId, device: null, executionContext: 'main' };
  }
  if (backendId === 'onnx') {
    return { backendId, device: Runtime.speech.acceleration, executionContext: 'main' };
  }
  return { backendId: null, device: null, executionContext: null };
}

function hydratePathsForModel(model: ModelInfo | null): string[] {
  if (!model?.localPath) return [];
  const files = model.multiFile?.files ?? [];
  if (files.length > 1) {
    return files
      .map((file) => (file.filename ? `${model.localPath}/${file.filename}` : ''))
      .filter(Boolean);
  }
  return [model.localPath];
}

function currentModelFromBackendWorker(
  request: CurrentModelRequest,
): CurrentModelResult | null {
  const owned = listBackendWorkerOwnedModels();
  if (owned.length === 0) return null;

  for (const entry of owned) {
    const snapshot = safeGetModelSnapshot(entry.modelId);
    if (!snapshot) continue;
    const model = entry.framework !== undefined
      ? { ...snapshot, framework: entry.framework }
      : snapshot;
    if (
      request.category !== undefined
      && request.category !== null
      && model.category !== undefined
      && model.category !== request.category
    ) {
      continue;
    }
    if (
      request.framework !== undefined
      && request.framework !== null
      && request.framework !== InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN
      && model.framework !== undefined
      && model.framework !== request.framework
    ) {
      continue;
    }
    return {
      modelId: entry.modelId,
      model: request.includeModelMetadata ? model : undefined,
      loadedAtUnixMs: entry.loadedAtUnixMs,
      found: true,
      category: model.category ?? ModelCategoryEnum.MODEL_CATEGORY_UNSPECIFIED,
      framework: model.framework ?? InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN,
      resolvedPath: model.localPath ?? '',
      resolvedArtifacts: model.multiFile?.files ?? [],
    };
  }
  return null;
}

/**
 * In-flight previous-owner unloads, keyed by the owner being unloaded: the
 * main-thread WASM module, or the BackendWorker id. `releasePreviousModelOwner`
 * runs in the background, so a later load onto the same owner must wait for it
 * (`awaitPendingRelease`) or it could interleave with, and be undone by, the
 * unload still running there (JSPI lets `unloadAsync` suspend mid-flight).
 */
const pendingModuleReleases = new WeakMap<object, Promise<void>>();
const pendingWorkerReleases = new Map<'llamacpp' | 'onnx', Promise<void>>();

function trackRelease(
  owner: { module: object } | { backendId: 'llamacpp' | 'onnx' },
  run: (previous: Promise<void> | undefined) => Promise<void>,
): Promise<void> {
  const previous = 'module' in owner
    ? pendingModuleReleases.get(owner.module)
    : pendingWorkerReleases.get(owner.backendId);
  // `run` never rejects, so the stored promise is always safe to await.
  const current: Promise<void> = run(previous).finally(() => {
    if ('module' in owner) {
      if (pendingModuleReleases.get(owner.module) === current) pendingModuleReleases.delete(owner.module);
    } else if (pendingWorkerReleases.get(owner.backendId) === current) {
      pendingWorkerReleases.delete(owner.backendId);
    }
  });
  if ('module' in owner) pendingModuleReleases.set(owner.module, current);
  else pendingWorkerReleases.set(owner.backendId, current);
  return current;
}

function pendingReleaseFor(
  target: { module: object } | { backendId: 'llamacpp' | 'onnx' },
): Promise<void> | undefined {
  return 'module' in target
    ? pendingModuleReleases.get(target.module)
    : pendingWorkerReleases.get(target.backendId);
}

/**
 * Wait until `target` has no previous-owner unload running (never rejects).
 * Re-reads the owner's latest release after each wait, so releases queued
 * while this load was waiting are also awaited.
 */
async function awaitPendingRelease(
  target: { module: object } | { backendId: 'llamacpp' | 'onnx' },
): Promise<void> {
  for (let pending = pendingReleaseFor(target); pending; pending = pendingReleaseFor(target)) {
    await pending;
  }
}

/**
 * Release the copy of `modelId` held by its previous owner after it loaded
 * successfully elsewhere. `nextBackendId` names the BackendWorker that now
 * owns it (undefined = main thread), and `nextModule` the main-thread WASM
 * that now owns it (undefined = a worker). Ownership bookkeeping is updated
 * synchronously, so callers start this without awaiting and record the new
 * owner immediately afterwards; the unload itself completes in the background.
 * The unload is registered per previous owner, so later loads and unloads on
 * that module/worker wait for it (see `awaitPendingRelease`).
 */
function releasePreviousModelOwner(
  modelId: string,
  nextBackendId?: 'llamacpp' | 'onnx',
  nextModule?: EmscriptenRunanywhereModule,
): Promise<void> {
  if (!modelId) return Promise.resolve();
  const request: ModelUnloadRequest = { modelId, unloadAll: false };
  const workerOwner = getBackendWorkerOwner(modelId);
  const previousModule = workerOwner ? null : getModuleForModel(modelId);
  if (workerOwner === nextBackendId || (!workerOwner && previousModule === nextModule)) {
    return Promise.resolve();
  }
  if (workerOwner) clearModelOwnedByBackendWorker(modelId, workerOwner);
  if (previousModule) recordModelLifecycle(modelId, previousModule, false);
  const owner = workerOwner
    ? { backendId: workerOwner }
    : previousModule ? { module: previousModule as object } : null;
  if (!owner) return Promise.resolve();
  // Pin the host that owned the old copy now: resolving by backend id when the
  // queued release runs could hit a successor host registered in the meantime.
  const ownerHost = workerOwner ? getActiveBackendWorkerHost(workerOwner) : null;
  return trackRelease(owner, async (previous) => {
    // Queue behind an earlier unload on the same owner.
    await previous;
    // Best effort: the new load already succeeded, so a failed release must not fail it.
    try {
      if (workerOwner) {
        // The old host was replaced or removed while queued: its copy is gone
        // with it, and a successor's independently loaded model must stay.
        const host = getActiveBackendWorkerHost(workerOwner) === ownerHost ? ownerHost : null;
        const requestBytes = ModelUnloadRequestCodec.encode(request).finish();
        await host?.unloadModel(workerOwner === 'onnx' ? 'stt' : 'llm', { requestBytes });
      } else if (previousModule) {
        await ModelLifecycleAdapter.fromModule(
          previousModule as unknown as Parameters<typeof ModelLifecycleAdapter.fromModule>[0],
        ).unloadAsync(request);
      }
    } catch { /* ignore */ }
  });
}

/** Load errors caused by a worker host replaced mid-wait; recovery must not retry them. */
const staleWorkerHostErrors = new WeakSet<object>();

async function loadModelViaBackendWorker(
  request: ModelLoadRequest,
  model: ModelInfo | null,
  adapter: ModelLifecycleAdapter,
  workerRoute: BackendWorkerLoadRoute | null,
): Promise<ModelLoadResult | null> {
  // Prefer an explicit snapshot, else the live registry entry. The worker
  // route was resolved from the same ordered framework candidates as the
  // main-thread adapter so hydration and execution cannot choose different
  // WASM owners.
  const resolved = model ?? (
    request.modelId ? ModelRegistry.getModel(request.modelId) : null
  );
  if (!workerRoute) return null;
  const { backendId, modality } = workerRoute;
  const host = getActiveBackendWorkerHost(backendId);
  if (!host) return null;
  if (!resolved) {
    throw SDKException.fromCode(
      -ProtoErrorCode.ERROR_CODE_MODEL_NOT_FOUND,
      `model not found in registry: ${request.modelId}`,
      'loadModel',
    );
  }

  const requestBytes = ModelLoadRequestCodec.encode(request).finish();
  const modelInfoBytes = ModelInfoCodec.encode(resolved).finish();
  await awaitPendingRelease({ backendId });
  // The wait yields, so the worker registration chosen above may have been
  // replaced or removed (e.g. `ONNX.unregister()`). Never call a stale host and
  // never fall back silently to main-thread loading: reject so the caller
  // re-routes against the current backend.
  if (getActiveBackendWorkerHost(backendId) !== host) {
    const stale = SDKException.fromCode(
      -ProtoErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
      `BackendWorker '${backendId}' changed or was unregistered while waiting for a previous model release`,
      'loadModel',
    );
    staleWorkerHostErrors.add(stale);
    throw stale;
  }
  const response = await host.loadModel(
    modality,
    {
      requestBytes,
      modelInfoBytes,
      hydratePaths: hydratePathsForModel(resolved),
    },
  ) as { resultBytes?: Uint8Array };
  if (!response?.resultBytes) {
    throw SDKException.fromCode(
      -ProtoErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
      'BackendWorker model load returned no result bytes',
      'loadModel',
    );
  }
  const result = ModelLoadResultCodec.decode(response.resultBytes);
  if (getActiveBackendWorkerHost(backendId) !== host) {
    const stale = SDKException.fromCode(
      -ProtoErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
      `BackendWorker '${backendId}' changed or was unregistered while loading the model`,
      'loadModel',
    );
    staleWorkerHostErrors.add(stale);
    throw stale;
  }
  if (!result.error) {
    void releasePreviousModelOwner(request.modelId, backendId);
    markModelOwnedByBackendWorker(
      request.modelId,
      backendId,
      isConcreteFramework(result.framework) ? result.framework : undefined,
    );
    recordModelLifecycle(request.modelId, lifecycleModuleAsEmscripten(adapter), true);
    await publishBackendWorkerAcceleration(backendId, host);
  }
  return result;
}

/**
 * Republish the device a worker actually runs on after a successful load.
 *
 * A WebGPU worker that Abort()ed restarts on CPU on the next init without
 * registering again, so the mode published at registration would otherwise
 * keep reporting WebGPU for CPU inference. Diagnostics only: a failed probe
 * must never fail the load that already succeeded.
 */
async function publishBackendWorkerAcceleration(
  backendId: 'llamacpp' | 'onnx',
  host: { health: () => Promise<{ healthy: boolean; details?: unknown }> },
): Promise<void> {
  if (backendId !== 'llamacpp') return;
  try {
    const health = await host.health();
    const device = health.healthy ? deviceFromHealthDetails(health.details) : null;
    if (device) setActiveAccelerationMode(device);
  } catch {
    // Keep the last known mode: the load already succeeded, and a crashed
    // worker clears the published mode through `handleCrash`.
  }
}

function registeredLifecycleAdapters(): ModelLifecycleAdapter[] {
  return getAllRegisteredModules().map((module) => (
    ModelLifecycleAdapter.fromModule(module)
  ));
}

/**
 * Resolve a model-specific unload to the WASM that owns its framework.
 *
 * Every backend has a private `g_loaded` map. The model registry is mirrored
 * across modules, so its framework is the durable ownership signal even after
 * another backend becomes the legacy default. Requests without an owner
 * signal (category-only, unknown model, or unscoped unload-all) must fan out.
 */
function adaptersForUnload(request: ModelUnloadRequest): ModelLifecycleAdapter[] {
  const ownedModule = request.modelId ? getModuleForModel(request.modelId) : null;
  if (ownedModule) {
    return [ModelLifecycleAdapter.fromModule(
      ownedModule as unknown as Parameters<typeof ModelLifecycleAdapter.fromModule>[0],
    )];
  }
  const snapshot = request.modelId ? safeGetModelSnapshot(request.modelId) : null;
  const framework = snapshot?.framework ?? request.framework;
  if (
    framework !== undefined
    && framework !== null
    && framework !== InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN
  ) {
    return [requireAdapter(framework)];
  }

  const registered = registeredLifecycleAdapters();
  return registered.length > 0 ? registered : [requireAdapter()];
}

function aggregateUnloadResults(
  results: readonly (ModelUnloadResult | null)[],
): ModelUnloadResult | null {
  const present = results.filter((result): result is ModelUnloadResult => result !== null);
  if (present.length === 0) return null;
  if (present.length === 1) return present[0];

  const anySuccess = present.some((result) => !result.error);
  const unloadedModelIds = Array.from(new Set(
    present.flatMap((result) => result.unloadedModelIds),
  )).sort((left, right) => left.localeCompare(right));
  const warnings = Array.from(new Set(
    present.flatMap((result) => result.warnings),
  )).sort((left, right) => left.localeCompare(right));

  return {
    unloadedModelIds,
    // Success signalled by absence of error; all-failed aggregates carry the
    // first failure's structured error.
    error: anySuccess ? undefined : present.find((result) => result.error)?.error,
    unloadedAtUnixMs: Math.max(...present.map((result) => result.unloadedAtUnixMs)),
    warnings,
  };
}

function unloadAcrossAdapters(request: ModelUnloadRequest): ModelUnloadResult | null {
  const results: Array<ModelUnloadResult | null> = [];
  let firstError: unknown;
  for (const adapter of adaptersForUnload(request)) {
    try {
      const result = adapter.unload(request);
      results.push(result);
      if (result && !result.error) {
        for (const modelId of result.unloadedModelIds) {
          recordModelLifecycle(modelId, lifecycleModuleAsEmscripten(adapter), false);
        }
      }
    } catch (error) {
      firstError ??= error;
    }
  }
  if (firstError !== undefined) throw firstError;
  return aggregateUnloadResults(results);
}

async function unloadAcrossAdaptersAsync(
  request: ModelUnloadRequest,
): Promise<ModelUnloadResult | null> {
  const results: Array<ModelUnloadResult | null> = [];
  let firstError: unknown;
  // Keep cleanup sequential: each Emscripten module owns independent native
  // state, and deterministic teardown is more important than parallelism here.
  for (const adapter of adaptersForUnload(request)) {
    try {
      const result = await adapter.unloadAsync(request);
      results.push(result);
      if (result && !result.error) {
        for (const modelId of result.unloadedModelIds) {
          recordModelLifecycle(modelId, lifecycleModuleAsEmscripten(adapter), false);
        }
      }
    } catch (error) {
      firstError ??= error;
    }
  }
  if (firstError !== undefined) throw firstError;
  return aggregateUnloadResults(results);
}

/**
 * Fan a category-only unload out to worker-resident models.
 *
 * A category-only async request (no `modelId`, `unloadAll:false`) never
 * satisfies the modelId/unloadAll worker-dispatch guard in `unloadModelAsync`,
 * so a model of that category living in a BackendWorker (e.g. ONNX embeddings
 * in the onnx worker) would stay loaded while the main-thread adapters report
 * success. Dispatch the same category request to every active worker that owns
 * a model of the requested category, then drop those ownership records.
 */
async function unloadCategoryAcrossWorkers(request: ModelUnloadRequest): Promise<void> {
  if (request.modelId || request.unloadAll) return;
  const { category } = request;
  if (category === undefined || category === ModelCategoryEnum.MODEL_CATEGORY_UNSPECIFIED) return;

  const idsByBackend = new Map<'llamacpp' | 'onnx', string[]>();
  for (const owned of listBackendWorkerOwnedModels()) {
    if (safeGetModelSnapshot(owned.modelId)?.category !== category) continue;
    const ids = idsByBackend.get(owned.backendId) ?? [];
    ids.push(owned.modelId);
    idsByBackend.set(owned.backendId, ids);
  }
  if (idsByBackend.size === 0) return;

  const requestBytes = ModelUnloadRequestCodec.encode(request).finish();
  for (const [backendId, modelIds] of idsByBackend) {
    const host = getActiveBackendWorkerHost(backendId);
    if (!host) continue;
    await host.unloadModel(backendId === 'onnx' ? 'stt' : 'llm', { requestBytes });
    for (const modelId of modelIds) clearModelOwnedByBackendWorker(modelId, backendId);
  }
}

async function resolveLocalPathFromOpfs(model: ModelInfo): Promise<string | null> {
  if (model.localPath) return model.localPath;

  const frameworkDir = frameworkOPFSDir(model.framework as InferenceFramework);
  if (!frameworkDir) return null;

  const modelDir = `/opfs/RunAnywhere/Models/${frameworkDir}/${model.id}`;
  const isMultiFile = (model.multiFile?.files?.length ?? 0) > 1;
  // Whisper/Piper (and other Sherpa archives) land as extracted directories;
  // the .tar.gz primary name from downloadUrl is deleted after unpack.
  if (isExtractedDirectoryArtifact(model) || isMultiFile) {
    const hasDir = await OPFSBridge.directoryHasArtifacts([
      'RunAnywhere',
      'Models',
      frameworkDir,
      model.id,
    ]);
    return hasDir ? modelDir : null;
  }

  const filename = primaryFilenameFromModel(model);
  if (!filename) return null;

  const opfsPath = `${modelDir}/${filename}`;
  if (!(await OPFSBridge.exists(opfsPath))) return null;
  if (!(await isOpfsArtifactComplete(opfsPath, expectedDownloadBytes(model)))) return null;
  return opfsPath;
}

/** Expected on-disk payload size for completeness checks after interrupted downloads. */
function expectedDownloadBytes(model: ModelInfo): number {
  const fromFiles = (model.multiFile?.files ?? []).reduce(
    (total, file) => total + Math.max(0, Number(file.sizeBytes ?? 0)),
    0,
  );
  return Math.max(0, Number(model.downloadSizeBytes ?? 0), fromFiles);
}

/**
 * True when OPFS holds enough of the payload to treat the download as finished.
 * Uses the same 80% threshold as commons `validate_downloaded_sizes` so a
 * mid-refresh partial never masquerades as a ready model.
 */
async function isOpfsArtifactComplete(path: string, expectedBytes: number): Promise<boolean> {
  const size = await OPFSBridge.fileSize(path);
  if (size <= 0) return false;
  if (expectedBytes <= 0) return true;
  return size * 5 >= expectedBytes * 4;
}

function opfsSegmentsFromPath(path: string): string[] | null {
  if (!path.startsWith('/opfs/')) return null;
  const segments = path.slice('/opfs/'.length).split('/').filter(Boolean);
  return segments.length > 0 ? segments : null;
}

async function assertDownloadedArtifactReady(model: ModelInfo): Promise<void> {
  const localPath = model.localPath;
  if (!localPath) return;
  const expected = expectedDownloadBytes(model);
  const files = model.multiFile?.files ?? [];
  if (files.length > 1) {
    for (const file of files) {
      if (!file.filename) continue;
      const filePath = `${localPath}/${file.filename}`;
      const fileExpected = Math.max(0, Number(file.sizeBytes ?? 0));
      if (!(await OPFSBridge.exists(filePath))
        || !(await isOpfsArtifactComplete(filePath, fileExpected))) {
        throw new Error(
          `Model download is incomplete for '${file.filename}'. `
          + 'Tap Retry to finish downloading before using this model.',
        );
      }
    }
    return;
  }

  // Archive-extracted speech models (Whisper/Piper) set localPath to a
  // directory. OPFS fileSize() on a directory is always 0, which previously
  // failed Voice AI setup with "incomplete (0 of ~N bytes)" even after a
  // successful extract.
  const segments = opfsSegmentsFromPath(localPath);
  if (segments && await OPFSBridge.isOPFSDirectory(segments)) {
    if (!(await OPFSBridge.directoryHasArtifacts(segments))) {
      throw new Error(
        `Model download is incomplete (extracted folder is empty). `
        + 'Tap Retry to finish downloading before using this model.',
      );
    }
    return;
  }

  if (!(await OPFSBridge.exists(localPath))
    || !(await isOpfsArtifactComplete(localPath, expected))) {
    const actual = await OPFSBridge.fileSize(localPath);
    throw new Error(
      `Model download is incomplete`
      + (expected > 0 ? ` (${actual} of ~${expected} bytes)` : '')
      + '. Tap Retry to finish downloading before using this model.',
    );
  }
}

function isIncompleteDownloadError(err: unknown): boolean {
  const message = err instanceof Error ? err.message : String(err);
  return /incomplete|interrupted|not found in browser storage|is empty in browser storage/i.test(
    message,
  );
}

function modelArtifactPaths(modelSnapshot: ModelInfo): string[] {
  if (!modelSnapshot.localPath) return [];
  const files = modelSnapshot.multiFile?.files ?? [];
  if (files.length > 1) {
    return files
      .filter((file) => Boolean(file.filename))
      .map((file) => `${modelSnapshot.localPath}/${file.filename}`);
  }
  return [modelSnapshot.localPath];
}

function releaseModelArtifactsFromMEMFS(
  modelSnapshot: ModelInfo | null,
  adapter: ModelLifecycleAdapter,
): void {
  if (!modelSnapshot?.localPath) return;
  const modules = [lifecycleModuleAsEmscripten(adapter)];
  for (const filePath of modelArtifactPaths(modelSnapshot)) {
    OPFSBridge.removeFromMEMFS(modules, filePath);
  }
}

async function ensureModelArtifactsReadyForLoad(
  modelSnapshot: ModelInfo | null,
  adapter: ModelLifecycleAdapter,
  workerEligible: boolean,
): Promise<void> {
  if (!modelSnapshot?.localPath) return;
  try {
    await assertDownloadedArtifactReady(modelSnapshot);
  } catch (err) {
    // Incomplete OPFS after a mid-download refresh: clear the registry
    // flag so the UI swaps "Use" back to "Retry".
    if (modelSnapshot.id && isIncompleteDownloadError(err)) {
      try {
        ModelRegistry.updateDownloadStatus(modelSnapshot.id, null);
      } catch { /* ignore */ }
    }
    throw SDKException.fromCode(
      -ProtoErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
      err instanceof Error ? err.message : String(err),
      'loadModel',
    );
  }
  if (workerEligible) return;
  const loadModule = lifecycleModuleAsEmscripten(adapter);
  const modules = [loadModule];
  try {
    // Multi-file models (VLM = primary GGUF + mmproj sidecar,
    // embeddings = model.onnx + vocab.txt) store every file inside the
    // model folder; `localPath` is the folder. OPFS `getFileHandle` on
    // a directory throws DOMException, so restoring the path as a
    // single file silently produces zero bytes — the C++ engine then
    // fails with "No such file or directory" (e.g. SmolVLM2 load).
    // Iterate each file under the folder and restore individually.
    for (const filePath of modelArtifactPaths(modelSnapshot)) {
      await OPFSBridge.ensureModelPathReadyForLoad(modules, filePath);
    }
  } catch (err) {
    // Only clear downloaded status if OPFS is actually missing/incomplete.
    // Memory-pressure failures from ensureModelPathReadyForLoad mention
    // "incomplete" even when the persisted artifact is intact.
    if (modelSnapshot.id) {
      let artifactStillComplete = true;
      try {
        await assertDownloadedArtifactReady(modelSnapshot);
      } catch {
        artifactStillComplete = false;
      }
      if (!artifactStillComplete) {
        try {
          ModelRegistry.updateDownloadStatus(modelSnapshot.id, null);
        } catch { /* ignore */ }
      }
    }
    throw SDKException.fromCode(
      -ProtoErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
      err instanceof Error ? err.message : String(err),
      'loadModel',
    );
  }
}

// Web-internal lifecycle namespace. The cross-SDK canonical contract lives on
// `RunAnywhere.{loadModel,unloadModel,currentModel,componentLifecycleSnapshot}`
// (top-level, mirroring Swift's source-of-truth surface). The extras exposed
// below — `supportsNativeLifecycle`, `loadModelAsync`, `unloadModelAsync`,
// `unloadAllModels`, `isLoaded`, `isComponentReady`, `reset` — are Web-only
// helpers required by the OPFS/MEMFS async hydration model and the
// multi-WASM module fan-out (LlamaCPP + ONNX private heaps). They are NOT
// part of the portable cross-SDK surface; iOS/Android/Flutter/RN do not
// expose them. Keep them internal to the Web package so app authors who
// follow Swift as the reference do not accidentally bind to them.
export const WebModelLifecycle = {
  supportsNativeLifecycle(): boolean {
    return ModelLifecycleAdapter.tryDefault()?.supportsProtoLifecycle() ?? false;
  },

  /**
   * Synchronous load. If a previous-owner unload is still running on the
   * target module, this throws `MODEL_LOAD_FAILED` instead of waiting; retry
   * after the unload settles, or use `loadModelAsync`, which waits for it.
   */
  loadModel(request: ModelLoadRequest): ModelLoadResult | null {
    const snapshot = request.modelId ? safeGetModelSnapshot(request.modelId) : null;
    const { adapter } = selectModelLoadRoute(request, snapshot);
    // The sync path cannot wait, so it must not load onto a module whose
    // previous-owner unload is still suspended (JSPI); callers use loadModelAsync.
    if (pendingReleaseFor({ module: lifecycleModuleAsEmscripten(adapter) })) {
      throw SDKException.fromCode(
        -ProtoErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
        'a previous model unload is still running on this module; use loadModelAsync',
        'loadModel',
      );
    }
    const result = adapter.load(request);
    if (result && !result.error) {
      void releasePreviousModelOwner(
        request.modelId,
        undefined,
        lifecycleModuleAsEmscripten(adapter),
      );
      recordModelLifecycle(request.modelId, lifecycleModuleAsEmscripten(adapter), true);
    }
    return result;
  },

  async loadModelAsync(request: ModelLoadRequest): Promise<ModelLoadResult | null> {
    // Await any in-flight acceleration switch before route resolution so a
    // load racing `runtime.setAcceleration()` observes the new adapter instead
    // of a torn-down WASM module and `backendNotAvailable`.
    await awaitInFlightAccelerationSwitch();

    let modelSnapshot = request.modelId ? safeGetModelSnapshot(request.modelId) : null;
    if (modelSnapshot && !modelSnapshot.localPath) {
      const resolvedPath = await resolveLocalPathFromOpfs(modelSnapshot);
      if (resolvedPath) {
        modelSnapshot = {
          ...modelSnapshot,
          localPath: resolvedPath,
          registryStatus: ModelRegistryStatus.MODEL_REGISTRY_STATUS_DOWNLOADED,
        };
        ModelRegistry.registerModel(modelSnapshot);
      }
    }
    await prepareModelLoad({ request, model: modelSnapshot });
    if (modelSnapshot) {
      ModelRegistry.registerModel(modelSnapshot);
    }

    // OPFS persistence: model files were persisted to OPFS
    // after download (see RunAnywhere.downloadModel). On a fresh tab the
    // Emscripten MEMFS is empty, so the C++ engine loader's `fopen` /
    // `mmap` against the canonical /opfs/... path would fail. Restore
    // the bytes from OPFS into MEMFS before invoking the backend loader.
    //
    // Multi-WASM caveat: each Emscripten WASM artifact (commons, llamacpp,
    // onnx-sherpa) has its OWN private MEMFS. The C++ engine `fopen`
    // executes inside whichever backend WASM owns the plugin route — NOT
    // necessarily commons. Hydrate ONLY that load-target module: copying a
    // 2.5 GB GGUF into commons + llamacpp + onnx at once OOMs the tab and
    // surfaces as "missing from 3 MEMFS module(s) after OPFS restore".
    //
    // When the BackendWorker owns LLM load/inference, skip main-thread
    // hydration so we do not keep a second copy of the GGUF in UI-thread
    // MEMFS. The worker hydrates its own MEMFS during loadModel RPC.
    // Re-await any acceleration switch that started during the async steps
    // above, so route selection sees the post-switch adapter. Keep the check
    // and the selection free of awaits in between, or a switch can slip in.
    while (hasInFlightAccelerationSwitch()) {
      await awaitInFlightAccelerationSwitch();
    }
    let adapter: ModelLifecycleAdapter | null;
    let workerRoute: BackendWorkerLoadRoute | null;
    {
      const loadRoute = selectModelLoadRoute(request, modelSnapshot);
      adapter = loadRoute.adapter;
      workerRoute = backendWorkerLoadRoute(modelSnapshot, request, loadRoute.framework);
    }
    const workerEligible = Boolean(
      workerRoute && getActiveBackendWorkerHost(workerRoute.backendId),
    );
    await ensureModelArtifactsReadyForLoad(modelSnapshot, adapter, workerEligible);

    try {
      const workerResult = await loadModelViaBackendWorker(
        request,
        modelSnapshot,
        adapter,
        workerRoute,
      );
      if (workerResult) return workerResult;
      if (workerEligible) {
        // The worker host disappeared between eligibility check and dispatch;
        // hydrate the main-thread module before falling back to it.
        await ensureModelArtifactsReadyForLoad(modelSnapshot, adapter, false);
      }

      await awaitPendingRelease({ module: lifecycleModuleAsEmscripten(adapter) });
      const result = await adapter.loadAsync(request);
      if (result && !result.error) {
        void releasePreviousModelOwner(
          request.modelId,
          undefined,
          lifecycleModuleAsEmscripten(adapter),
        );
        recordModelLifecycle(request.modelId, lifecycleModuleAsEmscripten(adapter), true);
      }
      return result;
    } catch (error) {
      if (typeof error === 'object' && error !== null && staleWorkerHostErrors.has(error)) throw error;
      // Capture and clear the original adapter binding so this frame does not
      // retain the failed WASM module once recovery switches modules.
      let failedAdapter: ModelLifecycleAdapter | null = adapter;
      adapter = null;
      const recovered = await recoverModelLoadFailure({
        request,
        model: modelSnapshot,
        error,
      });
      if (!recovered) throw error;
      if (modelSnapshot) {
        ModelRegistry.registerModel(modelSnapshot);
      }
      // Re-await any acceleration switch that may have started during recovery,
      // so the retry route resolves against the post-switch adapter.
      while (hasInFlightAccelerationSwitch()) {
        await awaitInFlightAccelerationSwitch();
      }
      const retryRoute = selectModelLoadRoute(request, modelSnapshot);
      const retryAdapter = retryRoute.adapter;
      if (
        failedAdapter
        && lifecycleModuleAsEmscripten(failedAdapter) !== lifecycleModuleAsEmscripten(retryAdapter)
      ) {
        // Release the failed module's MEMFS model files without touching OPFS
        // before hydrating the replacement module.
        releaseModelArtifactsFromMEMFS(modelSnapshot, failedAdapter);
      }
      failedAdapter = null;
      const retryWorkerRoute = backendWorkerLoadRoute(
        modelSnapshot,
        request,
        retryRoute.framework,
      );
      const retryWorkerEligible = Boolean(
        retryWorkerRoute && getActiveBackendWorkerHost(retryWorkerRoute.backendId),
      );
      await ensureModelArtifactsReadyForLoad(modelSnapshot, retryAdapter, retryWorkerEligible);
      const workerResult = await loadModelViaBackendWorker(
        request,
        modelSnapshot,
        retryAdapter,
        retryWorkerRoute,
      );
      if (workerResult) return workerResult;
      if (retryWorkerEligible) {
        // The worker host disappeared between eligibility check and dispatch;
        // hydrate the main-thread retry module before falling back to it.
        await ensureModelArtifactsReadyForLoad(modelSnapshot, retryAdapter, false);
      }
      await awaitPendingRelease({ module: lifecycleModuleAsEmscripten(retryAdapter) });
      const result = await retryAdapter.loadAsync(request);
      if (result && !result.error) {
        void releasePreviousModelOwner(
          request.modelId,
          undefined,
          lifecycleModuleAsEmscripten(retryAdapter),
        );
        recordModelLifecycle(request.modelId, lifecycleModuleAsEmscripten(retryAdapter), true);
      }
      return result;
    }
  },

  unloadModel(request: ModelUnloadRequest): ModelUnloadResult | null {
    if (request.modelId && isModelOwnedByBackendWorker(request.modelId, 'llamacpp')) {
      clearModelOwnedByBackendWorker(request.modelId, 'llamacpp');
    } else if (request.modelId && isModelOwnedByBackendWorker(request.modelId, 'onnx')) {
      clearModelOwnedByBackendWorker(request.modelId, 'onnx');
    } else if (request.unloadAll) {
      clearModelOwnedByBackendWorker();
      clearModelOwnedByBackendWorker(undefined, 'onnx');
    }
    return unloadAcrossAdapters(request);
  },

  async unloadModelAsync(request: ModelUnloadRequest): Promise<ModelUnloadResult | null> {
    const backendId = request.modelId && isModelOwnedByBackendWorker(request.modelId, 'onnx')
      ? 'onnx'
      : 'llamacpp';
    const host = getActiveBackendWorkerHost(backendId);
    if (
      host
      && (
        (request.modelId && isModelOwnedByBackendWorker(request.modelId, backendId))
        || request.unloadAll
      )
    ) {
      const requestBytes = ModelUnloadRequestCodec.encode(request).finish();
      await host.unloadModel(backendId === 'onnx' ? 'stt' : 'llm', { requestBytes });
      if (request.unloadAll) {
        clearModelOwnedByBackendWorker(undefined, backendId);
      } else {
        clearModelOwnedByBackendWorker(request.modelId, backendId);
      }
    } else {
      // Category-only async unloads (no modelId, unloadAll:false) skip the
      // guard above, so a worker-resident model of that category (e.g. ONNX
      // embeddings) would stay loaded while main-thread adapters report
      // success. Fan the category request out to the owning workers too.
      await unloadCategoryAcrossWorkers(request);
    }
    return unloadAcrossAdaptersAsync(request);
  },

  unloadAllModels(): ModelUnloadResult | null {
    return unloadAcrossAdapters({ modelId: '', unloadAll: true });
  },

  currentModel(
    request: CurrentModelRequest = { includeModelMetadata: false },
  ): CurrentModelResult | null {
    // Models loaded in the BackendWorker are invisible to main-thread
    // g_loaded maps — surface JS ownership first so Use/chat UI stays honest.
    const workerOwned = currentModelFromBackendWorker(request);
    if (workerOwned) return workerOwned;

    if (
      request.framework !== undefined
      && request.framework !== InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN
    ) {
      return requireAdapter(request.framework).currentModel(request);
    }
    // Aggregate across the capability-owning WASM modules: LlamaCPP holds
    // LLM/VLM state in its g_loaded map; ONNX holds STT/TTS/VAD/Embedding
    // state in its own map. The default adapter only sees one — return the
    // first module that reports a non-empty current model. A module that lost
    // every capability slot is left out: requests never reach it, so reporting
    // its model would let callers skip a load the owner still needs.
    const modules = getCapabilityOwnerModules();
    if (modules.length === 0) return requireAdapter().currentModel(request);
    let fallback: CurrentModelResult | null = null;
    for (const mod of modules) {
      const result = ModelLifecycleAdapter.fromModule(
        mod as unknown as Parameters<typeof ModelLifecycleAdapter.fromModule>[0],
      ).currentModel(request);
      if (result?.modelId) return result;
      if (!fallback && result) fallback = result;
    }
    return fallback ?? requireAdapter().currentModel(request);
  },

  isLoaded(request: CurrentModelRequest = { includeModelMetadata: false }): boolean {
    const current = WebModelLifecycle.currentModel(request);
    return Boolean(current?.modelId);
  },

  // Canonical cross-SDK helper (mirrors Swift `modelInfoForCategory`):
  // returns the full `ModelInfo` for the model currently loaded under
  // `category`, or null when nothing is loaded. Forces
  // `includeModelMetadata=true` so callers get the populated proto rather
  // than reconstructing a stand-in.
  modelInfoForCategory(category: ModelCategory): ModelInfo | null {
    const result = WebModelLifecycle.currentModel({ category, includeModelMetadata: true });
    if (!result?.found) return null;
    return result.model ?? null;
  },

  componentLifecycleSnapshot(component: SDKComponent): ComponentLifecycleSnapshot | null {
    // Each WASM module has its own static `g_loaded` map — a model loaded
    // against the LlamaCPP WASM is invisible to ONNX's snapshot and vice
    // versa. Walk every capability-owning module and prefer any READY result over
    // NOT_LOADED so the Voice tab can correctly see LLM (loaded in
    // LlamaCPP) + STT/TTS (loaded in ONNX) simultaneously. Like
    // `currentModel`, a module that lost every capability slot is left out.
    const modules = getCapabilityOwnerModules();
    if (modules.length === 0) return requireAdapter().componentSnapshot(component);
    let best: ComponentLifecycleSnapshot | null = null;
    for (const mod of modules) {
      const snap = ModelLifecycleAdapter.fromModule(
        mod as unknown as Parameters<typeof ModelLifecycleAdapter.fromModule>[0],
      ).componentSnapshot(component);
      if (!snap) continue;
      if (snap.state === ComponentLifecycleState.COMPONENT_LIFECYCLE_STATE_READY) return snap;
      if (!best) best = snap;
    }
    return best;
  },

  isComponentReady(component: SDKComponent): boolean {
    return WebModelLifecycle.componentLifecycleSnapshot(component)?.state ===
      ComponentLifecycleState.COMPONENT_LIFECYCLE_STATE_READY;
  },

  reset(): boolean {
    const registered = registeredLifecycleAdapters();
    const adapters = registered.length > 0 ? registered : [requireAdapter()];
    // Catch per module and do not use Array.every directly: either could
    // short-circuit and leave a later backend's private lifecycle map uncleared.
    const results = adapters.map((adapter) => {
      try {
        return adapter.reset();
      } catch {
        return false;
      }
    });
    return results.every((result) => result);
  },
};

function safeGetModelSnapshot(modelId: string): ModelInfo | null {
  try {
    return ModelRegistry.getModel(modelId);
  } catch {
    return null;
  }
}

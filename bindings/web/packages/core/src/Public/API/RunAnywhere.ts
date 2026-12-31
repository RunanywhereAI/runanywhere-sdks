/**
 * The RunAnywhere Web SDK public API.
 *
 * One namespace per capability, one verb per action, and one `initialize` call.
 * Everything under `Public/Extensions` and `Public/SDKCore.ts` is internal.
 */

import { EventCategory } from '@runanywhere/proto-ts/component_types';
import { environmentDefaults } from '@runanywhere/proto-ts/defaults/pool';
import { SDKEnvironment, ModelCategory } from '@runanywhere/proto-ts/model_types';
import { EventBus } from '../../Foundation/EventBus.js';
import {
  Runtime,
  type ModalityRuntimeId,
  type RuntimeAccelerationMode,
} from '../../Foundation/RuntimeConfig.js';
import { SDKCore } from '../SDKCore.js';
import { solutions } from '../Extensions/RunAnywhere+Solutions.js';
import { CUA } from '../Extensions/RunAnywhere+CUA.js';
import { setHfToken } from '../Extensions/RunAnywhere+HuggingFace.js';
import { AudioInput, ImageInput, RagDocument } from './Inputs.js';
import type { SdkEvent } from './Events.js';
import type { Backend } from './Options.js';
import type { SDKCapabilities, UnavailableCapability } from './Results.js';
import { llm } from './Namespaces/llm.js';
import { vlm } from './Namespaces/vlm.js';
import { stt } from './Namespaces/stt.js';
import { tts } from './Namespaces/tts.js';
import { vad } from './Namespaces/vad.js';
import { embeddings } from './Namespaces/embeddings.js';
import { rerank } from './Namespaces/rerank.js';
import { images } from './Namespaces/images.js';
import { diarization } from './Namespaces/diarization.js';
import { segmentation } from './Namespaces/segmentation.js';
import { voice } from './Namespaces/voice.js';
import { rag } from './Namespaces/rag.js';
import { models } from './Namespaces/models.js';
import { lora } from './Namespaces/lora.js';

/** Which control plane the SDK talks to. */
export type Environment = 'production' | 'development';

/** Arguments of the single [RunAnywhere.initialize] call. */
export interface InitializeOptions {
  /** Unset, together with `baseUrl`, means keyless development. */
  apiKey?: string;
  /** Unset uses the default backend for the environment. */
  baseUrl?: string;
  /** Defaults to `production` when an API key or a base URL is given. */
  environment?: Environment;
  /** Reverse-DNS identifier reported with telemetry. */
  appIdentifier?: string;
  appName?: string;
  appVersion?: string;
}

const ENVIRONMENTS: Record<Environment, SDKEnvironment> = {
  production: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
  development: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
};

/**
 * Fill in what the caller left out. Without a key or a URL there is nothing to
 * authenticate against, so the call means keyless development whatever
 * `environment` says; the core then uses the backend URL baked into the WASM.
 */
export function resolveConnection(options: InitializeOptions): {
  apiKey: string;
  baseURL: string;
  environment: SDKEnvironment;
} {
  const apiKey = options.apiKey?.trim() ?? '';
  const baseURL = options.baseUrl?.trim() ?? '';
  const environment = apiKey || baseURL ? options.environment ?? 'production' : 'development';
  return {
    apiKey,
    baseURL: baseURL || (environment === 'production' ? environmentDefaults.productionBaseUrl : ''),
    environment: ENVIRONMENTS[environment],
  };
}

/** Translate an internal event-bus envelope into the public breadcrumb grammar. */
function toSdkEvent(type: string, data: unknown): SdkEvent | null {
  const payload = (data ?? {}) as Record<string, unknown>;
  switch (type) {
    case 'sdk.initialized':
      return { type: 'ready' };
    case 'model.loaded':
      return {
        type: 'modelLoaded',
        id: String(payload.modelId ?? payload.id ?? ''),
        category: Number(payload.category ?? ModelCategory.MODEL_CATEGORY_UNSPECIFIED),
      };
    case 'model.unloaded':
      return { type: 'modelUnloaded', id: String(payload.modelId ?? payload.id ?? '') };
    case 'sdk.initializationFailed':
      return {
        type: 'error',
        message: String(payload.error ?? payload.message ?? 'Unknown SDK error'),
        recoverable: false,
        source: 'sdk',
      };
    case 'model.loadFailed':
      return {
        type: 'error',
        message: String(payload.error ?? payload.message ?? 'Unknown SDK error'),
        recoverable: true,
        source: 'model',
      };
    default:
      return null;
  }
}

/** Modality ids not part of the v4 public API surface on any platform. */
const EXPLICITLY_ABSENT_CAPABILITIES: UnavailableCapability[] = [
  { name: 'agents', reason: 'RunAnywhere.agents is not part of the v4 public API surface.' },
  { name: 'wakeword', reason: 'RunAnywhere.wakeword is not part of the v4 public API surface.' },
  {
    name: 'realtime',
    reason: 'RunAnywhere.realtime is not part of the v4 public API surface (no WebRTC/SIP/S2S transport namespace).',
  },
];

/** Backend id used by the Web SDK's per-modality runtime snapshot. */
function toBackend(backend: 'llamacpp' | 'onnx' | null): Backend | null {
  if (backend === 'llamacpp') return 'llamaCpp';
  if (backend === 'onnx') return 'onnx';
  return null;
}

/**
 * Honest snapshot of what this Web build can actually reach, generated from
 * `Runtime.modalities` (a live probe of registered backends) rather than
 * from which namespaces merely exist in this module.
 */
function capabilitiesSnapshot(): SDKCapabilities {
  const modalities = Runtime.modalities;
  const entries = Object.entries(modalities) as [ModalityRuntimeId, typeof modalities[ModalityRuntimeId]][];

  const availableModalities = entries
    .filter(([, entry]) => entry.status !== 'unavailable')
    .map(([id]) => id);

  const unavailable: UnavailableCapability[] = [
    ...entries
      .filter(([, entry]) => entry.status === 'unavailable')
      .map(([id, entry]) => ({
        name: id,
        reason: entry.note ?? `${entry.label} has no browser engine registered on this build.`,
      })),
    ...EXPLICITLY_ABSENT_CAPABILITIES,
  ];

  const backends = Array.from(new Set(
    entries
      .filter(([, entry]) => entry.status !== 'unavailable')
      .map(([, entry]) => toBackend(entry.backend))
      .filter((backend): backend is Backend => backend !== null),
  ));

  const streamable = (id: ModalityRuntimeId): boolean => modalities[id]?.status !== 'unavailable';

  return {
    modalities: availableModalities,
    backends,
    // Only formats the Web SDK can actually round-trip: raw PCM for live
    // streams, plus WAV via the browser's own container decoder.
    audioFormats: ['pcmS16Le', 'pcmF32Le', 'wav'],
    streaming: {
      llm: streamable('llm'),
      vlm: streamable('vlm'),
      stt: streamable('stt'),
      tts: streamable('tts'),
      vad: streamable('vad'),
      rag: streamable('rag'),
      images: streamable('diffusion'),
    },
    tools: {
      registry: true,
      // The tool loop runs one call at a time; no parallel dispatch yet.
      parallel: false,
      cancellation: true,
    },
    rag: {
      // The Web RAG index is a process-wide singleton (see Namespaces/rag.ts).
      multiSession: false,
      persistent: true,
    },
    unavailable,
  };
}

/** Lifecycle, download, and error breadcrumbs of the whole SDK. */
function sdkEvents(): AsyncIterable<SdkEvent> {
  return {
    [Symbol.asyncIterator](): AsyncIterator<SdkEvent> {
      const pending: SdkEvent[] = [];
      let waiter: ((result: IteratorResult<SdkEvent>) => void) | null = null;
      const unsubscribe = EventBus.shared.onAny((envelope) => {
        const event = toSdkEvent(envelope.type, envelope.data);
        if (!event) return;
        if (waiter) {
          const resolve = waiter;
          waiter = null;
          resolve({ value: event, done: false });
          return;
        }
        pending.push(event);
      });
      return {
        next(): Promise<IteratorResult<SdkEvent>> {
          const next = pending.shift();
          if (next) return Promise.resolve({ value: next, done: false });
          return new Promise((resolve) => { waiter = resolve; });
        },
        return(): Promise<IteratorResult<SdkEvent>> {
          unsubscribe();
          waiter?.({ value: undefined, done: true });
          waiter = null;
          return Promise.resolve({ value: undefined, done: true });
        },
      };
    },
  };
}

/**
 * Browser-only persistent-storage control. Not part of the cross-SDK spec: the
 * browser is the only platform where the host must ask the user for a
 * persistent directory before large models can be kept across reloads.
 */
const storage = {
  /** Whether the File System Access API can grant a real directory. */
  get isSupported(): boolean {
    return SDKCore.storage.isLocalStorageSupported;
  },
  /** Whether a granted directory is currently writable. */
  get isReady(): boolean {
    return SDKCore.storage.isLocalStorageReady;
  },
  /** Name of the granted directory, or `null` when running on OPFS. */
  get directoryName(): string | null {
    return SDKCore.storage.localStorageDirectoryName;
  },
  /** Which persistence layer downloads land in right now. */
  get backend(): 'fsAccess' | 'opfs' | 'memory' {
    return SDKCore.storage.backend;
  },
  /** Ask the user to grant a directory. Requires a user gesture. */
  chooseDirectory(): Promise<boolean> {
    return SDKCore.storage.chooseLocalStorageDirectory();
  },
  /** Re-acquire a previously granted directory after a reload. */
  restore(): Promise<boolean> {
    return SDKCore.storage.restoreLocalStorage();
  },
  /** Re-prompt for a stored directory whose permission lapsed. */
  requestAccess(): Promise<boolean> {
    return SDKCore.storage.requestLocalStorageAccess();
  },
  /** Reconcile the catalog against the bytes actually on disk. */
  refresh(): Promise<number> {
    return SDKCore.hydrateModelRegistry();
  },
  /** Clear the SDK's scratch directories. */
  async clearCaches(): Promise<void> {
    await SDKCore.clearCache();
    await SDKCore.cleanTempFiles();
  },
};

/**
 * Browser-only acceleration control. Not part of the cross-SDK spec: on Web the
 * execution mode selects an entirely different WASM artifact, so it is a
 * runtime switch rather than a per-load flag. When a llama.cpp BackendWorker
 * owns the model it keeps its current device and the request only changes the
 * preference; direct main-thread sessions can still switch the module.
 */
const runtime = {
  /** Acceleration the SDK will prefer for the next model load. */
  get preferred(): RuntimeAccelerationMode {
    return Runtime.preferred;
  },
  /** Acceleration actually in use, or `null` before a backend registers. */
  get active(): 'cpu' | 'webgpu' | null {
    return Runtime.active;
  },
  /** Where inference runs, and why it was downgraded when it was. */
  get execution(): { context: 'main' | 'worker'; degradedReason: string | null } {
    return { context: Runtime.executionContext, degradedReason: Runtime.degradedReason };
  },
  /** Acceleration and threading of the speech backends. */
  get speech(): ReturnType<() => typeof Runtime.speech> {
    return Runtime.speech;
  },
  /** Per-modality backend, status, and acceleration. */
  get modalities(): typeof Runtime.modalities {
    return Runtime.modalities;
  },
  /**
   * Switch acceleration. A direct main-thread session reloads the affected
   * WASM artifact; a model-owning llama.cpp BackendWorker keeps its device and
   * only records the preference for subsequent startup.
   */
  async setAcceleration(mode: RuntimeAccelerationMode): Promise<void> {
    if (mode === 'auto') {
      Runtime.preferred = 'auto';
      return;
    }
    await Runtime.setAcceleration(mode);
  },
};

/** The RunAnywhere on-device AI SDK. */
export const RunAnywhere = {
  /**
   * Bring the SDK up: platform adapters, native load, auth, device
   * registration, model catalog, and telemetry.
   *
   * Network work continues in the background and retries; the call returns as
   * soon as local inference is usable. There is no second phase.
   *
   * @throws SDKException when the browser lacks a required capability or the
   *   commons WASM cannot load.
   */
  async initialize(options: InitializeOptions = {}): Promise<void> {
    await SDKCore.initialize({
      ...resolveConnection(options),
      appIdentifier: options.appIdentifier,
      appName: options.appName,
      appVersion: options.appVersion,
    });
  },

  /** Tear everything down: unload models, close sessions, clear state. */
  reset(): Promise<void> {
    return SDKCore.reset();
  },

  /** Whether local inference is usable. */
  get isReady(): boolean {
    return SDKCore.isInitialized;
  },

  /** SDK version. */
  get version(): string {
    return SDKCore.version;
  },

  /** Stable per-browser device identifier. */
  get deviceId(): string {
    return SDKCore.deviceId;
  },

  /**
   * Installed, packaged, and executable surface of this build. Generated
   * from live backend/runtime probes, never from namespace presence alone
   * — an unavailable modality is reported honestly in `unavailable` instead
   * of failing with a generic error the first time it is used.
   */
  capabilities(): Promise<SDKCapabilities> {
    return Promise.resolve(capabilitiesSnapshot());
  },

  /** Lifecycle, download, and error breadcrumbs. */
  get events(): AsyncIterable<SdkEvent> {
    return sdkEvents();
  },

  llm,
  vlm,
  stt,
  tts,
  vad,
  embeddings,
  rerank,
  images,
  diarization,
  segmentation,
  voice,
  rag,
  models,
  lora,

  /** Audio payload constructors. */
  AudioInput,
  /** Image payload constructors. */
  ImageInput,
  /** RAG document constructors. */
  RagDocument,

  storage,
  runtime,

  /**
   * Prebuilt multi-step pipelines. Not part of the cross-SDK v3 spec; retained
   * because the Web SDK ships the Solutions catalog.
   */
  solutions,

  /**
   * Computer-use-agent scaffold. Stateless and model-agnostic: pair with
   * `vlm.describe`/`processImage` for inference; the app owns screenshot
   * capture, executing the returned action, and the agent loop. Mirrors
   * Swift's `RunAnywhere.CUA`.
   */
  CUA,

  /** Set the Hugging Face token used for gated downloads, or clear it with `null`. */
  setHuggingFaceToken: setHfToken,
};

export { EventCategory };

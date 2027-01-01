/**
 * Main-thread host for the backend worker RPC protocol.
 *
 * @internal
 */

import type {
  BackendWorkerBackendId,
  BackendWorkerDiagnostics,
  BackendWorkerHealthResponse,
  BackendWorkerInferenceKind,
  BackendWorkerModality,
  BackendWorkerRequest,
  BackendWorkerResponse,
  BackendWorkerTelemetryBatchResponse,
} from './BackendWorkerProtocol.js';
import {
  clearModelOwnedByBackendWorker,
  markLlamaBackendWorkerDead,
  markOnnxBackendWorkerDead,
} from './BackendWorkerModelOwnership.js';
import { SDKLogger, toRacLogLevel } from '../Foundation/SDKLogger.js';
import { setActiveAccelerationMode, setRuntimeDegradedReason } from '../Foundation/RuntimeConfig.js';

function isWasmAbortMessage(message: string): boolean {
  return /Aborted\s*\(|RuntimeError:\s*Aborted/i.test(message);
}
import {
  getBackendTelemetryRelay,
  getBackendWorkerHost,
  getRegisteredBackendWorkerDiagnostics,
  setBackendWorkerHost,
  type BackendTelemetryRelay,
} from './BackendWorkerHostRegistry.js';
import { workerDefaults } from '@runanywhere/proto-ts/defaults/pool';

export interface BackendWorkerLike {
  onmessage: ((event: MessageEvent<BackendWorkerResponse>) => void) | null;
  onerror: ((event: ErrorEvent) => void) | null;
  postMessage(message: BackendWorkerRequest, transfer?: Transferable[]): void;
  terminate(): void;
}

export type BackendWorkerFactory = () => BackendWorkerLike;

export interface BackendWorkerHostOptions {
  initTimeoutMs?: number;
  /** Defaults to `llamacpp` for backward-compatible single-host callers. */
  backendId?: BackendWorkerBackendId;
}

export class BackendWorkerError extends Error {
  constructor(message: string) {
    super(message);
    this.name = 'BackendWorkerError';
  }
}

export class BackendWorkerCrashedError extends BackendWorkerError {
  constructor(message = 'Backend worker terminated unexpectedly') {
    super(message);
    this.name = 'BackendWorkerCrashedError';
  }
}

interface UnaryPending {
  kind: 'unary';
  resolve(value: unknown): void;
  reject(reason: unknown): void;
}

interface StreamPending {
  kind: 'stream';
  events: unknown[];
  waiters: Array<{
    resolve(value: IteratorResult<unknown>): void;
    reject(reason: unknown): void;
  }>;
  finished: boolean;
  /**
   * Set by whichever path failed the stream. Rejecting the parked waiters is
   * not enough on its own: a worker that dies while the consumer is running its
   * loop body has no waiter to reject, and `next()` would otherwise read
   * `finished` as a clean end of stream.
   */
  // Boxed so a rejection reason of `undefined` is still a failure. A bare
  // `failure?: unknown` cannot tell "rejected with undefined" apart from
  // "never failed", and the undefined case then ends the stream cleanly.
  failure: { reason: unknown } | null;
}

type PendingRequest = UnaryPending | StreamPending;

const defaultInitTimeoutMs = workerDefaults.handshakeTimeoutMs;
/**
 * Diagnostics round trip, not an inference call: a wedged worker must not hold
 * a model load open while the caller waits for a device report.
 */
const defaultHealthTimeoutMs = 2000;
const signInCheckMs = 2000;
/** The worker's core keeps track of at least this many open batches. */
const maxWaitingTelemetryBatches = 64;

/** Current worker-runtime state for `RunAnywhere.runtime` diagnostics. */
export function getBackendWorkerRuntimeDiagnostics(): BackendWorkerDiagnostics {
  return getRegisteredBackendWorkerDiagnostics();
}

/**
 * Active model-owning backend worker host.
 * Defaults to the llamacpp host; pass `onnx` for speech/embeddings.
 */
export function getActiveBackendWorkerHost(
  backendId: BackendWorkerBackendId = 'llamacpp',
): BackendWorkerHost | null {
  return getBackendWorkerHost(backendId);
}

/**
 * Lazily creates a backend Worker and routes unary and stream RPC calls.
 * A worker crash rejects active calls and resets the host to main-thread
 * diagnostics; a later call can start a fresh Worker from the same factory.
 */
export class BackendWorkerHost {
  private worker: BackendWorkerLike | null = null;
  private ready: Promise<void> | null = null;
  private initResolve: (() => void) | null = null;
  private initReject: ((reason: unknown) => void) | null = null;
  private requestCounter = 0;
  private readonly pending = new Map<string, PendingRequest>();
  private readonly activeStreamIds = new Set<string>();
  private waitingTelemetryBatches = 0;
  /** The run of the SDK the worker's telemetry belongs to: its request id and relay. Null without a worker. */
  private telemetryRun: { id: string; relay: BackendTelemetryRelay } | null = null;
  private executionContext: 'main' | 'worker' = 'main';
  /** Last successful/requested init payload — reused after crash recovery. */
  private lastInitPayload: unknown = undefined;

  private readonly backendId: BackendWorkerBackendId;

  constructor(
    private readonly factory: BackendWorkerFactory,
    private readonly options: BackendWorkerHostOptions = {},
  ) {
    this.backendId = options.backendId ?? 'llamacpp';
    setBackendWorkerHost(this.backendId, this);
  }

  get diagnostics(): BackendWorkerDiagnostics {
    return {
      executionContext: this.executionContext,
      queueDepth: this.pending.size,
    };
  }

  async init(payload?: unknown, transfer?: Transferable[]): Promise<void> {
    if (payload !== undefined) this.lastInitPayload = payload;
    if (this.ready) return this.ready;
    const initPayload = payload ?? this.lastInitPayload;
    const requestId = this.nextRequestId('init');
    this.ready = new Promise<void>((resolve, reject) => {
      const timeout = setTimeout(() => {
        this.initReject = null;
        this.initResolve = null;
        this.ready = null;
        this.worker?.terminate();
        this.worker = null;
        reject(new BackendWorkerError(
          `Backend worker init handshake timed out after ${this.options.initTimeoutMs ?? defaultInitTimeoutMs}ms`,
        ));
      }, this.options.initTimeoutMs ?? defaultInitTimeoutMs);

      this.initResolve = () => {
        clearTimeout(timeout);
        this.initResolve = null;
        this.initReject = null;
        this.executionContext = 'worker';
        resolve();
        this.configureTelemetry();
      };
      this.initReject = (error: unknown) => {
        clearTimeout(timeout);
        this.initResolve = null;
        this.initReject = null;
        this.ready = null;
        this.executionContext = 'main';
        this.worker?.terminate();
        this.worker = null;
        reject(error);
      };

      try {
        const worker = this.factory();
        this.worker = worker;
        worker.onmessage = (event) => this.handleResponse(event.data);
        worker.onerror = (event) => this.handleCrash(
          new BackendWorkerCrashedError(`Backend worker error: ${event.message || '<unknown>'}`),
        );
        worker.postMessage({
          type: 'init', requestId, payload: initPayload, logLevel: toRacLogLevel(SDKLogger.level),
        }, transfer);
      } catch (error) {
        this.initReject?.(error);
      }
    });
    return this.ready;
  }

  setLogLevel(logLevel: number): void {
    if (!this.worker) return;
    try {
      this.post({ type: 'setLogLevel', requestId: this.nextRequestId('logLevel'), logLevel });
    } catch (error) {
      this.handleCrash(error);
    }
  }

  /** Pass the current telemetry relay on. A worker still starting gets it once ready. */
  configureTelemetry(): void {
    if (this.executionContext !== 'worker') return;
    const relay = getBackendTelemetryRelay();
    const requestId = this.nextRequestId('telemetry');
    this.telemetryRun = relay && { id: requestId, relay };
    this.post({ type: 'configureTelemetry', requestId, identity: relay?.identity ?? null });
  }

  async loadModel(
    modality: BackendWorkerModality,
    payload: unknown,
    transfer?: Transferable[],
  ): Promise<unknown> {
    return this.request('loadModel', { modality, payload }, transfer);
  }

  async unloadModel(
    modality: BackendWorkerModality,
    payload?: unknown,
    transfer?: Transferable[],
  ): Promise<unknown> {
    return this.request('unloadModel', { modality, payload }, transfer);
  }

  async infer(
    kind: BackendWorkerInferenceKind,
    payload: unknown,
    transfer?: Transferable[],
  ): Promise<unknown> {
    return this.request('infer', { kind, payload }, transfer);
  }

  stream(
    kind: BackendWorkerInferenceKind,
    payload: unknown,
    transfer?: Transferable[],
  ): AsyncIterable<unknown> {
    const requestId = this.nextRequestId('stream');
    let started = false;
    const state: StreamPending = {
      kind: 'stream',
      events: [],
      waiters: [],
      finished: false,
      failure: null,
    };

    const finish = (): void => {
      if (state.finished) return;
      state.finished = true;
      this.pending.delete(requestId);
      this.activeStreamIds.delete(requestId);
      while (state.waiters.length) {
        state.waiters.shift()!.resolve({ value: undefined, done: true });
      }
    };
    const fail = (error: unknown): void => {
      if (state.finished) return;
      state.finished = true;
      if (state.waiters.length === 0) state.failure = { reason: error };
      this.pending.delete(requestId);
      this.activeStreamIds.delete(requestId);
      while (state.waiters.length) state.waiters.shift()!.reject(error);
    };
    const start = (): void => {
      if (started) return;
      started = true;
      this.pending.set(requestId, state);
      this.activeStreamIds.add(requestId);
      void this.init()
        .then(() => this.post({ type: 'stream', requestId, kind, payload }, transfer))
        .catch(fail);
    };

    return {
      [Symbol.asyncIterator]: (): AsyncIterator<unknown> => ({
        next: (): Promise<IteratorResult<unknown>> => {
          start();
          if (state.events.length) {
            return Promise.resolve({ value: state.events.shift(), done: false });
          }
          if (state.failure) {
            const { reason } = state.failure;
            state.failure = null;
            return Promise.reject(reason);
          }
          if (state.finished) return Promise.resolve({ value: undefined, done: true });
          return new Promise((resolve, reject) => state.waiters.push({ resolve, reject }));
        },
        return: (): Promise<IteratorResult<unknown>> => {
          if (started && !state.finished) this.cancel(requestId);
          // An explicit cancel outranks an error the consumer never asked
          // about, matching the other two iterators.
          state.failure = null;
          finish();
          return Promise.resolve({ value: undefined, done: true });
        },
      }),
    };
  }

  cancel(targetRequestId: string): void {
    if (!this.worker) return;
    this.post({
      type: 'cancel',
      requestId: this.nextRequestId('cancel'),
      targetRequestId,
    });
  }

  /** Cancel every in-flight stream RPC (used by modality cancel APIs). */
  cancelActiveStreams(): void {
    for (const requestId of [...this.activeStreamIds]) {
      this.cancel(requestId);
    }
  }

  /**
   * Ask the worker for its health/device report. The deadline covers both
   * initialization and the response. A timeout lets shared initialization
   * continue for callers that are loading a model.
   */
  async health(timeoutMs: number = defaultHealthTimeoutMs): Promise<BackendWorkerHealthResponse> {
    return this.request('health', {}, undefined, timeoutMs) as Promise<BackendWorkerHealthResponse>;
  }

  async teardown(): Promise<void> {
    try {
      await this.request('teardown', {});
    } finally {
      this.dispose();
    }
  }

  dispose(): void {
    const error = new BackendWorkerError('Backend worker host disposed');
    this.rejectAll(error);
    this.initReject?.(error);
    this.initReject = null;
    this.initResolve = null;
    this.worker?.terminate();
    this.worker = null;
    this.ready = null;
    this.executionContext = 'main';
    this.telemetryRun = null;
    // Terminating the worker destroys its WASM heap, so every model this host
    // owned is gone — for ONNX exactly as much as for llamacpp. Clearing only
    // llamacpp left `currentModel()` answering "Silero is loaded" from stale
    // JS bookkeeping after ONNX.unregister()/re-register (Settings
    // reinitialization, a failed handshake retry). `ensureModelForCategory`
    // believed it and skipped the load, so the next VAD verb reached a fresh,
    // empty heap and came back NOT_INITIALIZED (rc=-100) with the model
    // sitting on disk.
    clearModelOwnedByBackendWorker(undefined, this.backendId);
    if (getBackendWorkerHost(this.backendId) === this) {
      setBackendWorkerHost(this.backendId, null);
    }
  }

  private request(
    type: 'loadModel' | 'unloadModel' | 'infer' | 'health' | 'teardown',
    fields: Record<string, unknown>,
    transfer?: Transferable[],
    timeoutMs?: number,
  ): Promise<unknown> {
    const requestId = this.nextRequestId(type);
    return new Promise<unknown>((resolve, reject) => {
      let timer: ReturnType<typeof setTimeout> | undefined;
      const pending: UnaryPending = {
        kind: 'unary',
        resolve: (value) => {
          if (timer !== undefined) clearTimeout(timer);
          resolve(value);
        },
        reject: (reason) => {
          if (timer !== undefined) clearTimeout(timer);
          reject(reason);
        },
      };
      this.pending.set(requestId, pending);
      if (timeoutMs !== undefined) {
        timer = setTimeout(() => {
          if (!this.pending.has(requestId)) return;
          this.failRequest(
            requestId,
            new BackendWorkerError(`${type} request timed out after ${timeoutMs}ms`),
          );
        }, timeoutMs);
      }
      void this.init()
        .then(() => {
          if (this.pending.has(requestId)) {
            this.post({ type, requestId, ...fields } as BackendWorkerRequest, transfer);
          }
        })
        .catch((error: unknown) => this.failRequest(requestId, error));
    });
  }

  private post(request: BackendWorkerRequest, transfer?: Transferable[]): void {
    if (!this.worker) throw new BackendWorkerCrashedError();
    this.worker.postMessage(request, transfer);
  }

  /**
   * Waits for the sign-in. Only the main thread knows about it: the worker's core
   * would count a batch sent before as failed, and give up after three times.
   * A batch belongs to the run it came from: the next one can have another account.
   */
  private async readyTelemetryRelay(configurationId: string): Promise<BackendTelemetryRelay> {
    const run = this.telemetryRun;
    if (run?.id !== configurationId || getBackendTelemetryRelay() !== run.relay) {
      throw new Error('telemetry is off');
    }
    const { relay } = run;
    if (relay.isReady()) return relay;
    if (this.waitingTelemetryBatches >= maxWaitingTelemetryBatches) {
      throw new Error('not signed in yet');
    }
    this.waitingTelemetryBatches += 1;
    try {
      while (!relay.isReady()) {
        await new Promise((resolve) => setTimeout(resolve, signInCheckMs));
        if (this.telemetryRun !== run || getBackendTelemetryRelay() !== relay) {
          throw new Error('telemetry is off');
        }
      }
      return relay;
    } finally {
      this.waitingTelemetryBatches -= 1;
    }
  }

  private async deliverTelemetry(
    { requestId, configurationId, batch }: BackendWorkerTelemetryBatchResponse,
  ): Promise<void> {
    const worker = this.worker;
    let error: string | undefined;
    try {
      const relay = await this.readyTelemetryRelay(configurationId);
      await relay.deliver(batch);
    } catch (reason) {
      error = reason instanceof Error ? reason.message : String(reason);
    }
    // A replaced worker never sent this batch.
    if (worker && worker === this.worker) {
      worker.postMessage({ type: 'telemetryResult', requestId, error });
    }
  }

  private handleResponse(response: BackendWorkerResponse): void {
    if (response.type === 'telemetryBatch') {
      void this.deliverTelemetry(response);
      return;
    }
    if (response.type === 'ready') {
      this.initResolve?.();
      return;
    }
    if (response.type === 'error') {
      const error = new BackendWorkerError(response.message);
      if (isWasmAbortMessage(response.message)) {
        this.handleCrash(error);
      } else if (response.requestId) {
        this.failRequest(response.requestId, error);
      } else {
        this.handleCrash(error);
      }
      return;
    }

    const pending = this.pending.get(response.requestId);
    if (!pending) return;
    if (pending.kind === 'unary') {
      if (response.type === 'result' || response.type === 'complete' || response.type === 'health') {
        this.pending.delete(response.requestId);
        pending.resolve(response.type === 'health' ? response : response.result);
      }
      return;
    }

    if (response.type === 'streamEvent' && !pending.finished) {
      if (pending.waiters.length) {
        pending.waiters.shift()!.resolve({ value: response.payload, done: false });
      } else {
        pending.events.push(response.payload);
      }
    } else if (response.type === 'complete') {
      pending.finished = true;
      this.pending.delete(response.requestId);
      this.activeStreamIds.delete(response.requestId);
      while (pending.waiters.length) pending.waiters.shift()!.resolve({ value: undefined, done: true });
    }
  }

  private failRequest(requestId: string, error: unknown): void {
    const pending = this.pending.get(requestId);
    if (!pending) return;
    this.pending.delete(requestId);
    this.activeStreamIds.delete(requestId);
    if (pending.kind === 'unary') {
      pending.reject(error);
      return;
    }
    pending.finished = true;
    if (pending.waiters.length === 0) pending.failure = { reason: error };
    while (pending.waiters.length) pending.waiters.shift()!.reject(error);
  }

  private handleCrash(error: unknown): void {
    // Flip the diagnostic flag off "worker", but do not treat main-thread
    // inference as a successful recovery — worker-owned models are gone.
    const message = error instanceof Error ? error.message : String(error);
    this.executionContext = 'main';
    this.telemetryRun = null;
    this.ready = null;
    this.worker?.terminate();
    this.worker = null;
    // WebGPU worker generate has been observed to Abort() after a successful
    // load. Prefer CPU on the next init so a model reload can recover chat.
    if (this.backendId === 'llamacpp' && isWasmAbortMessage(message)) {
      this.lastInitPayload = { acceleration: 'cpu' };
    }
    if (this.backendId === 'llamacpp') {
      markLlamaBackendWorkerDead(message);
      // The worker that reported the device is gone, so the published LLM
      // mode no longer describes a live runtime. Clear it instead of letting
      // `LlamaCPP.accelerationMode` keep claiming the pre-crash device.
      setActiveAccelerationMode(null);
    } else if (this.backendId === 'onnx') {
      markOnnxBackendWorkerDead(message);
    }
    setRuntimeDegradedReason(
      `BackendWorker (${this.backendId}) crashed; reload the model. `
      + `Inference is not silently moved to the main thread. (${message})`,
    );
    this.initReject?.(error);
    this.initReject = null;
    this.initResolve = null;
    this.rejectAll(error);
  }

  private rejectAll(error: unknown): void {
    for (const requestId of [...this.pending.keys()]) this.failRequest(requestId, error);
  }

  private nextRequestId(prefix: string): string {
    this.requestCounter += 1;
    return `${prefix}-${this.requestCounter}`;
  }
}

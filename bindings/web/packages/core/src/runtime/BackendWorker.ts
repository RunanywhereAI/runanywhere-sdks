/**
 * Worker-side dispatcher for the backend-neutral inference RPC protocol.
 *
 * @internal
 */

import {
  TelemetryAdapter,
  type TelemetryDelivery,
  type TelemetryIdentity,
  type TelemetryModule,
} from '../Adapters/TelemetryAdapter.js';
import type {
  BackendWorkerInferenceKind,
  BackendWorkerLoadModelRequest,
  BackendWorkerModality,
  BackendWorkerRequest,
  BackendWorkerResponse,
  BackendWorkerStreamInferenceRequest,
  BackendWorkerUnloadModelRequest,
} from './BackendWorkerProtocol.js';

export interface BackendWorkerScope {
  onmessage: ((event: MessageEvent<BackendWorkerRequest>) => void) | null;
  postMessage(message: BackendWorkerResponse, transfer?: Transferable[]): void;
}

export interface BackendWorkerHandlers {
  init?(payload: unknown): Promise<void> | void;
  setLogLevel?(level: number): void;
  /** The worker's WASM module, whose events are reported as telemetry. */
  telemetryModule?(): TelemetryModule;
  loadModel?(
    modality: BackendWorkerModality,
    payload: unknown,
  ): Promise<unknown> | unknown;
  unloadModel?(
    modality: BackendWorkerModality,
    payload: unknown,
  ): Promise<unknown> | unknown;
  infer?(kind: BackendWorkerInferenceKind, payload: unknown): Promise<unknown> | unknown;
  stream?(
    kind: BackendWorkerInferenceKind,
    payload: unknown,
    requestId: string,
  ): AsyncIterable<unknown> | Promise<AsyncIterable<unknown>>;
  cancel?(requestId: string): Promise<void> | void;
  teardown?(): Promise<void> | void;
  health?(): Promise<{ healthy: boolean; details?: unknown }> | { healthy: boolean; details?: unknown };
}

/**
 * Installs an RPC dispatcher into a backend's worker entrypoint.
 *
 * A worker bootstrap typically imports its Emscripten factory, supplies
 * handlers that invoke the worker-owned module, then calls this function with
 * `self`. Core intentionally contains no `new Worker(...)` or backend WASM
 * imports, so it remains bundler and backend neutral.
 */
export function runBackendWorker(scope: BackendWorkerScope, handlers: BackendWorkerHandlers): void {
  let initialized = false;
  const cancelled = new Set<string>();
  const setLogLevel = (level: number): void => {
    if (!Number.isInteger(level) || level < 0 || level > 5) {
      throw new Error('Backend worker logLevel must be an integer from 0 to 5');
    }
    handlers.setLogLevel?.(level);
  };

  let telemetry: TelemetryAdapter | null = null;
  let batchCounter = 0;
  const undeliveredBatches = new Map<string, (error?: string) => void>();
  const deliverThroughHost = (
    configurationId: string,
  ): TelemetryDelivery => (batch) => new Promise((resolve, reject) => {
    batchCounter += 1;
    const requestId = `telemetry-${batchCounter}`;
    undeliveredBatches.set(requestId, (error) => {
      undeliveredBatches.delete(requestId);
      if (error === undefined) resolve();
      else reject(new Error(error));
    });
    scope.postMessage({ type: 'telemetryBatch', requestId, configurationId, batch });
  });
  const configureTelemetry = (configurationId: string, identity: TelemetryIdentity | null): void => {
    telemetry?.uninstall();
    telemetry = null;
    const module = identity && handlers.telemetryModule?.();
    // Only the main thread knows the account, so the worker hands every event over at once.
    if (module) {
      telemetry = TelemetryAdapter.install(module, identity, false, deliverThroughHost(configurationId));
    }
  };

  const postError = (message: string, requestId?: string): void => {
    scope.postMessage({ type: 'error', requestId, message });
  };
  const requireHandler = <T>(handler: T | undefined, operation: string): T => {
    if (!handler) throw new Error(`Backend worker does not implement ${operation}`);
    return handler;
  };
  const runUnary = async (
    request: BackendWorkerLoadModelRequest | BackendWorkerUnloadModelRequest,
  ): Promise<void> => {
    const result = request.type === 'loadModel'
      ? await requireHandler(handlers.loadModel, 'loadModel')(request.modality, request.payload)
      : await requireHandler(handlers.unloadModel, 'unloadModel')(request.modality, request.payload);
    scope.postMessage({ type: 'result', requestId: request.requestId, result });
  };
  const runStream = async (request: BackendWorkerStreamInferenceRequest): Promise<void> => {
    const stream = await requireHandler(handlers.stream, 'stream')(
      request.kind,
      request.payload,
      request.requestId,
    );
    for await (const payload of stream) {
      if (cancelled.has(request.requestId)) break;
      scope.postMessage({ type: 'streamEvent', requestId: request.requestId, payload });
    }
    cancelled.delete(request.requestId);
    scope.postMessage({ type: 'complete', requestId: request.requestId });
  };

  scope.onmessage = (event: MessageEvent<BackendWorkerRequest>): void => {
    const request = event.data;
    void (async (): Promise<void> => {
      try {
        switch (request.type) {
          case 'init':
            if (request.logLevel !== undefined) setLogLevel(request.logLevel);
            await handlers.init?.(request.payload);
            initialized = true;
            scope.postMessage({ type: 'ready', requestId: request.requestId });
            return;
          case 'setLogLevel':
            setLogLevel(request.logLevel);
            scope.postMessage({ type: 'complete', requestId: request.requestId });
            return;
          case 'telemetryResult':
            undeliveredBatches.get(request.requestId)?.(request.error);
            return;
          case 'health': {
            const health = await handlers.health?.() ?? { healthy: initialized };
            scope.postMessage({ type: 'health', requestId: request.requestId, ...health });
            return;
          }
          case 'teardown':
            configureTelemetry(request.requestId, null);
            await handlers.teardown?.();
            initialized = false;
            scope.postMessage({ type: 'complete', requestId: request.requestId });
            return;
          case 'cancel':
            cancelled.add(request.targetRequestId);
            await handlers.cancel?.(request.targetRequestId);
            scope.postMessage({ type: 'complete', requestId: request.requestId });
            return;
          default:
            if (!initialized) throw new Error('Backend worker received request before init');
        }

        switch (request.type) {
          case 'configureTelemetry':
            configureTelemetry(request.requestId, request.identity);
            scope.postMessage({ type: 'complete', requestId: request.requestId });
            return;
          case 'loadModel':
          case 'unloadModel':
            await runUnary(request);
            return;
          case 'infer': {
            const result = await requireHandler(handlers.infer, 'infer')(request.kind, request.payload);
            scope.postMessage({ type: 'result', requestId: request.requestId, result });
            return;
          }
          case 'stream':
            await runStream(request);
            return;
        }
      } catch (error) {
        postError(error instanceof Error ? error.message : String(error), request.requestId);
      }
    })();
  };
}

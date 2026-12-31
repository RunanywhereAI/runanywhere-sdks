/**
 * Backend-neutral RPC protocol for inference workers.
 *
 * @internal
 *
 * Backends own the bundler-specific Worker bootstrap. Core owns this small,
 * structured-clone-safe protocol so a host and a worker bundle can evolve
 * independently. `payload` and `result` deliberately remain `unknown`: the
 * modality adapters will supply their existing proto-byte contracts during
 * the later wiring stages.
 */

import type { TelemetryBatch, TelemetryIdentity } from '../Adapters/TelemetryAdapter.js';

/** Logical backend that owns a DedicatedWorker + WASM heap. */
export type BackendWorkerBackendId = 'llamacpp' | 'onnx';

export type BackendWorkerModality =
  | 'llm'
  | 'stt'
  | 'tts'
  | 'vlm'
  | 'vad'
  | 'embeddings';
export type BackendWorkerInferenceKind =
  | 'llm.generate'
  | 'lora.apply'
  | 'lora.remove'
  | 'tool.sessionCreate'
  | 'tool.sessionStep'
  | 'tool.sessionDestroy'
  | 'tool.sessionCancel'
  | 'structured.parse'
  | 'rag.sessionCreate'
  | 'rag.ingest'
  | 'rag.query'
  | 'rag.search'
  | 'rag.clear'
  | 'rag.stats'
  | 'rag.sessionDestroy'
  | 'stt.transcribe'
  | 'tts.synthesize'
  | 'vlm.generate'
  | 'vad.process'
  // The lifecycle VAD service (threshold, session start/stop/reset) lives in
  // the heap that owns the loaded detector. When a BackendWorker owns the
  // model, these must be RPCs too — a main-thread call reaches a module whose
  // lifecycle map has no VAD component and fails with NOT_INITIALIZED.
  | 'vad.configure'
  | 'vad.start'
  | 'vad.stop'
  | 'vad.reset'
  | 'embeddings.embed';

export interface BackendWorkerInitRequest {
  type: 'init';
  requestId: string;
  payload?: unknown;
  /** Native rac_log_level_t, independent of backend-specific init options. */
  logLevel?: number;
}

export interface BackendWorkerLogLevelRequest {
  type: 'setLogLevel';
  requestId: string;
  logLevel: number;
}

/** Turns telemetry on for the worker's module, or off with `null`. */
export interface BackendWorkerConfigureTelemetryRequest {
  type: 'configureTelemetry';
  requestId: string;
  identity: TelemetryIdentity | null;
}

/** Answers one `telemetryBatch`; no `error` means the backend accepted it. */
export interface BackendWorkerTelemetryResultRequest {
  type: 'telemetryResult';
  requestId: string;
  error?: string;
}

export interface BackendWorkerLoadModelRequest {
  type: 'loadModel';
  requestId: string;
  modality: BackendWorkerModality;
  payload: unknown;
}

export interface BackendWorkerUnloadModelRequest {
  type: 'unloadModel';
  requestId: string;
  modality: BackendWorkerModality;
  payload?: unknown;
}

export interface BackendWorkerUnaryInferenceRequest {
  type: 'infer';
  requestId: string;
  kind: BackendWorkerInferenceKind;
  payload: unknown;
}

export interface BackendWorkerStreamInferenceRequest {
  type: 'stream';
  requestId: string;
  kind: BackendWorkerInferenceKind;
  payload: unknown;
}

export interface BackendWorkerCancelRequest {
  type: 'cancel';
  requestId: string;
  targetRequestId: string;
}

export interface BackendWorkerTeardownRequest {
  type: 'teardown';
  requestId: string;
}

export interface BackendWorkerHealthRequest {
  type: 'health';
  requestId: string;
}

export type BackendWorkerRequest =
  | BackendWorkerInitRequest
  | BackendWorkerLogLevelRequest
  | BackendWorkerConfigureTelemetryRequest
  | BackendWorkerTelemetryResultRequest
  | BackendWorkerLoadModelRequest
  | BackendWorkerUnloadModelRequest
  | BackendWorkerUnaryInferenceRequest
  | BackendWorkerStreamInferenceRequest
  | BackendWorkerCancelRequest
  | BackendWorkerTeardownRequest
  | BackendWorkerHealthRequest;

export interface BackendWorkerReadyResponse {
  type: 'ready';
  requestId: string;
}

export interface BackendWorkerResultResponse {
  type: 'result';
  requestId: string;
  result?: unknown;
}

export interface BackendWorkerStreamEventResponse {
  type: 'streamEvent';
  requestId: string;
  payload: unknown;
}

export interface BackendWorkerCompleteResponse {
  type: 'complete';
  requestId: string;
  result?: unknown;
}

export interface BackendWorkerHealthResponse {
  type: 'health';
  requestId: string;
  healthy: boolean;
  details?: unknown;
}

/** Asks the host to deliver a batch; it answers with `telemetryResult`. */
export interface BackendWorkerTelemetryBatchResponse {
  type: 'telemetryBatch';
  requestId: string;
  /** The `configureTelemetry` request that was in force when the batch was made. */
  configurationId: string;
  batch: TelemetryBatch;
}

export interface BackendWorkerErrorResponse {
  type: 'error';
  requestId?: string;
  message: string;
}

export type BackendWorkerResponse =
  | BackendWorkerReadyResponse
  | BackendWorkerResultResponse
  | BackendWorkerStreamEventResponse
  | BackendWorkerCompleteResponse
  | BackendWorkerHealthResponse
  | BackendWorkerTelemetryBatchResponse
  | BackendWorkerErrorResponse;

export interface BackendWorkerDiagnostics {
  executionContext: 'main' | 'worker';
  queueDepth: number;
}

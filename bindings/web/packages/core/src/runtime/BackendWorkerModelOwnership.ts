/**
 * Tracks LLM models loaded exclusively in the BackendWorker so main-thread
 * adapters can skip duplicate GGUF loads while still reporting ownership.
 *
 * @internal
 */

import type { InferenceFramework } from '@runanywhere/proto-ts/model_types';
import { deleteRecordedModuleForModel } from './ModelLifecycleRecords.js';

export interface BackendWorkerOwnedModel {
  modelId: string;
  loadedAtUnixMs: number;
  backendId: 'llamacpp' | 'onnx';
  /** Framework that executed the load, which may differ from catalog metadata. */
  framework?: InferenceFramework;
  /** Identifies the load that recorded this ownership across async probes. */
  loadToken?: symbol;
}

interface LostWorkerModel {
  backendId: 'llamacpp' | 'onnx';
  loadToken?: symbol;
}

const workerOwnedModels = new Map<string, BackendWorkerOwnedModel>();
/** When true, LLM/VLM must not fall back to main-thread WASM. */
let llamaWorkerRequired = false;
/** Sticky failure after a required worker crash until a successful re-init. */
let llamaWorkerDeadReason: string | null = null;
/** Llama model ids owned at the last crash — used to reload after CPU fallback. */
let lastLlamaOwnedModelIds: string[] = [];
/** When true, STT/TTS/VAD must not fall back to main-thread ONNX WASM. */
let onnxWorkerRequired = false;
/** Sticky failure after a required ONNX worker crash until a successful re-init. */
let onnxWorkerDeadReason: string | null = null;
/** Models whose worker copy was lost in a crash, so placement never falls back to main. */
const lostWorkerModels = new Map<string, LostWorkerModel>();

export function setLlamaBackendWorkerRequired(required: boolean): void {
  llamaWorkerRequired = required;
  if (!required) llamaWorkerDeadReason = null;
}

export function isLlamaBackendWorkerRequired(): boolean {
  return llamaWorkerRequired;
}

export function setOnnxBackendWorkerRequired(required: boolean): void {
  onnxWorkerRequired = required;
  if (!required) onnxWorkerDeadReason = null;
}

export function isOnnxBackendWorkerRequired(): boolean {
  return onnxWorkerRequired;
}

function markOwnedModelsLost(backendId: 'llamacpp' | 'onnx'): void {
  for (const [id, model] of workerOwnedModels) {
    if (model.backendId !== backendId) continue;
    deleteRecordedModuleForModel(id);
    lostWorkerModels.set(id, { backendId, loadToken: model.loadToken });
    workerOwnedModels.delete(id);
  }
}

export function markLlamaBackendWorkerDead(reason: string): void {
  llamaWorkerDeadReason = reason;
  lastLlamaOwnedModelIds = [];
  // Clear only llama ownership; ONNX speech models may still be alive in
  // their own BackendWorker.
  for (const [id, model] of workerOwnedModels) {
    if (model.backendId !== 'llamacpp') continue;
    lastLlamaOwnedModelIds.push(model.modelId);
    deleteRecordedModuleForModel(id);
    lostWorkerModels.set(id, { backendId: 'llamacpp', loadToken: model.loadToken });
    workerOwnedModels.delete(id);
  }
}

export function markOnnxBackendWorkerDead(reason: string): void {
  onnxWorkerDeadReason = reason;
  markOwnedModelsLost('onnx');
}

/** A disposed host destroys its heap; treat its models as lost, not unloaded. */
export function markBackendWorkerDisposed(backendId: 'llamacpp' | 'onnx'): void {
  markOwnedModelsLost(backendId);
}

export function markModelLostWithBackendWorker(
  modelId: string,
  backendId: 'llamacpp' | 'onnx',
  loadToken?: symbol,
): void {
  if (modelId) lostWorkerModels.set(modelId, { backendId, loadToken });
}

export function isModelLostWithBackendWorker(
  modelId: string,
  backendId: 'llamacpp' | 'onnx',
): boolean {
  return lostWorkerModels.get(modelId)?.backendId === backendId;
}

export function clearLostWorkerModel(modelId: string): void {
  lostWorkerModels.delete(modelId);
}

export function clearAllLostWorkerModels(): void {
  lostWorkerModels.clear();
}

export function clearOnnxBackendWorkerDead(): void {
  onnxWorkerDeadReason = null;
}

export function getOnnxBackendWorkerDeadReason(): string | null {
  return onnxWorkerDeadReason;
}

/** True when speech must use the ONNX worker or throw (no main-thread fallback). */
export function mustUseOnnxBackendWorker(): boolean {
  return (
    onnxWorkerRequired
    || hasBackendWorkerOwnedModels('onnx')
    || onnxWorkerDeadReason != null
  );
}

/** Consume llama model ids that were loaded when the worker last crashed. */
export function takeLastLlamaOwnedModelIdsForRecovery(): string[] {
  const ids = lastLlamaOwnedModelIds;
  lastLlamaOwnedModelIds = [];
  return ids;
}

export function clearLlamaBackendWorkerDead(): void {
  llamaWorkerDeadReason = null;
}

export function getLlamaBackendWorkerDeadReason(): string | null {
  return llamaWorkerDeadReason;
}

/** True when generate must use the worker or throw (no main-thread fallback). */
export function mustUseLlamaBackendWorker(): boolean {
  // Only llama-owned models force the LLM worker path. ONNX STT/TTS/VAD
  // ownership must not make chat refuse the main-thread llama bridge.
  return (
    llamaWorkerRequired
    || hasBackendWorkerOwnedModels('llamacpp')
    || llamaWorkerDeadReason != null
  );
}

export function markModelOwnedByBackendWorker(
  modelId: string,
  backendId: 'llamacpp' | 'onnx' = 'llamacpp',
  framework?: InferenceFramework,
): symbol | undefined {
  if (!modelId) return undefined;
  // Only a successful reload of the same backend clears its sticky crash flag.
  if (backendId === 'llamacpp') {
    llamaWorkerDeadReason = null;
  } else if (backendId === 'onnx') {
    onnxWorkerDeadReason = null;
  }
  const loadToken = Symbol(modelId);
  lostWorkerModels.delete(modelId);
  workerOwnedModels.set(modelId, {
    modelId,
    loadedAtUnixMs: Date.now(),
    backendId,
    framework,
    loadToken,
  });
  return loadToken;
}

/**
 * Clear ownership only if it still belongs to `loadToken`. Returns false when
 * a newer load replaced it (or a crash/dispose already moved it to lost).
 */
export function clearModelOwnedByBackendWorkerIfToken(
  modelId: string,
  backendId: 'llamacpp' | 'onnx',
  loadToken: symbol | undefined,
): boolean {
  const model = workerOwnedModels.get(modelId);
  if (!loadToken || model?.backendId !== backendId || model.loadToken !== loadToken) {
    return false;
  }
  workerOwnedModels.delete(modelId);
  return true;
}

export function clearModelOwnedByBackendWorker(
  modelId?: string,
  backendId: 'llamacpp' | 'onnx' = 'llamacpp',
): void {
  if (!modelId) {
    for (const [id, model] of workerOwnedModels) {
      if (model.backendId === backendId) workerOwnedModels.delete(id);
    }
    for (const [id, lost] of lostWorkerModels) {
      if (lost.backendId === backendId) lostWorkerModels.delete(id);
    }
    return;
  }
  if (workerOwnedModels.get(modelId)?.backendId === backendId) {
    workerOwnedModels.delete(modelId);
  }
  if (lostWorkerModels.get(modelId)?.backendId === backendId) lostWorkerModels.delete(modelId);
}

export function isModelOwnedByBackendWorker(
  modelId: string,
  backendId: 'llamacpp' | 'onnx' = 'llamacpp',
): boolean {
  const model = workerOwnedModels.get(modelId);
  return Boolean(modelId) && model?.backendId === backendId;
}

/** BackendWorker that currently owns `modelId`, if any. */
export function getBackendWorkerOwner(
  modelId: string,
): 'llamacpp' | 'onnx' | null {
  if (!modelId) return null;
  return workerOwnedModels.get(modelId)?.backendId ?? null;
}

/** Actual framework of a model resident in a BackendWorker, if reported. */
export function getBackendWorkerModelFramework(modelId: string): InferenceFramework | undefined {
  return workerOwnedModels.get(modelId)?.framework;
}

export function hasBackendWorkerOwnedModels(
  backendId: 'llamacpp' | 'onnx' = 'llamacpp',
): boolean {
  return [...workerOwnedModels.values()].some((model) => model.backendId === backendId);
}

/** Snapshot of models currently loaded inside the BackendWorker. */
export function listBackendWorkerOwnedModels(): BackendWorkerOwnedModel[] {
  return [...workerOwnedModels.values()];
}

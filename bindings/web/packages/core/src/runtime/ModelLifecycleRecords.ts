/**
 * Model-to-Emscripten-module ownership records.
 *
 * Kept separate from `EmscriptenModule.ts` so worker ownership code can clear
 * records on crash/disposal without importing the full module registry.
 *
 * @internal
 */

import type { EmscriptenRunanywhereModule } from './EmscriptenModule.js';

const moduleByModelId = new Map<string, EmscriptenRunanywhereModule>();

export function getRecordedModuleForModel(
  modelId: string,
): EmscriptenRunanywhereModule | null {
  return moduleByModelId.get(modelId) ?? null;
}

export function setRecordedModuleForModel(
  modelId: string,
  module: EmscriptenRunanywhereModule,
): void {
  moduleByModelId.set(modelId, module);
}

export function deleteRecordedModuleForModel(modelId: string): void {
  moduleByModelId.delete(modelId);
}

export function clearRecordedModulesForOwner(
  module: EmscriptenRunanywhereModule,
): void {
  for (const [modelId, owner] of Array.from(moduleByModelId.entries())) {
    if (owner === module) moduleByModelId.delete(modelId);
  }
}

export function clearAllRecordedModules(): void {
  moduleByModelId.clear();
}

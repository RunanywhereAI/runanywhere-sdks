import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  CurrentModelRequest,
  CurrentModelResult,
  InferenceFramework,
  ModelCategory,
  ModelInfo,
  ModelLoadRequest,
  ModelLoadResult,
  ModelUnloadRequest,
  ModelUnloadResult,
  type ModelInfo as ProtoModelInfo,
  type CurrentModelRequest as ProtoCurrentModelRequest,
  type ModelLoadRequest as ProtoModelLoadRequest,
  type ModelUnloadRequest as ProtoModelUnloadRequest,
} from '@runanywhere/proto-ts/model_types';
import { ErrorCode, SDKError } from '@runanywhere/proto-ts/errors';
import { EmbeddingsResult } from '@runanywhere/proto-ts/embeddings_options';
import { ModelRegistry } from '../../../../src/Public/Extensions/RunAnywhere+ModelRegistry';
import { RunAnywhere } from '../../../../src/Public/API/RunAnywhere';
import { WebModelLifecycle } from '../../../../src/Public/Extensions/RunAnywhere+ModelLifecycle';
import { OPFSBridge } from '../../../../src/Infrastructure/OPFSBridge';
import { Embeddings } from '../../../../src/Public/Extensions/RunAnywhere+Embeddings';
import {
  clearRunanywhereModule,
  getWasmModuleRecord,
  registerWasmModule,
  unregisterWasmModule,
  type EmscriptenRunanywhereModule,
} from '../../../../src/runtime/EmscriptenModule';
import {
  getActiveBackendWorkerHost,
  type BackendWorkerHost,
} from '../../../../src/runtime/BackendWorkerHost';
import type * as BackendWorkerHostModule from '../../../../src/runtime/BackendWorkerHost.js';
import {
  clearModelOwnedByBackendWorker,
  getBackendWorkerModelFramework,
  getBackendWorkerOwner,
  markModelOwnedByBackendWorker,
} from '../../../../src/runtime/BackendWorkerModelOwnership';
import { ModelRegistryAdapter } from '../../../../src/Adapters/ModelRegistryAdapter';
import { ModelLifecycleAdapter } from '../../../../src/Adapters/ModelLifecycleAdapter.js';
import { EmbeddingsProtoAdapter } from '../../../../src/Adapters/EmbeddingsProtoAdapter';
import {
  Runtime,
  setAccelerationSwitcher,
  setModelLoadFailureRecovery,
  setModelLoadPreparation,
} from '../../../../src/Foundation/RuntimeConfig';

vi.mock('../../../../src/runtime/BackendWorkerHost.js', async () => {
  const actual = await vi.importActual<typeof BackendWorkerHostModule>(
    '../../../../src/runtime/BackendWorkerHost.js',
  );
  return {
    ...actual,
    getActiveBackendWorkerHost: vi.fn(),
  };
});

interface LoadedModelSeed {
  id: string;
  category: ModelCategory;
}

interface FakeLifecycleOptions {
  framework?: InferenceFramework;
  failLoadAttempts?: number;
  throwOnUnload?: boolean;
  throwOnReset?: boolean;
}

interface FakeLifecycleRuntime {
  module: EmscriptenRunanywhereModule;
  loadRequests: ProtoModelLoadRequest[];
  unloadRequests: ProtoModelUnloadRequest[];
  loadedModelIds(): string[];
  resetCalls(): number;
}

beforeEach(() => {
  // These lifecycle-only WASMs use explicit catalog snapshots below rather
  // than implementing the separate model-registry ABI and catalog replay.
  vi.spyOn(ModelRegistryAdapter, 'setDefaultModule').mockImplementation(() => undefined);
});

afterEach(() => {
  setAccelerationSwitcher(null);
  Runtime.preferred = 'auto';
  setModelLoadPreparation(null);
  setModelLoadFailureRecovery(null);
  clearModelOwnedByBackendWorker();
  clearModelOwnedByBackendWorker(undefined, 'onnx');
  clearRunanywhereModule();
  vi.mocked(getActiveBackendWorkerHost).mockReset();
  vi.restoreAllMocks();
});

describe('WebModelLifecycle multi-WASM routing', () => {
  it.each([
    {
      category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
      preferred: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    },
    {
      category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
      preferred: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    },
    {
      category: ModelCategory.MODEL_CATEGORY_VISION,
      preferred: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    },
  ])('skips an incapable registered preference for category $category', async ({
    category, preferred, catalog,
  }) => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    });
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([modelSnapshot('model', category, catalog)]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    const request = ModelLoadRequest.create({
      modelId: 'model', category, framework: preferred,
      // LANGUAGE/VISION must also consider the catalog after exhausting
      // incapable preferences, not merely try another explicit entry.
      backendPreferences: category === ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION
        ? [preferred, catalog]
        : [preferred],
    });
    const owner = catalog === InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP ? llama : onnx;
    const other = owner === llama ? onnx : llama;

    expect(WebModelLifecycle.loadModel(request)?.framework).toBe(catalog);
    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({
      framework: catalog,
    });
    expect(owner.loadRequests).toEqual([request, request]);
    expect(other.loadRequests).toEqual([]);

    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'model', category, framework: catalog,
    })).finish();
    const host = { loadModel: vi.fn(async () => ({ resultBytes })) } as unknown as BackendWorkerHost;
    const backendId = owner === llama ? 'llamacpp' : 'onnx';
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => id === backendId ? host : null);

    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({ framework: catalog });
    expect(host.loadModel).toHaveBeenCalledWith(
      owner === llama ? 'llm' : 'stt', expect.objectContaining({ requestBytes: expect.any(Uint8Array) }),
    );
    expect(owner.loadRequests).toHaveLength(2);
    expect(other.loadRequests).toEqual([]);
  });

  it('rejects a worker replaced in the microtask before the load continuation', async () => {
    const framework = InferenceFramework.INFERENCE_FRAMEWORK_ONNX;
    const category = ModelCategory.MODEL_CATEGORY_EMBEDDING;
    const llama = fakeLifecycleRuntime([]);
    const onnx = fakeLifecycleRuntime([], { framework });
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([modelSnapshot('moving', category, framework)]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    const recover = vi.fn(async () => true);
    setModelLoadFailureRecovery(recover);
    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'moving', category, framework,
    })).finish();
    const successor = { loadModel: vi.fn() } as unknown as BackendWorkerHost;
    const host = {
      loadModel: vi.fn(() => {
        const response = Promise.resolve({ resultBytes });
        // This runs after the response settles, before the awaiting loader resumes.
        queueMicrotask(() => vi.mocked(getActiveBackendWorkerHost).mockReturnValue(successor));
        return response;
      }),
    } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(host);

    await expect(WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'moving', category, framework,
    }))).rejects.toMatchObject({
      proto: expect.objectContaining({
        code: ErrorCode.ERROR_CODE_MODEL_LOAD_FAILED,
        message: expect.stringContaining('changed or was unregistered'),
      }),
    });
    expect(getBackendWorkerOwner('moving')).toBeNull();
    expect(onnx.loadedModelIds()).toEqual([]);
    expect(successor.loadModel).not.toHaveBeenCalled();
    expect(recover).not.toHaveBeenCalled();
  });

  it('routes an ONNX-first LANGUAGE request to llama.cpp when ONNX lacks LLM', async () => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
    });
    // ONNX is both registered first and preferred first: registration-order
    // selection would choose ONNX, while capability routing skips it for LLM.
    registerBackends(llama.module, onnx.module, true);
    installRegistrySnapshots([
      modelSnapshot(
        'language-model',
        ModelCategory.MODEL_CATEGORY_LANGUAGE,
        InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      ),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    expect(getWasmModuleRecord(llama.module)?.capabilities).toContain('llm');
    expect(getWasmModuleRecord(onnx.module)?.capabilities).not.toContain('llm');
    const request = ModelLoadRequest.create({
      modelId: 'language-model',
      category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      backendPreferences: [
        InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      ],
    });

    expect(WebModelLifecycle.loadModel(request)?.framework).toBe(
      InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    );
    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    expect(llama.loadRequests).toEqual([request, request]);
    expect(onnx.loadRequests).toEqual([]);

    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'language-model',
      category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    })).finish();
    const host = { loadModel: vi.fn(async () => ({ resultBytes })) } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => (
      id === 'llamacpp' ? host : null
    ));
    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    expect(host.loadModel).toHaveBeenCalledWith(
      'llm',
      expect.objectContaining({ requestBytes: expect.any(Uint8Array) }),
    );
    expect(getActiveBackendWorkerHost).not.toHaveBeenCalledWith('onnx');
    expect(llama.loadRequests).toEqual([request, request]);
    expect(onnx.loadRequests).toEqual([]);
  });

  it('routes a llama-first SPEECH model to the capable ONNX/Sherpa module', async () => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    });
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([
      modelSnapshot(
        'speech-model',
        ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
        InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
      ),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    expect(getWasmModuleRecord(llama.module)?.capabilities).not.toContain('stt');
    expect(getWasmModuleRecord(llama.module)?.capabilities).toContain('llm');
    expect(getWasmModuleRecord(onnx.module)?.capabilities).toContain('stt');
    expect(getWasmModuleRecord(onnx.module)?.capabilities).not.toContain('llm');
    expect(getWasmModuleRecord(onnx.module)?.frameworks).toContain('sherpa');
    const request = ModelLoadRequest.create({
      modelId: 'speech-model',
      category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      backendPreferences: [
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
      ],
    });

    expect(WebModelLifecycle.loadModel(request)?.framework).toBe(
      InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    );
    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({
      framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    });
    expect(onnx.loadRequests).toEqual([request, request]);
    expect(llama.loadRequests).toEqual([]);

    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'speech-model',
      category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    })).finish();
    const host = { loadModel: vi.fn(async () => ({ resultBytes })) } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => (
      id === 'onnx' ? host : null
    ));
    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({
      framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
    });
    expect(host.loadModel).toHaveBeenCalledWith(
      'stt',
      expect.objectContaining({ requestBytes: expect.any(Uint8Array) }),
    );
    expect(getActiveBackendWorkerHost).not.toHaveBeenCalledWith('llamacpp');
    expect(onnx.loadRequests).toEqual([request, request]);
    expect(llama.loadRequests).toEqual([]);
  });

  it('does not fall back to an incapable catalog or default module', () => {
    const llama = fakeLifecycleRuntime([]);
    registerWasmModule(['llm'], llama.module, ['llamacpp']);
    installRegistrySnapshots([modelSnapshot(
      'speech', ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
      InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    )]);

    expect(() => WebModelLifecycle.loadModel(ModelLoadRequest.create({
      modelId: 'speech', framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    }))).toThrow(expect.objectContaining({
      proto: expect.objectContaining({
        nestedMessage: expect.stringContaining("supports the 'stt' capability"),
      }),
    }));
    expect(llama.loadRequests).toEqual([]);
  });

  it('routes a preferred backend to its owning WASM instead of the catalog owner', () => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
    });
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([
      modelSnapshot(
        'portable-model',
        ModelCategory.MODEL_CATEGORY_EMBEDDING,
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      ),
    ]);

    const request = ModelLoadRequest.create({
      modelId: 'portable-model',
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      backendPreferences: [
        InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      ],
    });

    expect(WebModelLifecycle.loadModel(request)?.framework).toBe(
      InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
    );
    expect(onnx.loadRequests).toEqual([request]);
    expect(llama.loadRequests).toEqual([]);
  });

  it('routes to the next registered backend preference when the first is unavailable', () => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
    });
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([
      modelSnapshot(
        'portable-model',
        ModelCategory.MODEL_CATEGORY_EMBEDDING,
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      ),
    ]);

    const request = ModelLoadRequest.create({
      modelId: 'portable-model',
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_QHEXRT,
      backendPreferences: [
        InferenceFramework.INFERENCE_FRAMEWORK_QHEXRT,
        InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      ],
    });

    WebModelLifecycle.loadModel(request);

    expect(onnx.loadRequests).toEqual([request]);
    expect(llama.loadRequests).toEqual([]);
  });

  it('waits for a switch that starts while the load is already waiting on an earlier one', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
    const modules = [0, 1, 2].map(() => fakeLifecycleRuntime([], { framework: llamaFramework }));
    let current = modules[0]!.module;
    registerWasmModule(['llm'], current, ['llamacpp']);
    installRegistrySnapshots([modelSnapshot('model', category, llamaFramework)]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);

    // Like LlamaCppBridge: a second switch waits for the first, then tears the
    // module down again before it registers the replacement.
    const loaded: Array<() => void> = [];
    let previous = Promise.resolve();
    let started = 0;
    setAccelerationSwitcher(() => {
      const next = modules[++started]!.module;
      previous = previous.then(async () => {
        unregisterWasmModule(current);
        await new Promise<void>((resolve) => loaded.push(resolve));
        current = next;
        registerWasmModule(['llm'], current, ['llamacpp']);
      });
      return previous;
    });

    // Start the first switch after the load's initial wait, so the load reaches
    // its last wait before route resolution with that switch still pending.
    let first: Promise<void> | undefined;
    setModelLoadPreparation(async () => {
      first = Runtime.setAcceleration('webgpu');
    });
    const load = WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'model', category, framework: llamaFramework,
    }));
    // Settled below; keeps an early failure from surfacing as unhandled.
    load.catch(() => undefined);
    await vi.waitFor(() => expect(loaded).toHaveLength(1));
    const second = Runtime.setAcceleration('cpu');
    loaded[0]!();
    await first;
    await vi.waitFor(() => expect(loaded).toHaveLength(2));
    loaded[1]!();
    await second;

    await expect(load).resolves.toMatchObject({ modelId: 'model', framework: llamaFramework });
    expect(modules.map(({ loadRequests }) => loadRequests.length)).toEqual([0, 0, 1]);
  });

  it.each(['first route', 'retry route'])(
    'does not pick the %s while back-to-back public switches are running',
    async (stage) => {
      const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
      const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
      const retry = stage === 'retry route';
      let current = fakeLifecycleRuntime([], {
        framework: llamaFramework,
        failLoadAttempts: retry ? 1 : 0,
      }).module;
      registerWasmModule(['llm'], current, ['llamacpp']);
      installRegistrySnapshots([modelSnapshot('model', category, llamaFramework)]);
      vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);

      // Like an idle LlamaCppBridge: tears the module down synchronously.
      setAccelerationSwitcher(async () => {
        unregisterWasmModule(current);
        await new Promise((resolve) => setTimeout(resolve, 0));
        current = fakeLifecycleRuntime([], { framework: llamaFramework }).module;
        registerWasmModule(['llm'], current, ['llamacpp']);
      });

      // The second switch starts as soon as the first one resolves, in the same
      // microtask window in which the load stops waiting for the first.
      let switches: Promise<void> | undefined;
      const switchTwice = async () => {
        await RunAnywhere.runtime.setAcceleration('webgpu');
        await RunAnywhere.runtime.setAcceleration('cpu');
      };
      if (retry) {
        setModelLoadFailureRecovery(async () => {
          switches = switchTwice();
          return true;
        });
      } else {
        setModelLoadPreparation(async () => {
          switches = switchTwice();
        });
      }

      await expect(WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
        modelId: 'model', category, framework: llamaFramework,
      }))).resolves.toMatchObject({ modelId: 'model', framework: llamaFramework });
      expect(switches).toBeDefined();
      await switches;
    },
  );

  it('restores a single-file OPFS model into the replacement module on main-thread retry', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
    const localPath = '/opfs/models/llm/model.gguf';
    const initial = fakeLifecycleRuntime([], { framework: llamaFramework, failLoadAttempts: 1 });
    const replacement = fakeLifecycleRuntime([], { framework: llamaFramework });
    registerWasmModule(['llm'], initial.module, ['llamacpp']);
    installRegistrySnapshots([
      ModelInfo.create({ id: 'model', name: 'model', category, framework: llamaFramework, localPath }),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(OPFSBridge, 'isOPFSDirectory').mockResolvedValue(false);
    vi.spyOn(OPFSBridge, 'exists').mockResolvedValue(true);
    vi.spyOn(OPFSBridge, 'fileSize').mockResolvedValue(1024);
    const pendingRestores: Array<() => void> = [];
    const restore = vi.spyOn(OPFSBridge, 'ensureModelPathReadyForLoad').mockImplementation(
      () => new Promise<void>((resolve) => {
        pendingRestores.push(resolve);
      }),
    );
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);

    setModelLoadFailureRecovery(async () => {
      unregisterWasmModule(initial.module);
      registerWasmModule(['llm'], replacement.module, ['llamacpp']);
      return true;
    });

    const load = WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'model', category, framework: llamaFramework,
    }));
    await vi.waitFor(() => expect(restore).toHaveBeenCalledTimes(1));
    expect(initial.loadRequests).toHaveLength(0);
    pendingRestores[0]!();

    await vi.waitFor(() => expect(restore).toHaveBeenCalledTimes(2));
    expect(initial.loadRequests).toHaveLength(1);
    expect(replacement.loadRequests).toHaveLength(0);
    pendingRestores[1]!();

    await expect(load).resolves.toMatchObject({ modelId: 'model', framework: llamaFramework });
    expect(restore).toHaveBeenNthCalledWith(1, [initial.module], localPath);
    expect(restore).toHaveBeenNthCalledWith(2, [replacement.module], localPath);
    expect(replacement.loadRequests).toHaveLength(1);
  });

  it('releases failed module MEMFS model files before hydrating the replacement module', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
    const localPath = '/opfs/models/llm/retry-memfs.gguf';
    const initial = fakeLifecycleRuntime([], { framework: llamaFramework, failLoadAttempts: 1 });
    const replacement = fakeLifecycleRuntime([], { framework: llamaFramework });
    registerWasmModule(['llm'], initial.module, ['llamacpp']);
    installRegistrySnapshots([
      ModelInfo.create({ id: 'model', name: 'model', category, framework: llamaFramework, localPath }),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(OPFSBridge, 'isOPFSDirectory').mockResolvedValue(false);
    vi.spyOn(OPFSBridge, 'exists').mockResolvedValue(true);
    vi.spyOn(OPFSBridge, 'fileSize').mockResolvedValue(1024);

    const events: string[] = [];
    const removeFromMEMFS = vi.spyOn(OPFSBridge, 'removeFromMEMFS').mockImplementation(
      (modules, path) => {
        const tag = modules[0] === initial.module ? 'initial' : 'other';
        events.push(`removeFromMEMFS:${tag}:${path}`);
      },
    );
    const removeFile = vi.spyOn(OPFSBridge, 'removeFile').mockResolvedValue(undefined);
    const restore = vi.spyOn(OPFSBridge, 'ensureModelPathReadyForLoad').mockImplementation(
      async (modules, path) => {
        const tag = modules[0] === initial.module
          ? 'initial'
          : modules[0] === replacement.module
            ? 'replacement'
            : 'other';
        events.push(`restore:${tag}:${path}`);
      },
    );
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);

    setModelLoadFailureRecovery(async () => {
      unregisterWasmModule(initial.module);
      registerWasmModule(['llm'], replacement.module, ['llamacpp']);
      return true;
    });

    await expect(
      WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
        modelId: 'model', category, framework: llamaFramework,
      })),
    ).resolves.toMatchObject({ modelId: 'model', framework: llamaFramework });

    expect(removeFromMEMFS).toHaveBeenCalledWith([initial.module], localPath);
    expect(removeFile).not.toHaveBeenCalled();
    expect(restore).toHaveBeenNthCalledWith(1, [initial.module], localPath);
    expect(restore).toHaveBeenNthCalledWith(2, [replacement.module], localPath);
    expect(events).toEqual([
      `restore:initial:${localPath}`,
      `removeFromMEMFS:initial:${localPath}`,
      `restore:replacement:${localPath}`,
    ]);
  });

  it('restores each file of a multi-file OPFS model into the replacement module on retry', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_VISION;
    const localPath = '/opfs/models/vlm/smolvlm';
    const initial = fakeLifecycleRuntime([], { framework: llamaFramework, failLoadAttempts: 1 });
    const replacement = fakeLifecycleRuntime([], { framework: llamaFramework });
    registerWasmModule(['llm', 'vlm'], initial.module, ['llamacpp']);
    installRegistrySnapshots([
      ModelInfo.create({
        id: 'vlm-model',
        name: 'vlm-model',
        category,
        framework: llamaFramework,
        localPath,
        multiFile: {
          files: [
            { filename: 'model.gguf', sizeBytes: 10 },
            { filename: 'mmproj.gguf', sizeBytes: 5 },
          ],
        },
      }),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(OPFSBridge, 'exists').mockResolvedValue(true);
    vi.spyOn(OPFSBridge, 'fileSize').mockResolvedValue(1024);
    const pendingRestores: Array<() => void> = [];
    const restore = vi.spyOn(OPFSBridge, 'ensureModelPathReadyForLoad').mockImplementation(
      () => new Promise<void>((resolve) => {
        pendingRestores.push(resolve);
      }),
    );
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);

    setModelLoadFailureRecovery(async () => {
      unregisterWasmModule(initial.module);
      registerWasmModule(['llm', 'vlm'], replacement.module, ['llamacpp']);
      return true;
    });

    const load = WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'vlm-model', category, framework: llamaFramework,
    }));
    await vi.waitFor(() => expect(restore).toHaveBeenCalledTimes(1));
    pendingRestores[0]!();
    await vi.waitFor(() => expect(restore).toHaveBeenCalledTimes(2));
    pendingRestores[1]!();

    await vi.waitFor(() => expect(restore).toHaveBeenCalledTimes(3));
    expect(replacement.loadRequests).toHaveLength(0);
    pendingRestores[2]!();
    await vi.waitFor(() => expect(restore).toHaveBeenCalledTimes(4));
    expect(replacement.loadRequests).toHaveLength(0);
    pendingRestores[3]!();

    await expect(load).resolves.toMatchObject({ modelId: 'vlm-model', framework: llamaFramework });
    expect(restore.mock.calls).toEqual([
      [[initial.module], `${localPath}/model.gguf`],
      [[initial.module], `${localPath}/mmproj.gguf`],
      [[replacement.module], `${localPath}/model.gguf`],
      [[replacement.module], `${localPath}/mmproj.gguf`],
    ]);
    expect(initial.loadRequests).toHaveLength(1);
    expect(replacement.loadRequests).toHaveLength(1);
  });

  it('preserves downloaded status when retry MEMFS hydration fails with an incomplete-sounding error', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
    const localPath = '/opfs/models/llm/model.gguf';
    const initial = fakeLifecycleRuntime([], { framework: llamaFramework, failLoadAttempts: 1 });
    const replacement = fakeLifecycleRuntime([], { framework: llamaFramework });
    registerWasmModule(['llm'], initial.module, ['llamacpp']);
    installRegistrySnapshots([
      ModelInfo.create({ id: 'model', name: 'model', category, framework: llamaFramework, localPath }),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    const updateDownloadStatus = vi.spyOn(ModelRegistry, 'updateDownloadStatus').mockReturnValue(true);
    vi.spyOn(OPFSBridge, 'isOPFSDirectory').mockResolvedValue(false);
    vi.spyOn(OPFSBridge, 'exists').mockResolvedValue(true);
    vi.spyOn(OPFSBridge, 'fileSize').mockResolvedValue(1024);
    vi.spyOn(OPFSBridge, 'ensureModelPathReadyForLoad')
      .mockResolvedValueOnce(undefined)
      .mockRejectedValueOnce(new Error(
        `Model load failed: could not load '${localPath}' into memory. `
        + 'This usually means the download was incomplete after a refresh, or the model is too large for available memory.',
      ));
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);

    setModelLoadFailureRecovery(async () => {
      unregisterWasmModule(initial.module);
      registerWasmModule(['llm'], replacement.module, ['llamacpp']);
      return true;
    });

    await expect(WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'model', category, framework: llamaFramework,
    }))).rejects.toThrow(/incomplete/);
    expect(updateDownloadStatus).not.toHaveBeenCalled();
  });

  it('hydrates the main-thread retry module if BackendWorker disappears before dispatch', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
    const localPath = '/opfs/models/llm/model.gguf';
    const initial = fakeLifecycleRuntime([], { framework: llamaFramework, failLoadAttempts: 1 });
    const replacement = fakeLifecycleRuntime([], { framework: llamaFramework });
    registerWasmModule(['llm'], initial.module, ['llamacpp']);
    installRegistrySnapshots([
      ModelInfo.create({ id: 'model', name: 'model', category, framework: llamaFramework, localPath }),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(OPFSBridge, 'isOPFSDirectory').mockResolvedValue(false);
    let workerPresent = false;
    const host = { loadModel: vi.fn() } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => (
      workerPresent && id === 'llamacpp' ? host : null
    ));
    let existsCalls = 0;
    vi.spyOn(OPFSBridge, 'exists').mockImplementation(async () => {
      existsCalls += 1;
      // Worker disappears during the retry OPFS completeness check, before
      // loadModelViaBackendWorker inspects getActiveBackendWorkerHost.
      if (existsCalls === 2) workerPresent = false;
      return true;
    });
    vi.spyOn(OPFSBridge, 'fileSize').mockResolvedValue(1024);
    const restore = vi.spyOn(OPFSBridge, 'ensureModelPathReadyForLoad').mockResolvedValue(undefined);

    setModelLoadFailureRecovery(async () => {
      unregisterWasmModule(initial.module);
      registerWasmModule(['llm'], replacement.module, ['llamacpp']);
      workerPresent = true;
      return true;
    });

    await expect(WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'model', category, framework: llamaFramework,
    }))).resolves.toMatchObject({ modelId: 'model', framework: llamaFramework });

    expect(host.loadModel).not.toHaveBeenCalled();
    expect(restore.mock.calls).toEqual([
      [[initial.module], localPath],
      [[replacement.module], localPath],
    ]);
    expect(replacement.loadRequests).toHaveLength(1);
  });

  it('skips main-thread OPFS restore when retry is served by a BackendWorker', async () => {
    const llamaFramework = InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP;
    const category = ModelCategory.MODEL_CATEGORY_LANGUAGE;
    const localPath = '/opfs/models/llm/model.gguf';
    const initial = fakeLifecycleRuntime([], { framework: llamaFramework, failLoadAttempts: 1 });
    registerWasmModule(['llm'], initial.module, ['llamacpp']);
    installRegistrySnapshots([
      ModelInfo.create({ id: 'model', name: 'model', category, framework: llamaFramework, localPath }),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(OPFSBridge, 'isOPFSDirectory').mockResolvedValue(false);
    const exists = vi.spyOn(OPFSBridge, 'exists').mockResolvedValue(true);
    vi.spyOn(OPFSBridge, 'fileSize').mockResolvedValue(1024);
    const restore = vi.spyOn(OPFSBridge, 'ensureModelPathReadyForLoad').mockResolvedValue(undefined);

    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'model', category, framework: llamaFramework,
    })).finish();
    const host = { loadModel: vi.fn(async () => ({ resultBytes })) } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);

    setModelLoadFailureRecovery(async () => {
      vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => (
        id === 'llamacpp' ? host : null
      ));
      return true;
    });

    await expect(WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'model', category, framework: llamaFramework,
    }))).resolves.toMatchObject({ modelId: 'model', framework: llamaFramework });

    // Only the initial main-thread attempt hydrated MEMFS; the worker retry
    // checked OPFS completeness without copying files onto the main thread.
    expect(restore).toHaveBeenCalledTimes(1);
    expect(restore).toHaveBeenCalledWith([initial.module], localPath);
    expect(exists).toHaveBeenCalledTimes(2);
    expect(host.loadModel).toHaveBeenCalledTimes(1);
  });

  it('keeps a llama.cpp embedding load on the llama BackendWorker', async () => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
    });
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([
      modelSnapshot(
        'gguf-embedding',
        ModelCategory.MODEL_CATEGORY_EMBEDDING,
        InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      ),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'gguf-embedding',
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    })).finish();
    const host = {
      loadModel: vi.fn(async () => ({ resultBytes })),
    } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((backendId) => (
      backendId === 'llamacpp' ? host : null
    ));
    const request = ModelLoadRequest.create({
      modelId: 'gguf-embedding',
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      backendPreferences: [
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      ],
    });

    await expect(WebModelLifecycle.loadModelAsync(request)).resolves.toMatchObject({
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    });
    expect(host.loadModel).toHaveBeenCalledWith(
      'embeddings',
      expect.objectContaining({
        requestBytes: expect.any(Uint8Array),
        modelInfoBytes: expect.any(Uint8Array),
      }),
    );
    expect(getActiveBackendWorkerHost).not.toHaveBeenCalledWith('onnx');
    expect(llama.loadRequests).toEqual([]);
    expect(onnx.loadRequests).toEqual([]);
  });

  it.each([
    { backendId: 'llamacpp' as const, actual: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_ONNX },
    { backendId: 'onnx' as const, actual: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP },
  ])('reuses the actual $backendId embedding worker after a cross-framework load', async ({
    backendId, actual, catalog,
  }) => {
    const llama = fakeLifecycleRuntime([]);
    const onnx = fakeLifecycleRuntime([]);
    registerBackends(llama.module, onnx.module);
    const snapshot = modelSnapshot('portable-embedding', ModelCategory.MODEL_CATEGORY_EMBEDDING, catalog);
    installRegistrySnapshots([snapshot]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(WebModelLifecycle, 'supportsNativeLifecycle').mockReturnValue(true);
    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: snapshot.id, category: snapshot.category, framework: actual,
    })).finish();
    const embeddingBytes = EmbeddingsResult.encode(EmbeddingsResult.create({ modelId: snapshot.id })).finish();
    const host = {
      diagnostics: { executionContext: 'worker' },
      loadModel: vi.fn(async () => ({ resultBytes })),
      infer: vi.fn(async () => ({ resultBytes: embeddingBytes })),
      unloadModel: vi.fn(async () => undefined),
    } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => id === backendId ? host : null);
    await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: snapshot.id, framework: actual, backendPreferences: [actual, catalog],
    }));

    expect(WebModelLifecycle.currentModel({
      category: snapshot.category, framework: actual, includeModelMetadata: true,
    })).toMatchObject({
      modelId: snapshot.id, framework: actual, found: true,
      model: { framework: actual },
    });
    expect(WebModelLifecycle.currentModel({
      category: snapshot.category, framework: catalog, includeModelMetadata: false,
    })?.found).toBe(false);
    expect(WebModelLifecycle.modelInfoForCategory(snapshot.category!)).toMatchObject({ framework: actual });
    expect(ModelRegistry.getModel(snapshot.id)?.framework).toBe(catalog);

    await expect(Embeddings.embed('hello', snapshot.id)).resolves.toMatchObject({ modelId: snapshot.id });
    expect(host.loadModel).toHaveBeenCalledTimes(1);
    expect(host.infer).toHaveBeenCalledWith('embeddings.embed', { requestBytes: expect.any(Uint8Array) });

    await WebModelLifecycle.unloadModelAsync({ modelId: snapshot.id, unloadAll: false });
    expect(host.unloadModel).toHaveBeenCalledTimes(1);
    expect(WebModelLifecycle.currentModel({
      category: snapshot.category, framework: actual, includeModelMetadata: false,
    })?.found).toBe(false);
  });

  it.each([
    { backendId: 'llamacpp', actual: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_ONNX },
    { backendId: 'onnx', actual: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP },
  ])('reuses a main-thread $backendId embedding owner without a worker', async ({ actual, catalog }) => {
    const llama = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP });
    const onnx = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX });
    registerBackends(llama.module, onnx.module);
    const snapshot = modelSnapshot('portable-embedding', ModelCategory.MODEL_CATEGORY_EMBEDDING, catalog);
    installRegistrySnapshots([snapshot]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(WebModelLifecycle, 'supportsNativeLifecycle').mockReturnValue(true);
    vi.spyOn(EmbeddingsProtoAdapter.prototype, 'supportsLifecycleProtoEmbeddings').mockReturnValue(true);
    const embedBatch = vi.spyOn(EmbeddingsProtoAdapter.prototype, 'embedBatchLifecycle')
      .mockResolvedValue(EmbeddingsResult.create({ modelId: snapshot.id }));
    await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: snapshot.id, category: snapshot.category, framework: actual,
      backendPreferences: [actual, catalog],
    }));
    const owner = actual === InferenceFramework.INFERENCE_FRAMEWORK_ONNX ? onnx : llama;
    const other = owner === onnx ? llama : onnx;
    expect(owner.loadRequests).toHaveLength(1);

    await expect(Embeddings.embed('hello', snapshot.id)).resolves.toMatchObject({ modelId: snapshot.id });
    await expect(Embeddings.embed('again', snapshot.id)).resolves.toMatchObject({ modelId: snapshot.id });
    expect(owner.loadRequests).toHaveLength(1);
    expect(other.loadRequests).toEqual([]);
    expect(embedBatch).toHaveBeenCalledTimes(2);
  });

  it.each([
    { backendId: 'llamacpp' as const, actual: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_ONNX },
    { backendId: 'onnx' as const, actual: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      catalog: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP },
  ])('keeps a cache-miss embedding reload on the live $backendId worker', async ({
    backendId, actual, catalog,
  }) => {
    const llama = fakeLifecycleRuntime([]);
    const onnx = fakeLifecycleRuntime([]);
    registerBackends(llama.module, onnx.module);
    const category = ModelCategory.MODEL_CATEGORY_EMBEDDING;
    installRegistrySnapshots([
      modelSnapshot('first-embedding', category, catalog),
      modelSnapshot('second-embedding', category, catalog),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.spyOn(WebModelLifecycle, 'supportsNativeLifecycle').mockReturnValue(true);
    const loadModel = vi.fn(async (_modality: string, payload: { requestBytes: Uint8Array }) => {
      const request = ModelLoadRequest.decode(payload.requestBytes);
      return { resultBytes: ModelLoadResult.encode(ModelLoadResult.create({
        modelId: request.modelId, category, framework: actual,
      })).finish() };
    });
    const embeddingBytes = EmbeddingsResult.encode(EmbeddingsResult.create({
      modelId: 'second-embedding',
    })).finish();
    const host = {
      diagnostics: { executionContext: 'worker' }, loadModel,
      infer: vi.fn(async () => ({ resultBytes: embeddingBytes })),
    } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => id === backendId ? host : null);
    for (const modelId of ['first-embedding', 'second-embedding']) {
      await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
        modelId, category, framework: actual, backendPreferences: [actual, catalog],
      }));
    }
    // The category query returns the first resident entry, so ensureLoaded
    // must reload the second model while preserving its known worker route.
    expect(WebModelLifecycle.currentModel({
      category, framework: actual, includeModelMetadata: false,
    })?.modelId).toBe('first-embedding');

    await expect(Embeddings.embed('hello', 'second-embedding')).resolves.toMatchObject({
      modelId: 'second-embedding',
    });
    expect(loadModel).toHaveBeenCalledTimes(3);
    expect(ModelLoadRequest.decode(loadModel.mock.calls[2][1].requestBytes)).toMatchObject({
      modelId: 'second-embedding', framework: actual, forceReload: true,
    });
    expect(host.infer).toHaveBeenCalledWith('embeddings.embed', { requestBytes: expect.any(Uint8Array) });
    expect(llama.loadRequests).toEqual([]);
    expect(onnx.loadRequests).toEqual([]);
  });

  it.each((['sync', 'async', 'retry', 'failed'] as const).flatMap((loadPath) => [
    { loadPath, previousBackend: 'onnx' as const,
      previousFramework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      mainFramework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP },
    { loadPath, previousBackend: 'llamacpp' as const,
      previousFramework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      mainFramework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX },
  ]))('handles $previousBackend worker ownership on a $loadPath main-thread load', async ({
    loadPath, previousBackend, previousFramework, mainFramework,
  }) => {
    const llama = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      failLoadAttempts: mainFramework === InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP
        && (loadPath === 'retry' || loadPath === 'failed') ? 1 : 0,
    });
    const onnx = fakeLifecycleRuntime([], {
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      failLoadAttempts: mainFramework === InferenceFramework.INFERENCE_FRAMEWORK_ONNX
        && (loadPath === 'retry' || loadPath === 'failed') ? 1 : 0,
    });
    registerBackends(llama.module, onnx.module);
    const category = ModelCategory.MODEL_CATEGORY_EMBEDDING;
    installRegistrySnapshots([modelSnapshot('moving-embedding', category, previousFramework)]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
      modelId: 'moving-embedding', category, framework: previousFramework,
    })).finish();
    const host = { loadModel: vi.fn(async () => ({ resultBytes })) } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => id === previousBackend ? host : null);
    await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'moving-embedding', category, framework: previousFramework,
    }));
    markModelOwnedByBackendWorker('unrelated-model', previousBackend, previousFramework);
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);
    const recovery = vi.fn(async () => {
      expect(getBackendWorkerOwner('moving-embedding')).toBe(previousBackend);
      return true;
    });
    if (loadPath === 'retry') setModelLoadFailureRecovery(recovery);
    const request = ModelLoadRequest.create({
      modelId: 'moving-embedding', category, framework: mainFramework, forceReload: true,
    });

    if (loadPath === 'failed') {
      await expect(WebModelLifecycle.loadModelAsync(request)).rejects.toThrow('forced load failure');
      expect(getBackendWorkerOwner('moving-embedding')).toBe(previousBackend);
      expect(getBackendWorkerModelFramework('moving-embedding')).toBe(previousFramework);
    } else {
      const result = loadPath === 'sync'
        ? WebModelLifecycle.loadModel(request)
        : await WebModelLifecycle.loadModelAsync(request);
      expect(result?.framework).toBe(mainFramework);
      expect(getBackendWorkerOwner('moving-embedding')).toBeNull();
      expect(getBackendWorkerModelFramework('moving-embedding')).toBeUndefined();
      expect(WebModelLifecycle.currentModel({
        category, framework: mainFramework, includeModelMetadata: false,
      })).toMatchObject({ modelId: 'moving-embedding', framework: mainFramework, found: true });
    }
    expect(getBackendWorkerOwner('unrelated-model')).toBe(previousBackend);
    expect(recovery).toHaveBeenCalledTimes(loadPath === 'retry' ? 1 : 0);
    const owner = mainFramework === InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP ? llama : onnx;
    expect(owner.loadRequests).toHaveLength(loadPath === 'retry' ? 2 : 1);
  });

  it.each([
    { from: 'onnx' as const, to: 'llamacpp' as const, toPath: 'worker' },
    { from: 'onnx' as const, to: 'llamacpp' as const, toPath: 'sync' },
    { from: 'llamacpp' as const, to: 'onnx' as const, toPath: 'async' },
  ])('releases the previous $from worker copy when a $toPath load moves the model', async ({
    from, to, toPath,
  }) => {
    const llama = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP });
    const onnx = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX });
    registerBackends(llama.module, onnx.module);
    const category = ModelCategory.MODEL_CATEGORY_EMBEDDING;
    const frameworkOf = (id: 'llamacpp' | 'onnx') => (id === 'onnx'
      ? InferenceFramework.INFERENCE_FRAMEWORK_ONNX
      : InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP);
    installRegistrySnapshots([modelSnapshot('moving', category, frameworkOf(from))]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    const workerHost = (id: 'llamacpp' | 'onnx') => ({
      loadModel: vi.fn(async () => ({ resultBytes: ModelLoadResult.encode(ModelLoadResult.create({
        modelId: 'moving', category, framework: frameworkOf(id),
      })).finish() })),
      unloadModel: vi.fn(async () => undefined),
    });
    const hosts = { llamacpp: workerHost('llamacpp'), onnx: workerHost('onnx') };
    const active = new Set<'llamacpp' | 'onnx'>([from]);
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id = 'llamacpp') => (
      active.has(id) ? hosts[id] as unknown as BackendWorkerHost : null
    ));
    await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'moving', category, framework: frameworkOf(from),
    }));
    expect(getBackendWorkerOwner('moving')).toBe(from);
    if (toPath === 'worker') active.add(to);

    const request = ModelLoadRequest.create({
      modelId: 'moving', category, framework: frameworkOf(to), forceReload: true,
    });
    const result = toPath === 'sync'
      ? WebModelLifecycle.loadModel(request)
      : await WebModelLifecycle.loadModelAsync(request);
    await Promise.resolve();

    expect(result?.framework).toBe(frameworkOf(to));
    expect(hosts[from].unloadModel).toHaveBeenCalledTimes(1);
    const [modality, payload] = hosts[from].unloadModel.mock.calls[0] as unknown as [
      string, { requestBytes: Uint8Array },
    ];
    expect(modality).toBe(from === 'onnx' ? 'stt' : 'llm');
    expect(ModelUnloadRequest.decode(payload.requestBytes)).toMatchObject({
      modelId: 'moving', unloadAll: false,
    });
    expect(getBackendWorkerOwner('moving')).toBe(toPath === 'worker' ? to : null);
  });

  it('releases the main-thread copy when a model moves into a BackendWorker', async () => {
    const llama = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP });
    const onnx = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX });
    registerBackends(llama.module, onnx.module);
    const category = ModelCategory.MODEL_CATEGORY_EMBEDDING;
    installRegistrySnapshots([
      modelSnapshot('moving', category, InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP),
    ]);
    vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
    vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);
    await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'moving', category, framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
    }));
    expect(llama.loadedModelIds()).toEqual(['moving']);

    const host = {
      loadModel: vi.fn(async () => ({ resultBytes: ModelLoadResult.encode(ModelLoadResult.create({
        modelId: 'moving', category, framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      })).finish() })),
    } as unknown as BackendWorkerHost;
    vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => id === 'onnx' ? host : null);
    await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
      modelId: 'moving', category, framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
    }));

    expect(llama.unloadRequests).toEqual([
      expect.objectContaining({ modelId: 'moving', unloadAll: false }),
    ]);
    expect(llama.loadedModelIds()).toEqual([]);
    expect(getBackendWorkerOwner('moving')).toBe('onnx');
  });

  describe('previous-owner unload serialization', () => {
    const category = ModelCategory.MODEL_CATEGORY_EMBEDDING;
    const frameworkOf = (id: 'llamacpp' | 'onnx') => (id === 'onnx'
      ? InferenceFramework.INFERENCE_FRAMEWORK_ONNX
      : InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP);

    function setup(unloadOnnx: () => Promise<void>, ids: string[] = ['moving']) {
      const llama = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP });
      const onnx = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX });
      registerBackends(llama.module, onnx.module);
      installRegistrySnapshots(ids.map((id) => modelSnapshot(id, category, InferenceFramework.INFERENCE_FRAMEWORK_ONNX)));
      vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
      const events: string[] = [];
      const waiters: Array<{ event: string; count: number; resolve: () => void }> = [];
      const countOf = (event: string) => events.filter((e) => e === event).length;
      const record = (event: string) => {
        events.push(event);
        for (const w of [...waiters]) {
          if (countOf(w.event) >= w.count) {
            waiters.splice(waiters.indexOf(w), 1);
            w.resolve();
          }
        }
      };
      // Resolves once `event` has been recorded `count` times (no timers).
      const waitForEvent = (event: string, count = 1) => new Promise<void>((resolve) => {
        if (countOf(event) >= count) resolve();
        else waiters.push({ event, count, resolve });
      });
      const workerHost = (id: 'llamacpp' | 'onnx') => ({
        loadModel: vi.fn(async () => {
          record(`load:${id}`);
          return { resultBytes: ModelLoadResult.encode(ModelLoadResult.create({
            modelId: 'moving', category, framework: frameworkOf(id),
          })).finish() };
        }),
        unloadModel: vi.fn(async () => {
          record(`unload-start:${id}`);
          if (id === 'onnx') await unloadOnnx();
          record(`unload-end:${id}`);
        }),
      });
      const hosts = { llamacpp: workerHost('llamacpp'), onnx: workerHost('onnx') };
      vi.mocked(getActiveBackendWorkerHost).mockImplementation((id = 'llamacpp') => (
        hosts[id] as unknown as BackendWorkerHost
      ));
      const load = (to: 'llamacpp' | 'onnx', modelId = 'moving') => WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
        modelId, category, framework: frameworkOf(to), forceReload: true,
      }));
      return { events, load, waitForEvent };
    }

    /**
     * Unloads that stay suspended until released. `releaseAll` also lets
     * unloads that start afterwards finish at once, so cleanup can drain a queue.
     */
    function gatedUnloads() {
      const gates: Array<() => void> = [];
      let open = false;
      return {
        unload: () => new Promise<void>((resolve) => {
          if (open) resolve();
          else gates.push(resolve);
        }),
        releaseNext: () => gates.shift()!(),
        releaseAll: () => {
          open = true;
          for (const release of gates.splice(0)) release();
        },
      };
    }

    it('waits for a pending previous-owner unload before reloading onto that worker', async () => {
      const unloads = gatedUnloads();
      const { events, load, waitForEvent } = setup(unloads.unload);
      let back: Promise<unknown> | undefined;
      try {
        await load('onnx');
        await load('llamacpp'); // moves onnx -> llamacpp; onnx unload now suspended
        await waitForEvent('unload-start:onnx');

        // Encoding the model info is the last step before the load gate.
        const encode = ModelInfo.encode;
        let reachGate!: () => void;
        const atGate = new Promise<void>((resolve) => { reachGate = resolve; });
        vi.spyOn(ModelInfo, 'encode').mockImplementation((...args) => {
          reachGate();
          return encode(...args);
        });

        back = load('onnx'); // M1 -> M2 -> M1 while the unload is still running
        await atGate;
        // One more turn: an ungated load would have called the worker by now.
        await Promise.resolve();
        expect(events).not.toContain('unload-end:onnx');
        expect(events.filter((event) => event === 'load:onnx')).toHaveLength(1);

        unloads.releaseNext();
        await back;
        expect(events.indexOf('unload-end:onnx')).toBeLessThan(events.lastIndexOf('load:onnx'));
        expect(events.filter((event) => event === 'load:onnx')).toHaveLength(2);
        expect(getBackendWorkerOwner('moving')).toBe('onnx');
      } finally {
        unloads.releaseAll();
        // A new onnx load waits for the whole queue, so no release outlives the test.
        await Promise.allSettled([back, load('onnx')]);
      }
    });

    it('rejects the load when the worker host is unregistered during the release wait', async () => {
      const unloads = gatedUnloads();
      const { events, load, waitForEvent } = setup(unloads.unload);
      let back: Promise<unknown> | undefined;
      try {
        await load('onnx');
        await load('llamacpp'); // onnx unload now suspended
        await waitForEvent('unload-start:onnx');
        const onnxHost = vi.mocked(getActiveBackendWorkerHost)('onnx');

        const encode = ModelInfo.encode;
        let reachGate!: () => void;
        const atGate = new Promise<void>((resolve) => { reachGate = resolve; });
        vi.spyOn(ModelInfo, 'encode').mockImplementation((...args) => {
          reachGate();
          return encode(...args);
        });
        back = load('onnx');
        const settled = expect(back).rejects.toThrow(/changed or was unregistered/);
        await atGate;
        // ONNX.unregister() runs while the load waits for the release.
        vi.mocked(getActiveBackendWorkerHost).mockImplementation((id = 'llamacpp') => (
          id === 'onnx' ? null : onnxHost
        ));
        unloads.releaseNext();
        await settled;
        expect(events.filter((e) => e === 'load:onnx')).toHaveLength(1); // initial only
      } finally {
        unloads.releaseAll();
        await Promise.allSettled([back]);
      }
    });

    it('queues consecutive releases on the same owner and waits for the whole queue', async () => {
      const unloads = gatedUnloads();
      const { events, load, waitForEvent } = setup(unloads.unload, ['moving', 'other']);
      let back: Promise<unknown> | undefined;
      try {
        await load('onnx', 'moving');
        await load('onnx', 'other');
        await load('llamacpp', 'moving'); // onnx release #1 suspended
        await load('llamacpp', 'other');  // onnx release #2 queued behind #1
        await waitForEvent('unload-start:onnx');
        expect(events.filter((e) => e === 'unload-start:onnx')).toHaveLength(1);

        back = load('onnx', 'moving'); // must wait for the whole queue
        unloads.releaseNext(); // finish release #1
        await waitForEvent('unload-start:onnx', 2);
        // second unload starts only after the first ended
        expect(events.filter((e) => e === 'unload-start:onnx')).toHaveLength(2);
        expect(events.indexOf('unload-end:onnx')).toBeLessThan(events.lastIndexOf('unload-start:onnx'));
        expect(events.filter((e) => e === 'load:onnx')).toHaveLength(2); // initial two only

        unloads.releaseNext(); // finish release #2
        await back;
        expect(events.filter((e) => e === 'load:onnx')).toHaveLength(3);
        expect(events.lastIndexOf('unload-end:onnx')).toBeLessThan(events.lastIndexOf('load:onnx'));
      } finally {
        unloads.releaseAll();
        // A new onnx load waits for the whole queue, so no release outlives the test.
        await Promise.allSettled([back, load('onnx')]);
      }
    });

    it('rejects a synchronous load while the target module has a pending release', async () => {
      let finish!: () => void;
      const llama = fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP });
      registerBackends(llama.module, fakeLifecycleRuntime([], { framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX }).module);
      installRegistrySnapshots([modelSnapshot('moving', category, InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP)]);
      vi.spyOn(ModelRegistry, 'registerModel').mockReturnValue(true);
      vi.mocked(getActiveBackendWorkerHost).mockReturnValue(null);
      const req = ModelLoadRequest.create({
        modelId: 'moving', category, framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP, forceReload: true,
      });
      await WebModelLifecycle.loadModelAsync(req);
      const gate = new Promise<void>((resolve) => { finish = resolve; });
      const unload = vi.spyOn(ModelLifecycleAdapter.prototype, 'unloadAsync').mockImplementation(async () => { await gate; return null as never; });
      const host = {
        loadModel: vi.fn(async () => ({ resultBytes: ModelLoadResult.encode(ModelLoadResult.create({
          modelId: 'moving', category, framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
        })).finish() })),
        unloadModel: vi.fn(async () => {}),
      } as unknown as BackendWorkerHost;
      vi.mocked(getActiveBackendWorkerHost).mockImplementation((id) => id === 'onnx' ? host : null);
      await WebModelLifecycle.loadModelAsync(ModelLoadRequest.create({
        modelId: 'moving', category, framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      }));
      try {
        expect(unload).toHaveBeenCalled();
        expect(() => WebModelLifecycle.loadModel(req)).toThrow(/previous model unload/);
      } finally {
        finish();
        // An async load waits for the pending release, so none outlives the test.
        await WebModelLifecycle.loadModelAsync(req);
      }
    });

    it('still loads when the pending previous-owner unload fails', async () => {
      const { events, load } = setup(async () => { throw new Error('unload failed'); });
      await load('onnx');
      await load('llamacpp');
      expect(events).toContain('unload-start:onnx');
      await expect(load('onnx')).resolves.toMatchObject({ framework: frameworkOf('onnx') });
      expect(events.filter((event) => event === 'load:onnx')).toHaveLength(2);
      expect(getBackendWorkerOwner('moving')).toBe('onnx');
    });
  });

  it('routes framework-scoped current-model queries to the owning WASM', () => {
    const llama = fakeLifecycleRuntime([
      { id: 'llama-embed', category: ModelCategory.MODEL_CATEGORY_EMBEDDING },
    ]);
    const onnx = fakeLifecycleRuntime([
      { id: 'onnx-embed', category: ModelCategory.MODEL_CATEGORY_EMBEDDING },
    ]);
    registerBackends(llama.module, onnx.module);

    expect(WebModelLifecycle.currentModel({
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      includeModelMetadata: false,
    })?.modelId).toBe('llama-embed');
    expect(WebModelLifecycle.currentModel({
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      includeModelMetadata: false,
    })?.modelId).toBe('onnx-embed');
  });

  it('routes model-id unloads to the framework owner while sibling models stay loaded', async () => {
    const llama = fakeLifecycleRuntime([
      { id: 'llama-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    const onnx = fakeLifecycleRuntime([
      { id: 'sherpa-stt', category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION },
    ]);
    registerBackends(llama.module, onnx.module);
    installRegistrySnapshots([
      modelSnapshot(
        'llama-chat',
        ModelCategory.MODEL_CATEGORY_LANGUAGE,
        InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      ),
      modelSnapshot(
        'sherpa-stt',
        ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
        InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
      ),
    ]);

    await expect(WebModelLifecycle.unloadModelAsync({
      modelId: 'llama-chat',
      unloadAll: false,
    })).resolves.toMatchObject({
      error: undefined,
      unloadedModelIds: ['llama-chat'],
    });

    expect(llama.unloadRequests).toHaveLength(1);
    expect(onnx.unloadRequests).toHaveLength(0);
    expect(llama.loadedModelIds()).toEqual([]);
    expect(onnx.loadedModelIds()).toEqual(['sherpa-stt']);

    await expect(WebModelLifecycle.unloadModelAsync({
      modelId: 'sherpa-stt',
      unloadAll: false,
    })).resolves.toMatchObject({
      error: undefined,
      unloadedModelIds: ['sherpa-stt'],
    });
    expect(onnx.unloadRequests).toHaveLength(1);
    expect(onnx.loadedModelIds()).toEqual([]);
  });

  it('fans an unscoped unload-all across modules and returns one deterministic result', async () => {
    const llama = fakeLifecycleRuntime([
      { id: 'z-llama', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    const onnx = fakeLifecycleRuntime([
      { id: 'a-stt', category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION },
      { id: 'm-tts', category: ModelCategory.MODEL_CATEGORY_SPEECH_SYNTHESIS },
    ]);
    // Reverse registration demonstrates that aggregation does not expose
    // backend registration order through the public result.
    registerBackends(llama.module, onnx.module, true);
    vi.spyOn(ModelRegistry, 'getModel').mockReturnValue(null);

    const result = await WebModelLifecycle.unloadModelAsync({
      modelId: '',
      unloadAll: true,
    });

    expect(result).toEqual({
      unloadedModelIds: ['a-stt', 'm-tts', 'z-llama'],
      error: undefined,
      unloadedAtUnixMs: 1,
      warnings: [],
    });
    expect(llama.unloadRequests).toHaveLength(1);
    expect(onnx.unloadRequests).toHaveLength(1);
    expect(llama.loadedModelIds()).toEqual([]);
    expect(onnx.loadedModelIds()).toEqual([]);
  });

  it('unloads embeddings across modules without tearing down other modalities', async () => {
    const llama = fakeLifecycleRuntime([
      { id: 'llama-embed', category: ModelCategory.MODEL_CATEGORY_EMBEDDING },
      { id: 'llama-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    const onnx = fakeLifecycleRuntime([
      { id: 'onnx-embed', category: ModelCategory.MODEL_CATEGORY_EMBEDDING },
      { id: 'sherpa-stt', category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION },
    ]);
    registerBackends(llama.module, onnx.module);
    vi.spyOn(WebModelLifecycle, 'supportsNativeLifecycle').mockReturnValue(true);

    await expect(Embeddings.unload()).resolves.toBeUndefined();

    expect(llama.unloadRequests).toHaveLength(1);
    expect(onnx.unloadRequests).toHaveLength(1);
    expect(llama.unloadRequests[0]).toMatchObject({
      modelId: '',
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      unloadAll: false,
    });
    expect(onnx.unloadRequests[0]).toMatchObject({
      modelId: '',
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      unloadAll: false,
    });
    expect(llama.loadedModelIds()).toEqual(['llama-chat']);
    expect(onnx.loadedModelIds()).toEqual(['sherpa-stt']);
  });

  it('fans unknown-model unloads and reset across every initialized module', () => {
    const llama = fakeLifecycleRuntime([
      { id: 'llama-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    const onnx = fakeLifecycleRuntime([
      { id: 'sherpa-stt', category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION },
    ]);
    registerBackends(llama.module, onnx.module);
    vi.spyOn(ModelRegistry, 'getModel').mockReturnValue(null);

    const missing = WebModelLifecycle.unloadModel({
      modelId: 'not-registered',
      unloadAll: false,
    });
    expect(missing).toMatchObject({ unloadedModelIds: [] });
    expect(missing?.error).toBeDefined();
    expect(llama.unloadRequests).toHaveLength(1);
    expect(onnx.unloadRequests).toHaveLength(1);

    expect(WebModelLifecycle.reset()).toBe(true);
    expect(llama.resetCalls()).toBe(1);
    expect(onnx.resetCalls()).toBe(1);
    expect(llama.loadedModelIds()).toEqual([]);
    expect(onnx.loadedModelIds()).toEqual([]);
  });

  it('continues fan-out cleanup after one module throws', () => {
    const llama = fakeLifecycleRuntime(
      [{ id: 'llama-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE }],
      { throwOnUnload: true, throwOnReset: true },
    );
    const onnx = fakeLifecycleRuntime([
      { id: 'sherpa-stt', category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION },
    ]);
    registerBackends(llama.module, onnx.module);
    vi.spyOn(ModelRegistry, 'getModel').mockReturnValue(null);

    expect(() => WebModelLifecycle.unloadAllModels()).toThrow('forced unload failure');
    expect(onnx.unloadRequests).toHaveLength(1);
    expect(onnx.loadedModelIds()).toEqual([]);

    expect(WebModelLifecycle.reset()).toBe(false);
    expect(llama.resetCalls()).toBe(1);
    expect(onnx.resetCalls()).toBe(1);
  });

  it('cleans up a demoted module but does not report its model as current', () => {
    const demoted = fakeLifecycleRuntime([
      { id: 'demoted-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    const owner = fakeLifecycleRuntime([]);
    // Last-writer-wins: the second registration takes every capability slot,
    // but the first module stays registered and keeps its loaded model.
    registerDuplicateLlamaBackends(demoted.module, owner.module);
    vi.spyOn(ModelRegistry, 'getModel').mockReturnValue(null);

    // Generation runs in the capability owner, which does not hold the model,
    // so reporting it would make the load prerequisite skip the load.
    expect(WebModelLifecycle.currentModel({
      category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
      includeModelMetadata: false,
    })?.found).toBeFalsy();

    WebModelLifecycle.unloadModel({ modelId: 'not-registered', unloadAll: false });
    expect(demoted.unloadRequests).toHaveLength(1);
    expect(owner.unloadRequests).toHaveLength(1);

    expect(WebModelLifecycle.reset()).toBe(true);
    expect(demoted.resetCalls()).toBe(1);
    expect(owner.resetCalls()).toBe(1);
    expect(demoted.loadedModelIds()).toEqual([]);
  });

  it('prefers the capability owner when a demoted module also reports a current model', () => {
    const demoted = fakeLifecycleRuntime([
      { id: 'demoted-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    const owner = fakeLifecycleRuntime([
      { id: 'owner-chat', category: ModelCategory.MODEL_CATEGORY_LANGUAGE },
    ]);
    registerDuplicateLlamaBackends(demoted.module, owner.module);

    expect(WebModelLifecycle.currentModel({
      category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
      includeModelMetadata: false,
    })?.modelId).toBe('owner-chat');
  });
});

function registerDuplicateLlamaBackends(
  first: EmscriptenRunanywhereModule,
  second: EmscriptenRunanywhereModule,
): void {
  const capabilities = ['llm', 'vlm', 'embedding', 'tool-calling'] as const;
  registerWasmModule(capabilities, first, ['llamacpp']);
  registerWasmModule(capabilities, second, ['llamacpp']);
}

function registerBackends(
  llama: EmscriptenRunanywhereModule,
  onnx: EmscriptenRunanywhereModule,
  reverse = false,
): void {
  const registrations = reverse
    ? [
        { capabilities: ['stt', 'tts', 'vad', 'embedding', 'voice-agent'] as const, module: onnx, frameworks: ['onnx', 'sherpa'] },
        { capabilities: ['llm', 'vlm', 'embedding', 'tool-calling'] as const, module: llama, frameworks: ['llamacpp'] },
      ]
    : [
        { capabilities: ['llm', 'vlm', 'embedding', 'tool-calling'] as const, module: llama, frameworks: ['llamacpp'] },
        { capabilities: ['stt', 'tts', 'vad', 'embedding', 'voice-agent'] as const, module: onnx, frameworks: ['onnx', 'sherpa'] },
      ];
  for (const registration of registrations) {
    registerWasmModule(
      registration.capabilities,
      registration.module,
      registration.frameworks,
    );
  }
}

function installRegistrySnapshots(models: readonly ProtoModelInfo[]): void {
  const byId = new Map(models.map((model) => [model.id, model]));
  vi.spyOn(ModelRegistry, 'getModel').mockImplementation((modelId) => byId.get(modelId) ?? null);
}

function modelSnapshot(
  id: string,
  category: ModelCategory,
  framework: InferenceFramework,
): ProtoModelInfo {
  return ModelInfo.create({ id, name: id, category, framework });
}

function fakeLifecycleRuntime(
  initialModels: readonly LoadedModelSeed[],
  options: FakeLifecycleOptions = {},
): FakeLifecycleRuntime {
  const memory = new ArrayBuffer(1024 * 1024);
  const heapU8 = new Uint8Array(memory);
  const heap32 = new Int32Array(memory);
  const heapU32 = new Uint32Array(memory);
  const loaded = new Map(initialModels.map((model) => [model.id, model.category]));
  const loadRequests: ProtoModelLoadRequest[] = [];
  const unloadRequests: ProtoModelUnloadRequest[] = [];
  let nextPointer = 64;
  let resetCount = 0;
  let remainingLoadFailures = options.failLoadAttempts ?? 0;

  const allocate = (size: number): number => {
    const pointer = nextPointer;
    nextPointer += (Math.max(size, 1) + 7) & ~7;
    if (nextPointer >= memory.byteLength) throw new Error('fake WASM heap exhausted');
    return pointer;
  };

  const writeResult = (outResult: number, resultBytes: Uint8Array): void => {
    const dataPointer = allocate(resultBytes.length);
    heapU8.set(resultBytes, dataPointer);
    heapU32[outResult >>> 2] = dataPointer;
    heapU32[(outResult + 4) >>> 2] = resultBytes.length;
    heap32[(outResult + 8) >>> 2] = 0;
    heapU32[(outResult + 12) >>> 2] = 0;
  };

  const module: Partial<EmscriptenRunanywhereModule> = {
    HEAPU8: heapU8,
    HEAP32: heap32,
    HEAPU32: heapU32,
    addFunction: () => 1,
    removeFunction: () => undefined,
    _malloc: allocate,
    _free: () => undefined,
    UTF8ToString: (pointer) => {
      let end = pointer;
      while (heapU8[end] !== 0) end += 1;
      return new TextDecoder().decode(heapU8.subarray(pointer, end));
    },
    stringToUTF8: (value, pointer, maxBytesToWrite) => {
      const bytes = new TextEncoder().encode(value);
      const written = Math.min(bytes.length, Math.max(0, maxBytesToWrite - 1));
      heapU8.set(bytes.subarray(0, written), pointer);
      heapU8[pointer + written] = 0;
      return written;
    },
    lengthBytesUTF8: (value) => new TextEncoder().encode(value).length,
    getValue: (pointer) => heap32[pointer >>> 2] ?? 0,
    setValue: (pointer, value) => {
      heap32[pointer >>> 2] = value;
    },
    _rac_voice_agent_set_proto_callback: () => 0,
    _rac_llm_set_stream_proto_callback: () => 0,
    _rac_llm_unset_stream_proto_callback: () => 0,
    _rac_wasm_sizeof_proto_buffer: () => 16,
    _rac_wasm_offsetof_proto_buffer_data: () => 0,
    _rac_wasm_offsetof_proto_buffer_size: () => 4,
    _rac_wasm_offsetof_proto_buffer_status: () => 8,
    _rac_wasm_offsetof_proto_buffer_error_message: () => 12,
    _rac_proto_buffer_init: (bufferPointer) => {
      heapU32.fill(0, bufferPointer >>> 2, (bufferPointer >>> 2) + 4);
    },
    _rac_proto_buffer_free: () => undefined,
    _rac_get_model_registry: () => 1,
    _rac_embeddings_embed_batch_lifecycle_proto: () => {
      throw new Error('worker embedding must not fall back to the main-thread WASM');
    },
    _rac_model_lifecycle_load_proto: (_registry, requestPointer, requestSize, outResult) => {
      const request = ModelLoadRequest.decode(
        heapU8.slice(requestPointer, requestPointer + requestSize),
      );
      loadRequests.push(request);
      if (remainingLoadFailures > 0) {
        remainingLoadFailures -= 1;
        throw new Error('forced load failure');
      }
      loaded.set(request.modelId, request.category ?? ModelCategory.MODEL_CATEGORY_UNSPECIFIED);
      const resultBytes = ModelLoadResult.encode(ModelLoadResult.create({
        modelId: request.modelId,
        category: request.category ?? ModelCategory.MODEL_CATEGORY_UNSPECIFIED,
        framework: options.framework ?? InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN,
        resolvedPath: '',
        resolvedArtifacts: [],
        loadedAtUnixMs: 1,
        warnings: [],
        alreadyLoaded: false,
      })).finish();
      writeResult(outResult, resultBytes);
      return 0;
    },
    _rac_model_lifecycle_current_model_proto: (requestPointer, requestSize, outResult) => {
      const request: ProtoCurrentModelRequest = CurrentModelRequest.decode(
        heapU8.slice(requestPointer, requestPointer + requestSize),
      );
      const match = Array.from(loaded).find(([, category]) => (
        request.category === undefined || request.category === category
      ));
      // `CurrentModelResult.errorMessage` was deleted outright -- `error?: SDKError` replaced it.
      const resultBytes = CurrentModelResult.encode(CurrentModelResult.create({
        modelId: match?.[0] ?? '',
        found: Boolean(match),
        category: match?.[1] ?? ModelCategory.MODEL_CATEGORY_UNSPECIFIED,
        framework: request.framework ?? InferenceFramework.INFERENCE_FRAMEWORK_UNKNOWN,
        resolvedPath: '',
        resolvedArtifacts: [],
      })).finish();
      writeResult(outResult, resultBytes);
      return 0;
    },
    _rac_model_lifecycle_unload_proto: (requestPointer, requestSize, outResult) => {
      if (options.throwOnUnload) throw new Error('forced unload failure');
      const request = ModelUnloadRequest.decode(
        heapU8.slice(requestPointer, requestPointer + requestSize),
      );
      unloadRequests.push(request);
      const unloadedModelIds: string[] = [];
      for (const [modelId, category] of loaded) {
        if (
          request.unloadAll
          || (request.modelId.length > 0 && request.modelId === modelId)
          || (request.category !== undefined && request.category === category)
        ) {
          loaded.delete(modelId);
          unloadedModelIds.push(modelId);
        }
      }
      unloadedModelIds.sort((left, right) => left.localeCompare(right));
      const resultBytes = ModelUnloadResult.encode(ModelUnloadResult.create({
        unloadedModelIds,
        error: unloadedModelIds.length > 0
          ? undefined
          : SDKError.create({ message: 'no loaded model matched unload request' }),
        unloadedAtUnixMs: 1,
        warnings: [],
      })).finish();
      writeResult(outResult, resultBytes);
      return 0;
    },
    _rac_model_lifecycle_reset: () => {
      resetCount += 1;
      if (options.throwOnReset) throw new Error('forced reset failure');
      loaded.clear();
    },
  };

  return {
    module: module as EmscriptenRunanywhereModule,
    loadRequests,
    unloadRequests,
    loadedModelIds: () => Array.from(loaded.keys()).sort((left, right) => left.localeCompare(right)),
    resetCalls: () => resetCount,
  };
}

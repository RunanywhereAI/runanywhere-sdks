import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import type { EmscriptenRunanywhereModule } from '@runanywhere/web/backend';
import {
  completeNativePhase1ForModule,
  modalityModuleFor,
  registerWasmModule,
  unregisterWasmModule,
} from '@runanywhere/web/backend';
import {
  getModuleForCapability,
  ModelLifecycleAdapter,
  ModelRegistryAdapter,
} from '@runanywhere/web/internal';
import { SherpaONNXBridge } from '../../../src/Foundation/SherpaONNXBridge.js';
import { ONNX } from '../../../src/ONNX.js';

vi.mock('@runanywhere/web/backend', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@runanywhere/web/backend')>();
  return {
    ...actual,
    PlatformAdapter: class {
      register() {}
      getAdapterPtr() { return 8; }
      cleanup = vi.fn();
    },
    completeNativePhase1ForModule: vi.fn(async () => {}),
    missingSpeechBackendExports: () => [],
    registerRAGProvider: vi.fn(),
    registerVoiceAgentProvider: vi.fn(),
  };
});

function gate() {
  let release!: () => void;
  const promise = new Promise<void>((resolve) => { release = resolve; });
  return { promise, release };
}

function moduleFixture() {
  return {
    HEAPU8: new Uint8Array(64),
    lengthBytesUTF8: (text: string) => text.length,
    stringToUTF8: vi.fn(),
    _rac_get_model_registry: () => 0,
    _rac_model_registry_refresh_proto: () => 0,
    _rac_model_registry_register_proto: () => 0,
    _rac_model_registry_update_proto: () => 0,
    _rac_model_registry_update_download_status: () => 0,
    _rac_model_registry_get_proto: () => 0,
    _rac_model_registry_list_proto: () => 0,
    _rac_model_registry_query_proto: () => 0,
    _rac_model_registry_list_downloaded_proto: () => 0,
    _rac_model_registry_remove_proto: () => 0,
    _rac_model_registry_import_proto: () => 0,
    _rac_model_registry_proto_free: () => {},
    _malloc: vi.fn(() => 16),
    _free: vi.fn(),
    setValue: vi.fn(),
    _rac_wasm_sizeof_config: () => 8,
    _rac_wasm_offsetof_config_platform_adapter: () => 0,
    _rac_init: vi.fn(() => 0),
    _rac_shutdown: vi.fn(),
    _rac_backend_onnx_register: vi.fn(() => 0),
    _rac_backend_sherpa_register: vi.fn(() => 0),
    _rac_backend_onnx_unregister: vi.fn(() => 0),
    _rac_backend_sherpa_unregister: vi.fn(() => 0),
  };
}

type LoadableBridge = {
  _loadCommonsModule(): Promise<EmscriptenRunanywhereModule>;
};

const phases = ['module', 'init', 'phase1', 'onnx', 'sherpa'] as const;

describe('SherpaONNXBridge pending loads', () => {
  beforeEach(() => {
    ONNX.unregister();
    vi.mocked(completeNativePhase1ForModule).mockResolvedValue(undefined);
  });

  afterEach(() => {
    ONNX.unregister();
    vi.restoreAllMocks();
  });

  it.each(phases)('unregister during %s abandons only the stale module', async (phase) => {
    const bridge = SherpaONNXBridge.shared;
    const module = moduleFixture();
    const waiting = gate();
    const entered = gate();
    const pause = async () => { entered.release(); await waiting.promise; return 0; };
    const loader = vi.spyOn(bridge as unknown as LoadableBridge, '_loadCommonsModule')
      .mockImplementation(async () => {
        if (phase === 'module') await pause();
        return module as unknown as EmscriptenRunanywhereModule;
      });
    if (phase === 'phase1') vi.mocked(completeNativePhase1ForModule).mockImplementation(async () => { await pause(); });
    if (phase === 'init' || phase === 'onnx' || phase === 'sherpa') {
      const name = phase === 'init' ? 'rac_init' : `rac_backend_${phase}_register`;
      Object.assign(module, { ccall: (fn: string) => fn === name ? pause() : 0 });
    }
    const stale = ONNX.register({ preferBackendWorker: false }).catch((error: unknown) => error);
    try {
      await entered.promise;
      ONNX.unregister();
      waiting.release();
      expect(await stale).toEqual(expect.objectContaining({ message: expect.stringContaining('superseded') }));
      expect(ONNX.isRegistered).toBe(false);
      expect(ONNX.registrationState).toBe('unregistered');
      expect(bridge.isLoaded).toBe(false);
      expect(modalityModuleFor('stt')).toBeNull();
      if (phase !== 'module') expect(module._rac_shutdown).toHaveBeenCalledTimes(1);
      if (phase === 'onnx' || phase === 'sherpa') expect(module._rac_backend_onnx_unregister).toHaveBeenCalledTimes(1);
      if (phase === 'sherpa') expect(module._rac_backend_sherpa_unregister).toHaveBeenCalledTimes(1);
      expect(loader).toHaveBeenCalledTimes(1);
    } finally {
      waiting.release();
      await stale;
    }
  });

  it.each(['resolve', 'reject'] as const)('stale module %s does not tear down a loaded successor', async (outcome) => {
    const bridge = SherpaONNXBridge.shared;
    const old = moduleFixture();
    const successor = moduleFixture();
    const llmOwner = moduleFixture();
    registerWasmModule(['llm'], llmOwner as unknown as EmscriptenRunanywhereModule, ['llamacpp']);

    const waiting = gate();
    vi.spyOn(bridge as unknown as LoadableBridge, '_loadCommonsModule')
      .mockResolvedValueOnce(old as unknown as EmscriptenRunanywhereModule)
      .mockResolvedValue(successor as unknown as EmscriptenRunanywhereModule);
    const entered = gate();
    vi.mocked(completeNativePhase1ForModule).mockImplementationOnce(async () => {
      entered.release();
      await waiting.promise;
      if (outcome === 'reject') throw new Error('stale load failed');
    });
    const stale = ONNX.register({ preferBackendWorker: false }).catch((error: unknown) => error);
    try {
      await entered.promise;
      ONNX.unregister();
      await ONNX.register({ preferBackendWorker: false });
      waiting.release();
      expect(await stale).toEqual(expect.objectContaining({ message: expect.stringContaining(outcome === 'reject' ? 'stale load failed' : 'superseded') }));
      expect(ONNX.registrationState).toBe('registered');
      expect(ONNX.isRegistered).toBe(true);
      expect(modalityModuleFor('stt')).toBe(successor);
      expect(ModelLifecycleAdapter.tryDefault()?.boundModule).toBe(successor);
      expect(ModelRegistryAdapter.tryDefault()?.boundModule).toBe(successor);
      expect(old._rac_shutdown).toHaveBeenCalledTimes(1);
      expect(successor._rac_shutdown).not.toHaveBeenCalled();
    } finally {
      waiting.release();
      await stale;
      unregisterWasmModule(llmOwner as unknown as EmscriptenRunanywhereModule);
    }
  });

  it('a failed registry publication releases its partial capability and framework ownership', async () => {
    const { _rac_model_registry_register_proto: _missingExport, ...module } = moduleFixture();
    const llmOwner = moduleFixture();
    const loaded = module as unknown as EmscriptenRunanywhereModule;
    const sibling = llmOwner as unknown as EmscriptenRunanywhereModule;
    registerWasmModule(['llm'], sibling, ['llamacpp']);
    vi.spyOn(SherpaONNXBridge.shared as unknown as LoadableBridge, '_loadCommonsModule')
      .mockResolvedValue(loaded);
    try {
      await expect(ONNX.register({ preferBackendWorker: false })).rejects.toThrow('missing required model-registry exports');
      expect(ONNX.registrationState).toBe('failed');
      expect(ONNX.isRegistered).toBe(false);
      expect(SherpaONNXBridge.shared.isLoaded).toBe(false);
      expect(module._rac_backend_sherpa_unregister).toHaveBeenCalledTimes(1);
      expect(module._rac_backend_onnx_unregister).toHaveBeenCalledTimes(1);
      expect(module._rac_shutdown).toHaveBeenCalledTimes(1);
      expect(getModuleForCapability('stt')).toBeNull();
      expect(getModuleForCapability('embedding')).toBeNull();
      expect(ModelLifecycleAdapter.moduleForFramework('onnx')).toBeNull();
      expect(ModelLifecycleAdapter.moduleForFramework('sherpa')).toBeNull();
      expect(getModuleForCapability('llm')).toBe(sibling);
      expect(ModelLifecycleAdapter.moduleForFramework('llamacpp')).toBe(sibling);
      expect(ModelLifecycleAdapter.tryDefault()?.boundModule).toBe(sibling);
      expect(ModelRegistryAdapter.tryDefault()?.boundModule).toBe(sibling);
      expect(llmOwner._rac_shutdown).not.toHaveBeenCalled();
    } finally {
      unregisterWasmModule(loaded);
      unregisterWasmModule(sibling);
    }
  });

  it('a stale completion keeps the successor loading promise shared', async () => {
    const bridge = SherpaONNXBridge.shared;
    const old = moduleFixture();
    const successor = moduleFixture();
    const oldGate = gate();
    const newGate = gate();
    const loader = vi.spyOn(bridge as unknown as LoadableBridge, '_loadCommonsModule')
      .mockImplementationOnce(async () => {
        await oldGate.promise;
        return old as unknown as EmscriptenRunanywhereModule;
      })
      .mockImplementation(async () => {
        await newGate.promise;
        return successor as unknown as EmscriptenRunanywhereModule;
      });
    const stale = ONNX.register({ preferBackendWorker: false }).catch((error: unknown) => error);
    ONNX.unregister();
    const current = ONNX.register({ preferBackendWorker: false });
    try {
      oldGate.release();
      await stale;
      const shared = bridge.ensureLoaded();
      newGate.release();
      await Promise.all([current, shared]);
      expect(loader).toHaveBeenCalledTimes(2);
      expect(ONNX.isRegistered).toBe(true);
      expect(modalityModuleFor('stt')).toBe(successor);
    } finally {
      oldGate.release();
      newGate.release();
      await Promise.allSettled([stale, current]);
    }
  });

  it('overlapping register calls share a current bridge load without stale cleanup', async () => {
    const bridge = SherpaONNXBridge.shared;
    const module = moduleFixture();
    const waiting = gate();
    const loader = vi.spyOn(bridge as unknown as LoadableBridge, '_loadCommonsModule')
      .mockImplementation(async () => {
        await waiting.promise;
        return module as unknown as EmscriptenRunanywhereModule;
      });
    const stale = ONNX.register({ preferBackendWorker: false }).catch((error: unknown) => error);
    const current = ONNX.register({ preferBackendWorker: false });
    waiting.release();
    expect(await stale).toBeInstanceOf(Error);
    await current;
    expect(loader).toHaveBeenCalledTimes(1);
    expect(ONNX.isRegistered).toBe(true);
    expect(ONNX.registrationState).toBe('registered');
    expect(modalityModuleFor('stt')).toBe(module);
    expect(module._rac_shutdown).not.toHaveBeenCalled();
  });
});

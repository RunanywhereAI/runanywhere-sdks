import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';

import type * as BackendModule from '@runanywhere/web/backend';
import {
  ProtoErrorCode,
  SDKException,
  getActiveBackendWorkerHost,
  runBackendWorker,
  type BackendWorkerFactory,
  type BackendWorkerScope,
} from '@runanywhere/web/backend';

vi.mock('@runanywhere/web/backend', async () => {
  const actual = await vi.importActual<typeof BackendModule>('@runanywhere/web/backend');
  class FakePlatformAdapter {
    register(): void {}
    getAdapterPtr(): number { return 1; }
    cleanup(): void {}
  }
  return {
    ...actual,
    PlatformAdapter: FakePlatformAdapter as unknown as typeof actual.PlatformAdapter,
    completeNativePhase1ForModule: vi.fn(async () => undefined),
    registerWasmModule: vi.fn(),
    unregisterWasmModule: vi.fn(),
    registerRAGProvider: vi.fn(),
    registerVoiceAgentProvider: vi.fn(),
    setSpeechAccelerationMode: vi.fn(actual.setSpeechAccelerationMode),
  };
});

import * as backend from '@runanywhere/web/backend';
import { ONNX } from '../../../../onnx/src/ONNX.js';
import { SherpaONNXBridge } from '../../../../onnx/src/Foundation/SherpaONNXBridge.js';

interface BridgeInternals {
  _loadCommonsModule: (options?: unknown) => Promise<unknown>;
  _module: unknown;
  _loaded: boolean;
}

function createFakeModule(): Record<string, unknown> {
  return {
    _rac_wasm_ping: () => 42,
    _rac_wasm_sizeof_config: () => 4,
    _rac_wasm_offsetof_config_platform_adapter: () => 0,
    _rac_wasm_offsetof_config_log_level: () => 0,
    _malloc: () => 1,
    _free: () => undefined,
    setValue: () => undefined,
    stringToUTF8: () => undefined,
    lengthBytesUTF8: () => 1,
    _rac_init: () => 0,
    _rac_backend_onnx_register: () => 0,
    _rac_backend_sherpa_register: () => 0,
    _rac_backend_onnx_unregister: () => 0,
    _rac_backend_sherpa_unregister: () => 0,
    _rac_shutdown: () => undefined,
  };
}

class FakeWorker {
  onmessage: ((event: MessageEvent) => void) | null = null;
  onerror: ((event: ErrorEvent) => void) | null = null;
  private readonly scope: BackendWorkerScope;

  constructor() {
    this.scope = {
      onmessage: null,
      postMessage: (response) => this.onmessage?.({ data: response } as MessageEvent),
    };
    runBackendWorker(this.scope, {
      init: () => undefined,
      health: () => ({
        healthy: true,
        details: { acceleration: 'cpu', threads: 2 },
      }),
      infer: (_kind, payload) => payload,
      stream: async function* () {
        yield undefined;
        await new Promise<void>(() => {});
      },
      cancel: () => undefined,
    });
  }

  postMessage(request: unknown): void {
    this.scope.onmessage?.({ data: request } as MessageEvent);
  }

  terminate(): void {}
}

const bridge = SherpaONNXBridge.shared as unknown as BridgeInternals;
let originalLoad: BridgeInternals['_loadCommonsModule'];
let originalWorker: unknown;

beforeEach(() => {
  originalLoad = bridge._loadCommonsModule;
  originalWorker = (globalThis as unknown as { Worker?: unknown }).Worker;
  bridge._loadCommonsModule = async () => createFakeModule();
  vi.mocked(backend.setSpeechAccelerationMode).mockClear();
  vi.mocked(backend.unregisterWasmModule).mockClear();
});

afterEach(() => {
  ONNX.unregister();
  bridge._loadCommonsModule = originalLoad;
  (globalThis as unknown as { Worker?: unknown }).Worker = originalWorker;
});

describe('ONNX registration lifecycle', () => {
  it('shares one in-flight registration between overlapping callers and starts one worker', async () => {
    (globalThis as unknown as { Worker?: unknown }).Worker = class {};
    let resolveLoad!: (module: Record<string, unknown>) => void;
    bridge._loadCommonsModule = () => new Promise((resolve) => {
      resolveLoad = resolve;
    });

    let workersStarted = 0;
    const factory: BackendWorkerFactory = () => {
      workersStarted += 1;
      return new FakeWorker() as unknown as ReturnType<BackendWorkerFactory>;
    };

    const first = ONNX.register({ backendWorkerFactory: factory, requireBackendWorker: true });
    const second = ONNX.register({ backendWorkerFactory: factory, requireBackendWorker: true });
    expect(ONNX.registrationState).toBe('registering');
    resolveLoad(createFakeModule());

    await Promise.all([first, second]);
    expect(workersStarted).toBe(1);
    expect(ONNX.registrationState).toBe('registered');
    expect(ONNX.isRegistered).toBe(true);
    expect(getActiveBackendWorkerHost('onnx')).not.toBeNull();
  });

  it('defers unregister during the WASM load and releases the module once registration settles', async () => {
    let resolveLoad!: (module: Record<string, unknown>) => void;
    bridge._loadCommonsModule = () => new Promise((resolve) => {
      resolveLoad = resolve;
    });

    const pending = ONNX.register({ preferBackendWorker: false });
    ONNX.unregister();
    expect(ONNX.registrationState).toBe('registering');

    const module = createFakeModule();
    resolveLoad(module);
    let caught: unknown;
    try {
      await pending;
    } catch (error) {
      caught = error;
    }

    expect(caught).toBeInstanceOf(SDKException);
    expect((caught as SDKException).code).toBe(ProtoErrorCode.ERROR_CODE_INVALID_STATE);
    expect((caught as SDKException).message).toMatch(/superseded by unregister/);
    expect(ONNX.isRegistered).toBe(false);
    expect(ONNX.registrationState).toBe('unregistered');
    expect(bridge._module).toBeNull();
    expect(bridge._loaded).toBe(false);
    expect(backend.unregisterWasmModule).toHaveBeenCalledWith(module);
  });

  it('preserves an existing main-thread registration when worker setup fails', async () => {
    await ONNX.register({ preferBackendWorker: false });
    const module = bridge._module;
    expect(ONNX.isRegistered).toBe(true);
    (globalThis as unknown as { Worker?: unknown }).Worker = class {};

    await expect(ONNX.register({
      backendWorkerFactory: () => { throw new Error('worker init failed'); },
      requireBackendWorker: true,
    })).rejects.toThrow('worker init failed');
    expect(ONNX.isRegistered).toBe(true);
    expect(ONNX.registrationState).toBe('registered');
    expect(bridge._module).toBe(module);
    expect(bridge._loaded).toBe(true);
  });

  it('reports invalidState when WASM loading fails after a deferred unregister', async () => {
    let rejectLoad!: (error: Error) => void;
    bridge._loadCommonsModule = () => new Promise((_resolve, reject) => {
      rejectLoad = reject;
    });

    const pending = ONNX.register({ preferBackendWorker: false });
    ONNX.unregister();
    rejectLoad(new Error('wasm load failed'));

    await expect(pending).rejects.toMatchObject({
      code: ProtoErrorCode.ERROR_CODE_INVALID_STATE,
    });
    expect(ONNX.registrationState).toBe('unregistered');
    expect(ONNX.isRegistered).toBe(false);
  });

  it('clears a previous worker host when registration opts out of the worker', async () => {
    (globalThis as unknown as { Worker?: unknown }).Worker = class {};
    const factory: BackendWorkerFactory = () => (
      new FakeWorker() as unknown as ReturnType<BackendWorkerFactory>
    );

    await ONNX.register({ backendWorkerFactory: factory, requireBackendWorker: true });
    expect(getActiveBackendWorkerHost('onnx')).not.toBeNull();

    await ONNX.register({ preferBackendWorker: false });
    expect(getActiveBackendWorkerHost('onnx')).toBeNull();
    expect(ONNX.isRegistered).toBe(true);
    expect(ONNX.registrationState).toBe('registered');
    expect(backend.setSpeechAccelerationMode).toHaveBeenLastCalledWith(
      expect.objectContaining({ executionContext: 'main' }),
    );
  });
});

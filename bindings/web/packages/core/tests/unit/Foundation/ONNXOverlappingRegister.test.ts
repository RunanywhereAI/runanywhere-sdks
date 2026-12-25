/**
 * Overlapping ONNX.register() calls must not let a failing earlier install
 * clear the BackendWorker host owned by its successor.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest';

const hosts: Array<{
  disposed: boolean;
  reject: (e: Error) => void;
  resolve: () => void;
}> = [];

vi.mock('@runanywhere/web/backend', () => {
  class BackendWorkerHost {
    entry = { disposed: false } as {
      disposed: boolean;
      reject: (e: Error) => void;
      resolve: () => void;
    };
    constructor() {
      hosts.push(this.entry);
    }
    init(): Promise<void> {
      return new Promise<void>((resolve, reject) => {
        this.entry.resolve = resolve;
        this.entry.reject = reject;
      });
    }
    health(): Promise<{ details: object }> {
      return Promise.resolve({ details: {} });
    }
    dispose(): void {
      if (this.entry.disposed) return;
      this.entry.disposed = true;
      this.entry.reject?.(new Error('disposed'));
    }
  }
  let factory: unknown = null;
  return {
    BackendWorkerHost,
    SDKLogger: class {
      info() {}
      warning() {}
      error() {}
      debug() {}
    },
    setBackendWorkerFactory: (f: unknown) => { factory = f; },
    getBackendWorkerFactory: () => factory,
    setOnnxBackendWorkerRequired: vi.fn(),
    clearOnnxBackendWorkerDead: vi.fn(),
    setRuntimeDegradedReason: vi.fn(),
    setSpeechAccelerationMode: vi.fn(),
  };
});

vi.mock('../../../../onnx/src/Foundation/SherpaONNXBridge.js', () => ({
  SherpaONNXBridge: {
    shared: {
      wasmUrl: '',
      isBackendRegistered: true,
      ensureLoaded: vi.fn(async () => undefined),
      unregister: vi.fn(),
    },
  },
}));

describe('ONNX overlapping register()', () => {
  beforeEach(() => {
    hosts.length = 0;
    vi.stubGlobal('Worker', class {});
  });

  it('keeps the successor host so unregister() disposes it', async () => {
    const { ONNX } = await import('../../../../onnx/src/ONNX.js');
    const opts = { backendWorkerFactory: () => ({}) as Worker, requireBackendWorker: true };

    const first = ONNX.register(opts).catch((e: Error) => e);
    await vi.waitFor(() => expect(hosts.length).toBe(1));
    const second = ONNX.register(opts);
    await vi.waitFor(() => expect(hosts.length).toBe(2));

    // Previous initializing host was disposed -> first install rejects.
    expect(hosts[0].disposed).toBe(true);
    expect(await first).toBeInstanceOf(Error);

    hosts[1].resolve();
    await second;
    expect(hosts[1].disposed).toBe(false);

    ONNX.unregister();
    expect(hosts[1].disposed).toBe(true);
  });
});

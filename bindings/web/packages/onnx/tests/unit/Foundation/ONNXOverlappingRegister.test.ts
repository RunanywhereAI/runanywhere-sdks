/**
 * Overlapping ONNX.register() calls must not let a failing earlier install
 * clear the BackendWorker host owned by its successor.
 */
import { beforeEach, describe, expect, it, vi } from 'vitest';

let healthGate: { promise: Promise<void>; release: () => void } | null = null;
let loadGate: { promise: Promise<void>; release: () => void } | null = null;
function gate() {
  let release!: () => void;
  const promise = new Promise<void>((r) => { release = r; });
  return { promise, release };
}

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
      if (healthGate) return healthGate.promise.then(() => ({ details: {} }));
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

vi.mock('../../../src/Foundation/SherpaONNXBridge.js', () => ({
  SherpaONNXBridge: {
    shared: {
      wasmUrl: '',
      isBackendRegistered: true,
      ensureLoaded: vi.fn(async () => { if (loadGate) await loadGate.promise; }),
      // A finished teardown; PLUGIN_BUSY refusals are covered by the bridge tests.
      unregister: vi.fn(() => true),
    },
  },
}));

describe('ONNX overlapping register()', () => {
  beforeEach(() => {
    hosts.length = 0;
    healthGate = null;
    loadGate = null;
    vi.clearAllMocks();
    vi.stubGlobal('Worker', class {});
  });

  it('keeps the successor host so unregister() disposes it', async () => {
    const { ONNX } = await import('../../../src/ONNX.js');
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

  const opts = { backendWorkerFactory: () => ({}) as Worker, requireBackendWorker: true };

  async function load() {
    const { ONNX } = await import('../../../src/ONNX.js');
    const backend = await import('@runanywhere/web/backend');
    ONNX.unregister();
    vi.clearAllMocks();
    return { ONNX, backend };
  }

  it('unregister() during ensureLoaded: stale register rejects and does not publish', async () => {
    const { ONNX, backend } = await load();
    loadGate = gate();
    const stale = ONNX.register(opts).catch((e: Error) => e);
    ONNX.unregister();
    vi.mocked(backend.setSpeechAccelerationMode).mockClear();
    loadGate.release();
    expect(await stale).toBeInstanceOf(Error);
    expect(ONNX.registrationState).toBe('unregistered');
    expect(hosts.length).toBe(0);
    expect(backend.getBackendWorkerFactory()).toBeNull();
    expect(backend.setSpeechAccelerationMode).not.toHaveBeenCalled();
  });

  it('unregister() during host.init: stale register rejects and does not touch shared state', async () => {
    const { ONNX, backend } = await load();
    const stale = ONNX.register(opts).catch((e: Error) => e);
    await vi.waitFor(() => expect(hosts.length).toBe(1));
    ONNX.unregister();
    vi.mocked(backend.setSpeechAccelerationMode).mockClear();
    vi.mocked(backend.setRuntimeDegradedReason).mockClear();
    hosts[0].resolve();
    expect(await stale).toBeInstanceOf(Error);
    expect(hosts[0].disposed).toBe(true);
    expect(ONNX.registrationState).toBe('unregistered');
    expect(backend.setRuntimeDegradedReason).not.toHaveBeenCalled();
    expect(backend.setSpeechAccelerationMode).not.toHaveBeenCalled();
  });

  it('unregister() during host.health: stale register rejects and does not write diagnostics', async () => {
    const { ONNX, backend } = await load();
    healthGate = gate();
    const stale = ONNX.register(opts).catch((e: Error) => e);
    await vi.waitFor(() => expect(hosts.length).toBe(1));
    hosts[0].resolve();
    await vi.waitFor(() => expect(backend.clearOnnxBackendWorkerDead).toHaveBeenCalled());
    ONNX.unregister();
    vi.mocked(backend.setSpeechAccelerationMode).mockClear();
    healthGate.release();
    expect(await stale).toBeInstanceOf(Error);
    expect(hosts[0].disposed).toBe(true);
    expect(ONNX.registrationState).toBe('unregistered');
    expect(backend.setSpeechAccelerationMode).not.toHaveBeenCalled();
  });

  it('a newer register() supersedes an older one without clobbering it', async () => {
    const { ONNX, backend } = await load();
    healthGate = gate();
    const older = ONNX.register(opts).catch((e: Error) => e);
    await vi.waitFor(() => expect(hosts.length).toBe(1));
    hosts[0].resolve();
    await vi.waitFor(() => expect(backend.clearOnnxBackendWorkerDead).toHaveBeenCalled());

    const newer = ONNX.register(opts);
    await vi.waitFor(() => expect(hosts.length).toBe(2));
    const factory = backend.getBackendWorkerFactory();
    hosts[1].resolve();
    healthGate.release();

    expect(await older).toBeInstanceOf(Error);
    await newer;
    expect(ONNX.registrationState).toBe('registered');
    expect(hosts[0].disposed).toBe(true);
    expect(hosts[1].disposed).toBe(false);
    expect(backend.getBackendWorkerFactory()).toBe(factory);
    ONNX.unregister();
  });

  it('worker-enabled A paused in init followed by worker-disabled B: predecessor disposed, factory cleared, diagnostics remain main, B stays registered after A settles', async () => {
    const { ONNX, backend } = await load();
    const older = ONNX.register(opts).catch((e: Error) => e);
    await vi.waitFor(() => expect(hosts.length).toBe(1));

    const newer = ONNX.register({ preferBackendWorker: false });
    await vi.waitFor(() => expect(hosts[0].disposed).toBe(true));
    expect(backend.getBackendWorkerFactory()).toBeNull();

    hosts[0].resolve();
    await newer;

    expect(await older).toBeInstanceOf(Error);
    expect(ONNX.registrationState).toBe('registered');
    expect(ONNX.isRegistered).toBe(true);
    expect(backend.setSpeechAccelerationMode).toHaveBeenLastCalledWith(
      expect.objectContaining({ executionContext: 'main' }),
    );
    ONNX.unregister();
  });
});

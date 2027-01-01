import { beforeEach, describe, expect, it, vi } from 'vitest';

import type { BackendWorkerScope } from '../../../src/runtime/BackendWorker.js';
import type {
  BackendWorkerRequest,
  BackendWorkerResponse,
} from '../../../src/runtime/BackendWorkerProtocol.js';

const harness = vi.hoisted(() => {
  interface PendingCall {
    exportName: string;
    resolve: (rc: number) => void;
  }
  const pending: PendingCall[] = [];
  const heap = new Uint8Array(4096);
  let tornDown = false;
  let callback: ((bytesPtr: number, size: number) => void) | null = null;
  const module = {
    HEAPU8: heap,
    _malloc: vi.fn(() => 64),
    _free: vi.fn(),
    addFunction: vi.fn((fn: (bytesPtr: number, size: number) => void) => {
      callback = fn;
      return 77;
    }),
    removeFunction: vi.fn(),
    setValue: vi.fn(),
    getValue: vi.fn((_ptr: number, type: string) => (type === '*' ? 128 : 4)),
    _rac_wasm_sizeof_proto_buffer: () => 16,
    _rac_proto_buffer_init: vi.fn(),
    _rac_proto_buffer_free: vi.fn(),
    _rac_wasm_offsetof_proto_buffer_data: () => 0,
    _rac_wasm_offsetof_proto_buffer_size: () => 8,
    _rac_get_model_registry: () => 1,
    _rac_model_lifecycle_load_proto: vi.fn(),
    _rac_model_lifecycle_unload_proto: vi.fn(),
    _rac_stt_transcribe_lifecycle_proto: vi.fn(),
    _rac_embeddings_embed_batch_lifecycle_proto: vi.fn(),
    _rac_stt_transcribe_stream_lifecycle_proto: vi.fn(),
  };
  const runtime = {
    ensureLoaded: vi.fn(async () => undefined),
    requireModule: vi.fn(() => {
      if (tornDown) throw new Error('runtime torn down');
      return module;
    }),
    setLogLevel: vi.fn(),
    teardown: vi.fn(async () => { tornDown = true; }),
    isLoaded: true,
    acceleration: 'cpu' as const,
    threadCount: 1,
    lastFallbackReason: null,
    recentDiagnostics: [] as string[],
  };
  const callAsync = vi.fn(
    (_module: unknown, exportName: string) => new Promise<number>((resolve) => {
      pending.push({ exportName, resolve });
    }),
  );
  return {
    pending,
    heap,
    module,
    runtime,
    callAsync,
    reset(): void {
      tornDown = false;
    },
    emitStreamChunk(text: string): void {
      const bytes = new TextEncoder().encode(text);
      heap.set(bytes, 256);
      callback?.(256, bytes.byteLength);
    },
  };
});

vi.mock('@runanywhere/web/backend', async () => {
  const actual = await import('../../../src/runtime/BackendWorker.js');
  return {
    runBackendWorker: actual.runBackendWorker,
    callEmscriptenAsyncNumber: harness.callAsync,
    OPFSBridge: { ensureModelPathReadyForLoad: vi.fn(async () => undefined) },
  };
});

vi.mock('../../../../onnx/src/workerOnnxRuntime.js', () => ({
  WorkerOnnxRuntime: class {
    ensureLoaded = harness.runtime.ensureLoaded;
    requireModule = harness.runtime.requireModule;
    setLogLevel = harness.runtime.setLogLevel;
    teardown = harness.runtime.teardown;
    isLoaded = true;
    acceleration = 'cpu';
    threadCount = 1;
    lastFallbackReason = null;
    recentDiagnostics: string[] = [];
  },
}));

class FakeScope implements BackendWorkerScope {
  onmessage: ((event: MessageEvent<BackendWorkerRequest>) => void) | null = null;
  readonly responses: BackendWorkerResponse[] = [];

  postMessage(message: BackendWorkerResponse): void {
    this.responses.push(message);
  }

  send(request: BackendWorkerRequest): void {
    this.onmessage?.({ data: request } as MessageEvent<BackendWorkerRequest>);
  }

  async waitFor(predicate: (responses: BackendWorkerResponse[]) => boolean): Promise<void> {
    for (let attempt = 0; attempt < 200; attempt += 1) {
      if (predicate(this.responses)) return;
      await new Promise<void>((resolve) => { setTimeout(resolve, 1); });
    }
    throw new Error('timed out waiting for worker response');
  }
}

async function createWorkerScope(): Promise<FakeScope> {
  const scope = new FakeScope();
  vi.resetModules();
  vi.stubGlobal('self', scope);
  await import('../../../../onnx/src/backendWorker.js');
  scope.send({ type: 'init', requestId: 'init', logLevel: 2 });
  await scope.waitFor((responses) =>
    responses.some((r) => r.requestId === 'init' && r.type === 'ready'),
  );
  return scope;
}

describe('ONNX backend worker call serialization', () => {
  beforeEach(() => {
    harness.pending.length = 0;
    harness.callAsync.mockClear();
    harness.reset();
    vi.unstubAllGlobals();
  });

  it('starts an overlapping loadModel and infer only after the first settles', async () => {
    const scope = await createWorkerScope();
    scope.send({
      type: 'loadModel',
      requestId: 'load-1',
      modality: 'stt',
      payload: { requestBytes: new Uint8Array([1]) },
    });
    scope.send({
      type: 'infer',
      requestId: 'embed-2',
      kind: 'embeddings.embed',
      payload: { requestBytes: new Uint8Array([2]) },
    });
    await scope.waitFor(() => harness.pending.length === 1);
    expect(harness.pending.map((call) => call.exportName)).toEqual([
      'rac_model_lifecycle_load_proto',
    ]);

    harness.pending[0]!.resolve(0);
    await scope.waitFor(() => harness.pending.length === 2);
    harness.pending[1]!.resolve(0);
    await scope.waitFor((responses) => responses.filter((r) => r.type === 'result').length === 2);
    expect(harness.pending.map((call) => call.exportName)).toEqual([
      'rac_model_lifecycle_load_proto',
      'rac_embeddings_embed_batch_lifecycle_proto',
    ]);
  });

  it('holds the stream slot until the native call settles and answers health/cancel', async () => {
    const scope = await createWorkerScope();
    scope.send({
      type: 'stream',
      requestId: 'stream-1',
      kind: 'stt.transcribe',
      payload: { requestBytes: new Uint8Array([1]) },
    });
    await scope.waitFor(() => harness.pending.length === 1);

    scope.send({
      type: 'infer',
      requestId: 'embed-2',
      kind: 'embeddings.embed',
      payload: { requestBytes: new Uint8Array([2]) },
    });
    harness.emitStreamChunk('chunk-1');
    await scope.waitFor((responses) => responses.some((r) => r.type === 'streamEvent'));
    expect(harness.pending).toHaveLength(1);

    scope.send({ type: 'health', requestId: 'health-1' });
    scope.send({ type: 'cancel', requestId: 'cancel-1', targetRequestId: 'stream-1' });
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'health-1' && r.type === 'health'),
    );
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'cancel-1' && r.type === 'complete'),
    );
    expect(harness.pending).toHaveLength(1);

    harness.pending[0]!.resolve(0);
    await scope.waitFor(() => harness.pending.length === 2);
    harness.pending[1]!.resolve(0);
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'stream-1' && r.type === 'complete'),
    );
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'embed-2' && r.type === 'result'),
    );
  });

  it('queues unloadModel behind an in-flight call and answers teardown', async () => {
    const scope = await createWorkerScope();
    scope.send({
      type: 'infer',
      requestId: 'embed-1',
      kind: 'embeddings.embed',
      payload: { requestBytes: new Uint8Array([1]) },
    });
    scope.send({
      type: 'unloadModel',
      requestId: 'unload-1',
      modality: 'stt',
      payload: { requestBytes: new Uint8Array([2]) },
    });
    await scope.waitFor(() => harness.pending.length === 1);
    scope.send({ type: 'teardown', requestId: 'teardown-1' });
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'teardown-1' && r.type === 'complete'),
    );
    expect(harness.pending).toHaveLength(1);

    harness.pending[0]!.resolve(0);
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'embed-1' && r.type === 'result'),
    );
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'unload-1' && r.type === 'error'),
    );
    expect(harness.pending).toHaveLength(1);
  });

  it('cancels a queued stream without touching the active stream', async () => {
    const scope = await createWorkerScope();
    scope.send({
      type: 'stream',
      requestId: 'stream-1',
      kind: 'stt.transcribe',
      payload: { requestBytes: new Uint8Array([1]) },
    });
    await scope.waitFor(() => harness.pending.length === 1);
    scope.send({
      type: 'stream',
      requestId: 'stream-2',
      kind: 'stt.transcribe',
      payload: { requestBytes: new Uint8Array([2]) },
    });
    scope.send({ type: 'cancel', requestId: 'cancel-2', targetRequestId: 'stream-2' });
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'cancel-2' && r.type === 'complete'),
    );
    expect(harness.pending).toHaveLength(1);

    harness.pending[0]!.resolve(0);
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'stream-1' && r.type === 'complete'),
    );
    await scope.waitFor((responses) =>
      responses.some((r) => r.requestId === 'stream-2' && r.type === 'complete'),
    );
    expect(harness.pending).toHaveLength(1);
  });
});

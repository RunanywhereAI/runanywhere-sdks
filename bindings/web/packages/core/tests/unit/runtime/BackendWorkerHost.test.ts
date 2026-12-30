import { afterEach, describe, expect, it } from 'vitest';

import {
  BackendWorkerCrashedError,
  BackendWorkerHost,
  type BackendWorkerLike,
} from '../../../src/runtime/BackendWorkerHost';
import { runBackendWorker, type BackendWorkerScope } from '../../../src/runtime/BackendWorker';
import type {
  BackendWorkerRequest,
  BackendWorkerResponse,
} from '../../../src/runtime/BackendWorkerProtocol';

import { clearAllBackendWorkerHosts } from '../../../src/runtime/BackendWorkerHostRegistry';
import {
  clearLlamaBackendWorkerDead,
  getLlamaBackendWorkerDeadReason,
} from '../../../src/runtime/BackendWorkerModelOwnership';
import {
  getActiveAccelerationMode,
  setActiveAccelerationMode,
} from '../../../src/Foundation/RuntimeConfig';
import '../../../src/runtime/EmscriptenModule';
import { SDKLogger, racLogLevelToProto } from '../../../src/Foundation/SDKLogger';
const setLogLevel = (level: number): void => SDKLogger.setMinLogLevel(racLogLevelToProto(level));

class FakeWorker implements BackendWorkerLike {
  onmessage: ((event: MessageEvent<BackendWorkerResponse>) => void) | null = null;
  onerror: ((event: ErrorEvent) => void) | null = null;
  readonly requests: BackendWorkerRequest[] = [];
  readonly logLevels: number[] = [];
  private readonly scope: BackendWorkerScope;
  private failedOnce = false;

  constructor(options: {
    ready?: boolean;
    crashOnInfer?: boolean;
    abortOnInfer?: boolean;
    abortOnLoad?: boolean;
    abortOnStream?: boolean;
    failFirstInfer?: boolean;
  } = {}) {
    this.scope = {
      onmessage: null,
      postMessage: (response) => this.onmessage?.({ data: response } as MessageEvent<BackendWorkerResponse>),
    };
    if (options.ready !== false) {
      runBackendWorker(this.scope, {
        init: () => undefined,
        setLogLevel: (level) => { this.logLevels.push(level); },
        loadModel: (_modality, payload) => {
          if (options.abortOnLoad) throw new Error('RuntimeError: Aborted(Aborted())');
          return payload;
        },
        infer: (_kind, payload) => {
          if (options.crashOnInfer) {
            this.onerror?.({ message: 'simulated crash' } as ErrorEvent);
            return undefined;
          }
          if (options.abortOnInfer) throw new Error('RuntimeError: Aborted(Aborted())');
          if (options.failFirstInfer && !this.failedOnce) {
            this.failedOnce = true;
            throw new Error('ordinary request failure');
          }
          return payload;
        },
        stream: async function* () {
          if (options.abortOnStream) throw new Error('RuntimeError: Aborted(Aborted())');
          yield undefined;
          await new Promise<void>(() => {});
        },
        cancel: () => undefined,
      });
    }
  }

  postMessage(request: BackendWorkerRequest): void {
    this.requests.push(request);
    this.scope.onmessage?.({ data: request } as MessageEvent<BackendWorkerRequest>);
  }

  terminate(): void {}
}

describe('BackendWorkerHost', () => {
  afterEach(() => {
    clearAllBackendWorkerHosts();
    clearLlamaBackendWorkerDead();
    setActiveAccelerationMode(null);
    setLogLevel(2);
  });
  it('rejects a missing init handshake within its configured timeout', async () => {
    const host = new BackendWorkerHost(() => new FakeWorker({ ready: false }), { initTimeoutMs: 5 });
    await expect(host.init()).rejects.toThrow(/handshake timed out/);
    expect(host.diagnostics.executionContext).toBe('main');
  });

  it('round-trips a unary inference RPC through runBackendWorker', async () => {
    const worker = new FakeWorker();
    const host = new BackendWorkerHost(() => worker);

    setLogLevel(1);
    expect(worker.requests).toEqual([]);
    const pending = host.infer('llm.generate', { prompt: 'hello' });
    expect(worker.logLevels).toEqual([1]);
    setLogLevel(4);
    await expect(pending).resolves.toEqual({ prompt: 'hello' });
    expect(worker.logLevels).toEqual([1, 4]);

    const speechWorker = new FakeWorker();
    const speechHost = new BackendWorkerHost(() => speechWorker, { backendId: 'onnx' });
    await speechHost.init();
    expect(speechWorker.logLevels).toEqual([4]);
    setLogLevel(0);
    expect(worker.logLevels.at(-1)).toBe(0);
    expect(speechWorker.logLevels.at(-1)).toBe(0);
    speechHost.dispose();
    setLogLevel(5);
    expect(worker.logLevels.at(-1)).toBe(5);
    expect(speechWorker.logLevels.at(-1)).toBe(0);
    expect(host.diagnostics).toEqual({ executionContext: 'worker', queueDepth: 0 });
  });

  it('posts a cancel RPC for an active stream', async () => {
    const worker = new FakeWorker();
    const host = new BackendWorkerHost(() => worker);
    const iterator = host.stream('tts.synthesize', { text: 'hello' })[Symbol.asyncIterator]();

    // Start the stream and wait for its init/stream post before cancelling.
    const pending = iterator.next().catch(() => undefined);
    await new Promise((resolve) => setTimeout(resolve, 0));
    await iterator.return?.();
    await pending;

    expect(worker.requests.some((request) => request.type === 'cancel')).toBe(true);
  });

  it('rejects active work on crash then starts a fresh worker', async () => {
    const first = new FakeWorker({ crashOnInfer: true });
    const second = new FakeWorker();
    let calls = 0;
    const host = new BackendWorkerHost(() => (calls++ === 0 ? first : second));

    setLogLevel(1);
    await expect(host.infer('stt.transcribe', { audio: 'first' }))
      .rejects.toBeInstanceOf(BackendWorkerCrashedError);
    expect(host.diagnostics.executionContext).toBe('main');

    setLogLevel(4);
    expect(second.requests).toEqual([]);
    await expect(host.infer('stt.transcribe', { audio: 'recovered' }))
      .resolves.toEqual({ audio: 'recovered' });
    expect(host.diagnostics.executionContext).toBe('worker');
    expect(first.logLevels).toEqual([1]);
    expect(second.logLevels).toEqual([4]);
  });

  it('treats a WASM abort during unary inference as a crash and reloads on CPU', async () => {
    const first = new FakeWorker({ abortOnInfer: true });
    const second = new FakeWorker();
    let calls = 0;
    const host = new BackendWorkerHost(() => (calls++ === 0 ? first : second));
    setActiveAccelerationMode('webgpu');

    await expect(host.infer('llm.generate', { prompt: 'first' })).rejects.toThrow(/Aborted/);
    expect(host.diagnostics.executionContext).toBe('main');
    expect(getLlamaBackendWorkerDeadReason()).toMatch(/Aborted/);
    expect(getActiveAccelerationMode()).toBeNull();

    await expect(host.infer('llm.generate', { prompt: 'recovered' }))
      .resolves.toEqual({ prompt: 'recovered' });
    expect(host.diagnostics.executionContext).toBe('worker');
    expect(second.requests.find((request) => request.type === 'init')?.payload)
      .toEqual({ acceleration: 'cpu' });
  });

  it('treats a WASM abort during load and stream as crashes', async () => {
    const loadHost = new BackendWorkerHost(
      () => new FakeWorker({ abortOnLoad: true }),
    );
    setActiveAccelerationMode('webgpu');
    await expect(loadHost.loadModel('llm', { model: 'first' })).rejects.toThrow(/Aborted/);
    expect(loadHost.diagnostics.executionContext).toBe('main');
    expect(getActiveAccelerationMode()).toBeNull();

    clearLlamaBackendWorkerDead();
    const streamHost = new BackendWorkerHost(
      () => new FakeWorker({ abortOnStream: true }),
    );
    const iterator = streamHost.stream('llm.generate', { prompt: 'first' })[Symbol.asyncIterator]();
    await expect(iterator.next()).rejects.toThrow(/Aborted/);
    expect(streamHost.diagnostics.executionContext).toBe('main');
  });

  it('fails only the request for an ordinary worker error', async () => {
    const worker = new FakeWorker({ failFirstInfer: true });
    const host = new BackendWorkerHost(() => worker);

    await expect(host.infer('llm.generate', { prompt: 'bad' }))
      .rejects.toThrow('ordinary request failure');
    expect(host.diagnostics.executionContext).toBe('worker');
    expect(getLlamaBackendWorkerDeadReason()).toBeNull();
    await expect(host.infer('llm.generate', { prompt: 'next' }))
      .resolves.toEqual({ prompt: 'next' });
  });
});

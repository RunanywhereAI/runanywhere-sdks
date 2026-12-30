import { afterEach, describe, expect, it, vi } from 'vitest';

import type { TelemetryBatch } from '../../../src/Adapters/TelemetryAdapter';
import { runBackendWorker, type BackendWorkerScope } from '../../../src/runtime/BackendWorker';
import { BackendWorkerHost, type BackendWorkerLike } from '../../../src/runtime/BackendWorkerHost';
import {
  clearAllBackendWorkerHosts,
  setBackendTelemetryRelay,
  setBackendWorkerHost,
} from '../../../src/runtime/BackendWorkerHostRegistry';
import type {
  BackendWorkerRequest,
  BackendWorkerResponse,
} from '../../../src/runtime/BackendWorkerProtocol';
import { BODY, createFakeTelemetryModule, ENDPOINT } from '../Adapters/fakeTelemetryModule';

const identity = { deviceId: 'web-device-id', sdkVersion: '1.2.3' };

/** A worker running the real dispatcher over a fake WASM module. */
function createWorker(fake: ReturnType<typeof createFakeTelemetryModule>): BackendWorkerLike {
  const worker: BackendWorkerLike = {
    onmessage: null,
    onerror: null,
    postMessage: (request) => {
      scope.onmessage?.({ data: structuredClone(request) } as MessageEvent<BackendWorkerRequest>);
    },
    terminate: () => undefined,
  };
  const scope: BackendWorkerScope = {
    onmessage: null,
    postMessage: (response) => {
      worker.onmessage?.({ data: structuredClone(response) } as MessageEvent<BackendWorkerResponse>);
    },
  };
  runBackendWorker(scope, { telemetryModule: () => fake.module });
  return worker;
}

describe('telemetry from a backend worker', () => {
  const isReady = (): boolean => true;

  afterEach(() => {
    vi.useRealTimers();
    setBackendTelemetryRelay(null);
    clearAllBackendWorkerHosts();
  });

  it('delivers a batch on the main thread and reports the outcome to the worker', async () => {
    const fake = createFakeTelemetryModule();
    const delivered: TelemetryBatch[] = [];
    setBackendTelemetryRelay({
      identity, isReady, deliver: async (batch) => { delivered.push(batch); },
    });

    await new BackendWorkerHost(() => createWorker(fake)).init();
    // 0 is development: in production the worker's commons would keep every
    // event until the worker itself signs in, which never happens.
    expect(fake.createdWith).toEqual(['0', 'web-device-id', 'web', '1.2.3']);
    fake.send();

    await vi.waitFor(() => expect(fake.completions).toEqual([{ batchId: 1, success: true, error: '' }]));
    expect(delivered).toEqual([{ endpoint: ENDPOINT, body: BODY }]);
  });

  it('reaches a worker that was ready before the SDK was initialized', async () => {
    const fake = createFakeTelemetryModule();
    await new BackendWorkerHost(() => createWorker(fake)).init();
    expect(fake.createdWith).toEqual([]);

    setBackendTelemetryRelay({
      identity, isReady, deliver: () => Promise.reject(new Error('HTTP 503')),
    });
    expect(fake.createdWith[1]).toBe('web-device-id');
    fake.send();

    await vi.waitFor(() => {
      expect(fake.completions).toEqual([{ batchId: 1, success: false, error: 'HTTP 503' }]);
    });
  });

  it('holds a batch until the main thread is signed in, up to a limit', async () => {
    vi.useFakeTimers();
    const fake = createFakeTelemetryModule();
    const deliver = vi.fn(async () => undefined);
    let signedIn = false;
    setBackendTelemetryRelay({ identity, isReady: () => signedIn, deliver });
    await new BackendWorkerHost(() => createWorker(fake)).init();

    for (let batch = 0; batch < 65; batch += 1) fake.send();
    await vi.advanceTimersByTimeAsync(60_000);
    // One more than it holds. The others do not use up a try.
    expect(fake.completions).toEqual([{ batchId: 65, success: false, error: 'not signed in yet' }]);
    expect(deliver).not.toHaveBeenCalled();

    signedIn = true;
    await vi.advanceTimersByTimeAsync(2_000);
    expect(deliver).toHaveBeenCalledTimes(64);
    expect(fake.completions.filter(({ success }) => success)).toHaveLength(64);
  });

  it('gives a waiting batch up when the SDK stops, also when another run follows', async () => {
    vi.useFakeTimers();
    const fake = createFakeTelemetryModule();
    const deliver = vi.fn(async () => undefined);
    const signedIn = vi.fn(() => false);
    setBackendTelemetryRelay({ identity, isReady: signedIn, deliver });
    await new BackendWorkerHost(() => createWorker(fake)).init();
    fake.send();

    setBackendTelemetryRelay(null);
    setBackendTelemetryRelay({ identity, isReady, deliver });
    await vi.advanceTimersByTimeAsync(2_000);
    signedIn.mockClear();
    await vi.advanceTimersByTimeAsync(10_000);

    expect(signedIn).not.toHaveBeenCalled();
    expect(deliver).not.toHaveBeenCalled();
  });

  it('gives a waiting batch of a worker that is gone up when another run follows', async () => {
    vi.useFakeTimers();
    const fake = createFakeTelemetryModule();
    const deliver = vi.fn(async () => undefined);
    setBackendTelemetryRelay({ identity, isReady: () => false, deliver });
    const host = new BackendWorkerHost(() => createWorker(fake));
    await host.init();
    fake.send();
    await vi.advanceTimersByTimeAsync(0);

    host.dispose();
    setBackendTelemetryRelay(null);
    setBackendTelemetryRelay({ identity, isReady, deliver });
    await vi.advanceTimersByTimeAsync(10_000);

    expect(deliver).not.toHaveBeenCalled();
  });

  for (const end of ['is disposed', 'crashes'] as const) {
    it(`stops waiting for the sign-in when the worker ${end}`, async () => {
      vi.useFakeTimers();
      const fake = createFakeTelemetryModule();
      const worker = createWorker(fake);
      const isSignedIn = vi.fn(() => false);
      setBackendTelemetryRelay({ identity, isReady: isSignedIn, deliver: async () => undefined });
      const host = new BackendWorkerHost(() => worker);
      await host.init();
      fake.send();
      await vi.advanceTimersByTimeAsync(2_000);
      expect(isSignedIn).toHaveBeenCalledTimes(3);

      if (end === 'crashes') worker.onerror?.({ message: 'boom' } as ErrorEvent);
      else host.dispose();
      isSignedIn.mockClear();
      await vi.advanceTimersByTimeAsync(10_000);

      expect(isSignedIn).not.toHaveBeenCalled();
    });
  }

  it('does not send a batch of an ended run with the account of the next one', async () => {
    const fake = createFakeTelemetryModule();
    const worker = createWorker(fake);
    const host = new BackendWorkerHost(() => worker);
    setBackendWorkerHost('llamacpp', host);
    const deliver = vi.fn(async () => undefined);
    setBackendTelemetryRelay({ identity, isReady, deliver });
    await host.init();
    // The message is still on its way while the SDK stops and starts again.
    const receive = worker.onmessage;
    const onTheWay: Array<MessageEvent<BackendWorkerResponse>> = [];
    worker.onmessage = (event) => { onTheWay.push(event); };
    fake.send();
    worker.onmessage = receive;
    setBackendTelemetryRelay(null);
    const deliverNext = vi.fn(async () => undefined);
    setBackendTelemetryRelay({ identity, isReady, deliver: deliverNext });

    for (const event of onTheWay) worker.onmessage?.(event);
    fake.send();

    await vi.waitFor(() => expect(deliverNext).toHaveBeenCalledOnce());
    expect(deliver).not.toHaveBeenCalled();
    expect(onTheWay).toHaveLength(1);
  });

  it('sends the queued events when the worker is torn down', async () => {
    const fake = createFakeTelemetryModule();
    const deliver = vi.fn(async () => undefined);
    setBackendTelemetryRelay({ identity, isReady, deliver });
    const host = new BackendWorkerHost(() => createWorker(fake));
    await host.init();
    fake.onFlush = () => fake.send();

    await host.teardown();

    expect(deliver).toHaveBeenCalledOnce();
  });
});

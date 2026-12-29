import { describe, expect, it } from 'vitest';

import { createBackendCallQueue } from '../../../../onnx/src/backendCallQueue.js';

describe('ONNX backend call serialization queue', () => {
  it('runs overlapping rag.* calls strictly one at a time in FIFO order', async () => {
    const enqueue = createBackendCallQueue();
    const events: string[] = [];
    let releaseFirst!: () => void;
    let active = 0;
    let maxActive = 0;

    const first = enqueue(async () => {
      active += 1;
      maxActive = Math.max(maxActive, active);
      events.push('ingest-1:start');
      await new Promise<void>((resolve) => { releaseFirst = resolve; });
      events.push('ingest-1:end');
      active -= 1;
      return 'first';
    });

    const second = enqueue(async () => {
      active += 1;
      maxActive = Math.max(maxActive, active);
      events.push('ingest-2:start');
      await Promise.resolve();
      events.push('ingest-2:end');
      active -= 1;
      return 'second';
    });

    await Promise.resolve();
    expect(events).toEqual(['ingest-1:start']);

    releaseFirst();
    await expect(Promise.all([first, second])).resolves.toEqual(['first', 'second']);
    expect(maxActive).toBe(1);
    expect(events).toEqual([
      'ingest-1:start',
      'ingest-1:end',
      'ingest-2:start',
      'ingest-2:end',
    ]);
  });

  it('allows two overlapping same-text ingests to both complete without interleaving', async () => {
    const enqueue = createBackendCallQueue();
    const seen = new Set<string>();
    const results: string[] = [];
    let releaseFirst!: () => void;

    const ingest = (text: string, waitForRelease: boolean) => enqueue(async () => {
      if (waitForRelease) {
        await new Promise<void>((resolve) => { releaseFirst = resolve; });
      }
      const outcome = seen.has(text) ? 'deduped' : 'indexed';
      seen.add(text);
      results.push(outcome);
      return outcome;
    });

    const p1 = ingest('shared document', true);
    const p2 = ingest('shared document', false);
    await Promise.resolve();
    releaseFirst();

    await expect(Promise.all([p1, p2])).resolves.toEqual(['indexed', 'deduped']);
    expect(results).toEqual(['indexed', 'deduped']);
  });

  it('propagates a rejection without blocking subsequent queued calls', async () => {
    const enqueue = createBackendCallQueue();
    const events: string[] = [];

    const failing = enqueue(async () => {
      events.push('fail:start');
      throw new Error('simulated rag failure');
    });

    const recovering = enqueue(async () => {
      events.push('next:start');
      return 'ok';
    });

    await expect(failing).rejects.toThrow('simulated rag failure');
    await expect(recovering).resolves.toBe('ok');
    expect(events).toEqual(['fail:start', 'next:start']);
  });
});

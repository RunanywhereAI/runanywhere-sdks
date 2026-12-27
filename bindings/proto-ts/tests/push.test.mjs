/**
 * AsyncQueue.test.ts
 *
 * `fail()` has to reach the consumer whether or not it is parked. A streaming
 * consumer is parked on `next()` almost all the time (it drains tokens faster
 * than inference produces them), so a failure that only surfaces on a later
 * `next()` is a failure the caller never sees.
 */

import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import {
  AsyncQueue,
  deferStream,
  forEachStream,
  iterableFromSubscription,
  mapStream,
  pushStream,
  streamOf,
} from '../src/streams/push.ts';

describe('AsyncQueue.fail', () => {
  it('rejects a consumer that is already parked on next()', async () => {
    const queue = new AsyncQueue();
    const iterator = queue[Symbol.asyncIterator]();

    // Park first, then fail — the order a mid-stream inference error takes.
    const parked = iterator.next();
    queue.fail(new Error('inference exploded'));

    await assert.rejects(parked, /inference exploded/);
  });

  it('rejects a consumer that arrives after the failure', async () => {
    const queue = new AsyncQueue();
    queue.fail(new Error('inference exploded'));

    const iterator = queue[Symbol.asyncIterator]();
    await assert.rejects(iterator.next(), /inference exploded/);
  });

  it('drains buffered values before reporting the failure', async () => {
    const queue = new AsyncQueue();
    queue.push('a');
    queue.fail(new Error('inference exploded'));

    const iterator = queue[Symbol.asyncIterator]();
    assert.deepEqual(await iterator.next(), { value: 'a', done: false });
    await assert.rejects(iterator.next(), /inference exploded/);
  });

  it('reports done on subsequent next() calls after throwing the failure', async () => {
    const queue = new AsyncQueue();
    queue.fail(new Error('inference exploded'));

    const iterator = queue[Symbol.asyncIterator]();
    await assert.rejects(iterator.next(), /inference exploded/);
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('still ends normally on complete()', async () => {
    const queue = new AsyncQueue();
    const iterator = queue[Symbol.asyncIterator]();

    const parked = iterator.next();
    queue.complete();

    assert.deepEqual(await parked, { value: undefined, done: true });
  });
});

describe('pushStream', () => {
  it('starts on first next and completes after an async producer returns', async () => {
    let starts = 0;
    const iterator = pushStream(async (sink) => {
      starts++;
      sink.push('token');
    });

    assert.equal(starts, 0);
    assert.deepEqual(await iterator.next(), { value: 'token', done: false });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
    assert.equal(starts, 1);
  });

  it('keeps the iterator methods as own properties for contextBridge', () => {
    const iterator = pushStream(() => {});
    for (const key of ['next', 'return', 'throw', Symbol.asyncIterator]) {
      assert.equal(Object.hasOwn(iterator, key), true);
    }
  });

  it('wakes a pending next and runs cleanup once when cancelled', async () => {
    let cancels = 0;
    const iterator = pushStream(() => {}, () => { cancels++; });
    const pending = iterator.next();

    await iterator.return();
    assert.deepEqual(await pending, { value: undefined, done: true });
    await iterator.return();
    assert.equal(cancels, 1);
  });

  it('delivers a producer rejection to the consumer', async () => {
    const failure = new Error('producer failed');
    const iterator = pushStream(async () => { throw failure; });

    await assert.rejects(iterator.next(), (error) => error === failure);
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });
});

describe('forEachStream', () => {
  it('returns the iterator when the handler throws', async () => {
    const failure = new Error('handler failed');
    let cancels = 0;
    const iterator = pushStream((sink) => sink.push('token'), () => { cancels++; });

    await assert.rejects(forEachStream(iterator, () => { throw failure; }), (error) => error === failure);
    assert.equal(cancels, 1);
  });
});

describe('iterableFromSubscription', () => {
  it('subscribes lazily, resolves waiters in order, and unsubscribes on return', async () => {
    let listener;
    let subscriptions = 0;
    let unsubscriptions = 0;
    const iterator = iterableFromSubscription((receive) => {
      subscriptions++;
      listener = receive;
      return () => { unsubscriptions++; };
    });

    assert.equal(subscriptions, 0);
    const first = iterator.next();
    const second = iterator.next();
    listener('a');
    listener('b');

    assert.deepEqual(await first, { value: 'a', done: false });
    assert.deepEqual(await second, { value: 'b', done: false });
    assert.equal(subscriptions, 1);

    const pending = iterator.next();
    await iterator.return();
    assert.deepEqual(await pending, { value: undefined, done: true });
    assert.equal(unsubscriptions, 1);
  });
});

describe('mapStream', () => {
  it('skips undefined results but keeps falsy values in order', async () => {
    const source = streamOf([0, 1, false, 1, '', 1]);
    const mapped = mapStream(source, value => value === 1 ? undefined : value);

    assert.deepEqual(await Array.fromAsync(mapped), [0, false, '']);
  });

  it('rejects the current read when the transform throws', async () => {
    const failure = new Error('invalid event');
    const mapped = mapStream(streamOf([1]), () => { throw failure; });

    await assert.rejects(mapped.next(), failure);
  });

  it('forwards return to the source after a read', async () => {
    let closed = false;
    async function* source() {
      try {
        yield 1;
      } finally {
        closed = true;
      }
    }

    const mapped = mapStream(source(), value => value * 2);
    assert.deepEqual(await mapped.next(), { value: 2, done: false });
    await mapped.return();
    assert.equal(closed, true);
  });
});

describe('deferStream', () => {
  it('uses one factory result through completion', async () => {
    let calls = 0;
    const stream = deferStream(async () => {
      calls++;
      return streamOf(['first', 'second']);
    });

    assert.deepEqual(await Array.fromAsync(stream), ['first', 'second']);
    assert.equal(calls, 1);
  });

  it('rejects the read when setup fails and retries setup on the next read', async () => {
    const failure = new Error('setup failed');
    let calls = 0;
    const stream = deferStream(async () => {
      calls++;
      if (calls === 1) throw failure;
      return streamOf(['ready']);
    });

    await assert.rejects(stream.next(), failure);
    assert.deepEqual(await stream.next(), { value: 'ready', done: false });
    assert.equal(calls, 2);
    assert.equal((await stream.next()).done, true);
    assert.equal(calls, 2);
  });

  it('closes the active inner stream only once', async () => {
    let closes = 0;
    const stream = deferStream(async () => ({
      [Symbol.asyncIterator]() { return this; },
      async next() { return { value: 1, done: false }; },
      async return() { closes++; return { done: true }; },
    }));

    assert.deepEqual(await stream.next(), { value: 1, done: false });
    await stream.return();
    await stream.return();
    assert.equal(closes, 1);
    assert.equal((await stream.next()).done, true);
  });
});

describe('deferStream cancellation', () => {
  it('does not call the factory after return before the first read', async () => {
    let calls = 0;
    const stream = deferStream(async () => {
      calls++;
      return pushStream((sink) => sink.push(1));
    });

    await stream.return();
    assert.deepEqual(await stream.next(), { done: true, value: undefined });
    assert.equal(calls, 0);
  });

  it('closes pending setup once without reading the resulting iterator', async () => {
    let resolve;
    let calls = 0;
    let reads = 0;
    let closes = 0;
    const stream = deferStream(() => {
      calls++;
      return new Promise(r => { resolve = r; });
    });

    const first = stream.next();
    await stream.return();
    resolve({
      [Symbol.asyncIterator]() { return this; },
      async next() { reads++; return { done: false, value: 1 }; },
      async return() { closes++; return { done: true }; },
    });

    assert.deepEqual(await first, { done: true, value: undefined });
    await stream.return();
    assert.deepEqual(await stream.next(), { done: true, value: undefined });
    assert.deepEqual([calls, reads, closes], [1, 0, 1]);
  });
});

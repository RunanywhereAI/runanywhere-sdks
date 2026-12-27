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
  pushStream,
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

import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { streamFactory } from '../src/streams/_streamFactory.ts';

function createFakeTransport({ onCancel } = {}) {
  let active = null;
  let subscribeCalls = 0;
  let cancelCalls = 0;
  let lastReq = null;

  const transport = {
    subscribe(req, onMessage, onError, onDone) {
      subscribeCalls++;
      lastReq = req;
      const callbacks = { onMessage, onError, onDone };
      active = callbacks;
      return () => {
        cancelCalls++;
        onCancel?.(callbacks);
      };
    },
  };

  return {
    transport,
    get subscribeCalls() {
      return subscribeCalls;
    },
    get cancelCalls() {
      return cancelCalls;
    },
    get lastReq() {
      return lastReq;
    },
    emit(msg) {
      active.onMessage(msg);
    },
    fail(err) {
      active.onError(err);
    },
    done() {
      active.onDone();
    },
  };
}

describe('streamFactory', () => {
  it('resolves a pending next() with done:true when return() is called', { timeout: 1000 }, async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 1 })[Symbol.asyncIterator]();

    const pending = iterator.next();
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await pending, { value: undefined, done: true });
    assert.equal(fake.cancelCalls, 1);
  });

  it('resolves multiple pending next() waiters when return() is called', { timeout: 1000 }, async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 1 })[Symbol.asyncIterator]();

    const first = iterator.next();
    const second = iterator.next();
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await first, { value: undefined, done: true });
    assert.deepEqual(await second, { value: undefined, done: true });
  });

  it('discards buffered messages on return() and does not deliver them to later next()', async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 2 })[Symbol.asyncIterator]();

    fake.emit('delivered');
    assert.deepEqual(await iterator.next(), { value: 'delivered', done: false });

    fake.emit('buffered-1');
    fake.emit('buffered-2');
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
    assert.equal(fake.cancelCalls, 1);
  });

  it('immediately resolves subsequent next() calls with done:true after return()', { timeout: 1000 }, async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 3 })[Symbol.asyncIterator]();

    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('ignores messages and errors arriving after return()', async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 4 })[Symbol.asyncIterator]();

    assert.deepEqual(await iterator.return(), { value: undefined, done: true });

    fake.emit('late-message');
    fake.fail(new Error('late-error'));
    fake.done();

    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('is idempotent when return() is called before next() or multiple times', { timeout: 1000 }, async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 5 })[Symbol.asyncIterator]();

    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
    assert.equal(fake.subscribeCalls, 1);
    assert.equal(fake.cancelCalls, 1);
  });

  it('ignores re-entrant messages and errors fired synchronously inside cancel()', async () => {
    const fake = createFakeTransport({
      onCancel(callbacks) {
        callbacks.onMessage('reentrant-msg');
        callbacks.onError(new Error('reentrant-err'));
        callbacks.onDone();
      },
    });
    const iterator = streamFactory(fake.transport, { id: 6 })[Symbol.asyncIterator]();

    const pending = iterator.next();
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await pending, { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
    assert.equal(fake.cancelCalls, 1);
  });

  it('clears a buffered error when closed via return()', async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 7 })[Symbol.asyncIterator]();

    fake.fail(new Error('pre-return failure'));
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('delivers messages in FIFO order, ends on onDone(), and ignores post-done callbacks', async () => {
    const fake = createFakeTransport();
    const req = { id: 8 };
    const iterator = streamFactory(fake.transport, req)[Symbol.asyncIterator]();

    assert.equal(fake.lastReq, req);

    const parked = iterator.next();
    fake.emit('first');
    fake.emit('second');
    fake.done();
    fake.emit('after-done');
    fake.fail(new Error('after-done-error'));

    assert.deepEqual(await parked, { value: 'first', done: false });
    assert.deepEqual(await iterator.next(), { value: 'second', done: false });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('surfaces onError() to parked and subsequent next() calls until return()', async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 9 })[Symbol.asyncIterator]();
    const failure = new Error('transport failure');

    const parked = iterator.next();
    fake.fail(failure);

    await assert.rejects(parked, (err) => err === failure);
    await assert.rejects(iterator.next(), (err) => err === failure);
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('keeps iterable and iterator methods as own properties for contextBridge', () => {
    const fake = createFakeTransport();
    const iterable = streamFactory(fake.transport, { id: 10 });
    assert.equal(Object.hasOwn(iterable, Symbol.asyncIterator), true);

    const iterator = iterable[Symbol.asyncIterator]();
    assert.equal(Object.hasOwn(iterator, 'next'), true);
    assert.equal(Object.hasOwn(iterator, 'return'), true);
  });

  it('still closes cleanly if cancel() throws synchronously inside return()', { timeout: 1000 }, async () => {
    const fake = createFakeTransport({
      onCancel() {
        throw new Error('cancel teardown failed');
      },
    });
    const iterator = streamFactory(fake.transport, { id: 11 })[Symbol.asyncIterator]();

    const pending = iterator.next();
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await pending, { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.equal(fake.cancelCalls, 1);
  });

  it('handles synchronous onMessage and onDone during subscribe()', async () => {
    let cancelCalls = 0;
    const transport = {
      subscribe(_req, onMessage, _onError, onDone) {
        onMessage('sync-1');
        onMessage('sync-2');
        onDone();
        return () => {
          cancelCalls++;
        };
      },
    };

    const iter1 = streamFactory(transport, { id: 12 })[Symbol.asyncIterator]();
    assert.deepEqual(await iter1.next(), { value: 'sync-1', done: false });
    assert.deepEqual(await iter1.next(), { value: 'sync-2', done: false });
    assert.deepEqual(await iter1.next(), { value: undefined, done: true });

    const iter2 = streamFactory(transport, { id: 13 })[Symbol.asyncIterator]();
    assert.deepEqual(await iter2.return(), { value: undefined, done: true });
    assert.deepEqual(await iter2.next(), { value: undefined, done: true });
    assert.equal(cancelCalls, 1);
  });

  it('propagates synchronous errors thrown by transport.subscribe()', () => {
    const boom = new Error('subscribe failed');
    const transport = {
      subscribe() {
        throw boom;
      },
    };

    const iterable = streamFactory(transport, { id: 14 });
    assert.throws(() => iterable[Symbol.asyncIterator](), (err) => err === boom);
  });

  it('drains pre-error messages but ignores messages and errors arriving after onError()', async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 15 })[Symbol.asyncIterator]();
    const firstError = new Error('first failure');

    fake.emit('before-error');
    fake.fail(firstError);
    fake.emit('after-error');
    fake.fail(new Error('second failure'));

    assert.deepEqual(await iterator.next(), { value: 'before-error', done: false });
    await assert.rejects(iterator.next(), (err) => err === firstError);
    assert.deepEqual(await iterator.return(), { value: undefined, done: true });
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });

  it('handles concurrent return() calls while next() waiters are pending', { timeout: 1000 }, async () => {
    const fake = createFakeTransport();
    const iterator = streamFactory(fake.transport, { id: 16 })[Symbol.asyncIterator]();

    const p1 = iterator.next();
    const p2 = iterator.next();
    const [r1, r2, n1, n2] = await Promise.all([
      iterator.return(),
      iterator.return(),
      p1,
      p2,
    ]);

    assert.deepEqual(r1, { value: undefined, done: true });
    assert.deepEqual(r2, { value: undefined, done: true });
    assert.deepEqual(n1, { value: undefined, done: true });
    assert.deepEqual(n2, { value: undefined, done: true });
    assert.equal(fake.cancelCalls, 1);
  });
});

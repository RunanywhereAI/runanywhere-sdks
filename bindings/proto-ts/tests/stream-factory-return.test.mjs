import assert from 'node:assert/strict';
import { test } from 'node:test';
import { streamFactory } from '../src/streams/_streamFactory.ts';

const end = { value: undefined, done: true };

function openStream(onCancel = () => {}) {
  let handlers;
  let cancels = 0;
  const iterator = streamFactory({
    subscribe(_req, send, fail, finish) {
      handlers = { send, fail, finish };
      return () => { cancels++; onCancel(handlers); };
    },
  }, {})[Symbol.asyncIterator]();
  return { iterator, ...handlers, cancels: () => cancels };
}

test('return settles outstanding reads without an onDone callback', async () => {
  const { iterator, cancels } = openStream();
  const first = iterator.next();
  const second = iterator.next();
  assert.deepEqual(await iterator.return(), end);
  // Both reads must already be settled, without waiting for the transport.
  for (const read of [first, second, iterator.next()]) {
    assert.deepEqual(await Promise.race([read, Promise.resolve('pending')]), end);
  }
  await iterator.return();
  assert.equal(cancels(), 1);
});

test('return drops buffered messages and ignores callbacks during and after detach', async () => {
  const { iterator, send, fail } = openStream(h => h.send('during detach'));
  send('buffered');
  await iterator.return();
  send('after detach');
  fail(new Error('late transport error'));
  assert.deepEqual(await iterator.next(), end);
});

test('natural completion still drains buffered messages; transport errors still reject', async () => {
  const { iterator, send, finish } = openStream();
  send('first message');
  send('last message');
  finish();
  assert.deepEqual(await iterator.next(), { value: 'first message', done: false });
  assert.deepEqual(await iterator.next(), { value: 'last message', done: false });
  assert.deepEqual(await iterator.next(), end);

  const other = openStream();
  const pending = other.iterator.next();
  const failure = new Error('transport error');
  other.fail(failure);
  await assert.rejects(pending, failure);
  await assert.rejects(other.iterator.next(), failure);
});

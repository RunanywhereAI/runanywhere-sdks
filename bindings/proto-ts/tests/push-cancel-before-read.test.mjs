import assert from 'node:assert/strict';
import { test } from 'node:test';
import { pushStream } from '../src/streams/push.ts';

test('return before the first read prevents producer startup', async () => {
  let starts = 0;
  let cancels = 0;
  const stream = pushStream(
    () => { starts++; },
    () => { cancels++; },
  );

  await stream.return();
  assert.deepEqual(await stream.next(), { value: undefined, done: true });
  assert.equal(starts, 0);
  assert.equal(cancels, 0);
});

test('return after the first read still cancels the active producer', async () => {
  let cancels = 0;
  const stream = pushStream(
    sink => { sink.push('first'); },
    () => { cancels++; },
  );

  assert.deepEqual(await stream.next(), { value: 'first', done: false });
  await stream.return();
  await stream.return();
  assert.deepEqual(await stream.next(), { value: undefined, done: true });
  assert.equal(cancels, 1);
});

// The order of the starts and shutdowns that an app asks for without waiting for them.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { setImmediate } from 'node:timers/promises';

import { StartOrder } from '../../dist/api/start-order';

/** Work that is over when the test says so, and what has begun. */
function work() {
  const begun: string[] = [];
  const finish: Record<string, () => void> = {};
  const run = (name: string) => () => {
    begun.push(name);
    return new Promise<void>((resolve) => (finish[name] = resolve));
  };
  return { begun, finish, run };
}

test('each waits for the last one of the other kind, also when an older one is over', async () => {
  const { begun, finish, run } = work();
  const order = new StartOrder();
  const asked = [
    order.start(run('first start')),
    order.end(run('first end')),
    order.start(run('second start')),
  ];
  finish['first start']();
  await setImmediate();
  assert.deepEqual(begun, ['first start', 'first end']);

  asked.push(order.end(run('second end')));
  await setImmediate();
  assert.deepEqual(begun, ['first start', 'first end'], 'it waits for the second start');
  finish['first end']();
  await setImmediate();
  finish['second start']();
  await setImmediate();
  assert.deepEqual(begun, ['first start', 'first end', 'second start', 'second end']);
  finish['second end']();
  await Promise.all(asked);
});

test('one that has nothing to wait for begins at once', async () => {
  const { begun, finish, run } = work();
  const order = new StartOrder();
  const end = order.end(run('end'));
  finish.end();
  await end;
  const start = order.start(run('start'));
  assert.deepEqual(begun, ['end', 'start']);
  finish.start();
  await start;
});

test('a start fails with the shutdown that it waits for, and nothing fails with a start', async () => {
  const { begun, run, finish } = work();
  const order = new StartOrder();
  const failed = (name: string) => assert.rejects(order.start(() => Promise.reject(new Error(name))));
  const start = failed('start');
  const sorted = [order.afterAll(run('sign-out')), order.end(run('end'))];
  await setImmediate();
  assert.deepEqual(begun, ['sign-out', 'end']);
  finish['sign-out']();
  finish.end();
  await Promise.all([start, ...sorted]);

  const end = order.end(() => Promise.reject(new Error('busy')));
  const next = order.start(run('next start'));
  await Promise.all([assert.rejects(end, /busy/), assert.rejects(next, /busy/)]);
  assert.deepEqual(begun, ['sign-out', 'end']);
});

test('anything else waits for all that was asked for, also for a shutdown that fails', async () => {
  const { begun, finish, run } = work();
  const order = new StartOrder();
  const start = order.start(run('start'));
  const end = assert.rejects(
    order.end(async () => {
      await run('end')();
      throw new Error('busy');
    }),
    /busy/
  );
  const signOut = order.afterAll(run('sign-out'));
  finish.start();
  await setImmediate();
  assert.deepEqual(begun, ['start', 'end'], 'it waits for the shutdown too');
  finish.end();
  await setImmediate();
  assert.deepEqual(begun, ['start', 'end', 'sign-out']);
  finish['sign-out']();
  await Promise.all([start, end, signOut]);
});

test('what waits already comes before what the app does when it is over', async () => {
  const { begun, finish, run } = work();
  const order = new StartOrder();
  const end = order.end(run('end'));
  const next = end.then(() => order.start(run('asked for when it was over')));
  const start = order.start(run('start'));
  finish.end();
  await setImmediate();
  assert.deepEqual(begun, ['end', 'start', 'asked for when it was over']);
  finish.start();
  finish['asked for when it was over']();
  await Promise.all([next, start]);

  const again = order
    .start(() => Promise.reject(new Error('refused')))
    .catch(() => order.start(run('second try')));
  const signOut = order.afterAll(run('sign-out'));
  await setImmediate();
  assert.deepEqual(begun.slice(3), ['sign-out', 'second try']);
  finish['sign-out']();
  finish['second try']();
  await Promise.all([again, signOut]);
});

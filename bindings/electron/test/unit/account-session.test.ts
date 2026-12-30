// Who stays signed out after a host crash. All windows share one utility host, so each
// test here is one NativeBackend that gets the requests of several of them.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { setImmediate } from 'node:timers/promises';

import { SDKError } from '@runanywhere/proto-ts/errors';
import { SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

import { AccountSession } from '../../dist/api/account-session';
import type { ControlPlaneRequest } from '../../dist/api/backend';
import { NativeBackend } from '../../dist/api/native-backend';
import type { NativeAddon } from '../../dist/bridge';

const START = { apiKey: 'key' } as ControlPlaneRequest;
const RESTORE = { ...START, restoring: true };
const SIGNED_IN = SdkInitResult.encode(
  SdkInitResult.fromPartial({ httpApplicable: true, hasCompletedHttpSetup: true })
).finish();
const REFUSED = SdkInitResult.encode(
  SdkInitResult.fromPartial({ error: SDKError.fromPartial({ message: 'not https' }) })
).finish();

/** A backend over a stand-in addon, and what that was asked to do, in order. */
function host({ signedOut = false, started = SIGNED_IN, reported = Promise.resolve() } = {}) {
  const calls: string[] = [];
  const reports: boolean[] = [];
  /** Native work takes a moment, on another thread. */
  const run = async <T>(name: string, result: T): Promise<T> => {
    calls.push(`${name} begins`);
    await setImmediate();
    calls.push(`${name} ends`);
    return result;
  };
  const addon = {
    configureControlPlane: (...args: unknown[]) =>
      run(args[12] ? 'sign-in' : 'start without a sign-in', started),
    retryControlPlane: () => run('retry', SIGNED_IN),
    clearAuth: () => run('sign-out', undefined),
    initialize: () => run('native start', undefined),
    voiceCreateProto: async () => 1,
    voiceDestroyProto: () => run('voice close', undefined),
    shutdown: () => run('shutdown', undefined),
  } as unknown as NativeAddon;
  const account = new AccountSession(signedOut, (now) => {
    reports.push(now);
    return reported;
  });
  return { backend: new NativeBackend(addon, account), calls, reports };
}

async function messageOf(result: Promise<Uint8Array>): Promise<string> {
  const { error, warning } = SdkInitResult.decode(await result);
  return error?.message ?? warning;
}

/** All windows come back at once, and another one a moment later. */
async function restoreWindows(backend: NativeBackend, request = RESTORE): Promise<string[]> {
  const windows = [request, request].map((window) => backend.configureControlPlane(window));
  const messages = await Promise.all(windows.map(messageOf));
  return [...messages, await messageOf(backend.configureControlPlane(request))];
}

test('a host that replaces another one signs in once for all windows', async () => {
  const { backend, calls, reports } = host();
  assert.deepEqual(await restoreWindows(backend), ['', '', '']);
  assert.deepEqual(calls, ['sign-in begins', 'sign-in ends']);
  assert.deepEqual(reports, []);
});

test('a host that replaces one the app signed out of asks for no token, for any window', async () => {
  const { backend, calls, reports } = host({ signedOut: true });
  assert.deepEqual(await restoreWindows(backend), ['signed out', 'signed out', 'signed out']);
  assert.deepEqual(calls, ['start without a sign-in begins', 'start without a sign-in ends']);
  assert.deepEqual(reports, []);
});

test('without an account a host is started for its telemetry, also after a sign-out', async () => {
  const { backend, calls } = host({ signedOut: true });
  assert.deepEqual(await restoreWindows(backend, { ...RESTORE, apiKey: '' }), ['', '', '']);
  assert.deepEqual(calls, ['sign-in begins', 'sign-in ends']);
});

test('a window that comes back late does not replace the account of a new start', async () => {
  const { backend, calls } = host();
  await backend.configureControlPlane({ ...START, apiKey: 'another key' });
  assert.equal(await messageOf(backend.configureControlPlane(RESTORE)), '');
  assert.deepEqual(calls, ['sign-in begins', 'sign-in ends']);
});

for (const [name, failure, check] of [
  [
    'could not be restored',
    () => Promise.reject(new Error('no transport')),
    (first: Promise<string>) => assert.rejects(first, /no transport/),
  ],
  [
    'was refused by the core',
    async () => REFUSED,
    async (first: Promise<string>) => assert.equal(await first, 'not https'),
  ],
] as const) {
  test(`the next window tries again when the host ${name}`, async () => {
    const answers = [failure, async () => SIGNED_IN];
    const backend = new NativeBackend({
      configureControlPlane: () => answers.shift()?.(),
    } as unknown as NativeAddon);
    await check(messageOf(backend.configureControlPlane(RESTORE)));
    assert.equal(await messageOf(backend.configureControlPlane(RESTORE)), '');
    assert.equal(answers.length, 0);
  });
}

test('a window that starts during a shutdown waits for all of it', async () => {
  const { backend, calls } = host();
  await backend.voiceOpen(new Uint8Array());
  const shutdown = backend.shutdown();
  await backend.initialize();
  await backend.configureControlPlane(START);
  await shutdown;
  assert.deepEqual(
    calls,
    ['voice close', 'shutdown', 'native start', 'sign-in'].flatMap((name) => [
      `${name} begins`,
      `${name} ends`,
    ])
  );
});

test('a host that was shut down is started again', async () => {
  const { backend, calls } = host();
  await backend.configureControlPlane(RESTORE);
  await backend.shutdown();
  await backend.configureControlPlane(RESTORE);
  assert.deepEqual(
    calls.filter((call) => call.endsWith('begins')),
    ['sign-in begins', 'shutdown begins', 'sign-in begins']
  );
});

test('a shutdown waits for a sign-in, and a window that comes back after it starts the host', async () => {
  const { backend, calls } = host();
  await backend.configureControlPlane(RESTORE);
  await Promise.all([
    backend.retryControlPlane(),
    backend.shutdown(),
    backend.configureControlPlane(RESTORE),
  ]);
  assert.deepEqual(calls.slice(2), [
    'retry begins',
    'retry ends',
    'shutdown begins',
    'shutdown ends',
    'sign-in begins',
    'sign-in ends',
  ]);
});

test('a sign-out in one window comes after a start that another one restores', async () => {
  const { backend, calls, reports } = host();
  const restored = backend.configureControlPlane(RESTORE);
  const signedOut = backend.clearAuth();
  const later = backend.configureControlPlane(RESTORE);
  assert.deepEqual(reports, [true], 'the main process knows before the host does it');
  assert.equal(await messageOf(restored), 'signed out', 'which is what comes next');
  await signedOut;
  assert.equal(await messageOf(later), 'signed out');
  assert.deepEqual(calls, [
    'sign-in begins',
    'sign-in ends',
    'sign-out begins',
    'sign-out ends',
  ]);
});

test('a window that comes back waits for the sign-out of another one', async () => {
  const { backend, calls } = host();
  await backend.configureControlPlane(RESTORE);
  const signedOut = backend.clearAuth();
  assert.equal(await messageOf(backend.configureControlPlane(RESTORE)), 'signed out');
  assert.equal(calls.at(-1), 'sign-out ends');
  await signedOut;
});

test('a window that comes back between a sign-out and a retry is told of the sign-out', async () => {
  const { backend } = host();
  await backend.configureControlPlane(RESTORE);
  const signedOut = backend.clearAuth();
  const restored = backend.configureControlPlane(RESTORE);
  const retried = backend.retryControlPlane();
  assert.equal(await messageOf(restored), 'signed out');
  await signedOut;
  assert.deepEqual(await backend.configureControlPlane(RESTORE), await retried);
});

test('a window that is being restored is told of the sign-out, another one of the retry', async () => {
  const { backend, calls } = host({ signedOut: true });
  const restored = backend.configureControlPlane(RESTORE);
  const retried = backend.retryControlPlane();
  const later = backend.configureControlPlane(RESTORE);
  assert.equal(await messageOf(restored), 'signed out');
  assert.deepEqual(await later, await retried);
  assert.deepEqual(
    calls.filter((call) => call.endsWith('begins')),
    ['start without a sign-in begins', 'retry begins']
  );
});

for (const [name, signIn] of [
  ['auth.retry()', (backend: NativeBackend) => backend.retryControlPlane()],
  ['a start', (backend: NativeBackend) => backend.configureControlPlane(START)],
] as const) {
  test(`${name} signs in again, also for the next host`, async () => {
    const { backend, calls, reports } = host({ signedOut: true });
    await signIn(backend);
    assert.deepEqual(reports, [false]);
    assert.equal(await messageOf(backend.configureControlPlane(RESTORE)), '');
    assert.equal(calls.length, 2, 'the window that comes back shares that answer');
  });
}

for (const [name, signedOut, request] of [
  ['a sign-out', false, (backend: NativeBackend) => backend.clearAuth()],
  ['a sign-out that was asked for twice', false, (backend: NativeBackend) => {
    void backend.clearAuth();
    return backend.clearAuth();
  }],
  ['a sign-in', true, (backend: NativeBackend) => backend.retryControlPlane()],
  ['a window that comes back after a sign-out', false, (backend: NativeBackend) => {
    void backend.clearAuth();
    return backend.configureControlPlane(RESTORE);
  }],
] as const) {
  test(`${name} is not done before the main process knows of it`, async () => {
    let confirm = () => {};
    const reported = new Promise<void>((resolve) => (confirm = resolve));
    const { backend, calls } = host({ signedOut, reported });
    let done = false;
    const answer = request(backend).then(() => (done = true));
    await backend.shutdown(); // comes after the request itself
    await setImmediate();
    assert.equal(calls.at(-1), 'shutdown ends');
    assert.equal(done, false);
    confirm();
    await answer;
  });
}

test('options that the core refuses are reported, also when the app signed out', async () => {
  const { backend } = host({ signedOut: true, started: REFUSED });
  assert.equal(await messageOf(backend.configureControlPlane(RESTORE)), 'not https');
});

test('a sign-out that failed does not hold up the next sign-in', async () => {
  const broken = new NativeBackend({
    clearAuth: () => {
      throw new Error('keychain');
    },
    retryControlPlane: async () => SIGNED_IN,
  } as unknown as NativeAddon);
  await assert.rejects(broken.clearAuth(), /keychain/);
  assert.equal(await messageOf(broken.retryControlPlane()), '');
});

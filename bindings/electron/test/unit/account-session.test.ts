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

/** A backend over a stand-in addon, and what that was asked to do, in order. */
function host({ signedOut = false, started = SIGNED_IN } = {}) {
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
  } as unknown as NativeAddon;
  const account = new AccountSession(signedOut, (now) => reports.push(now));
  return { backend: new NativeBackend(addon, account), calls, reports };
}

async function messageOf(result: Promise<Uint8Array>): Promise<string> {
  const { error, warning } = SdkInitResult.decode(await result);
  return error?.message ?? warning;
}

test('a host that replaces one the app signed out of asks for no token, for any window', async () => {
  const { backend, calls, reports } = host({ signedOut: true });
  const windows = [RESTORE, { ...RESTORE, apiKey: '' }, RESTORE];
  const messages = windows.map((request) => messageOf(backend.configureControlPlane(request)));
  assert.deepEqual(await Promise.all(messages), ['signed out', '', 'signed out']);
  assert.deepEqual(calls, [
    'start without a sign-in begins',
    'start without a sign-in ends',
    'sign-in begins', // without an account, which only sends telemetry
    'sign-in ends',
    'start without a sign-in begins',
    'start without a sign-in ends',
  ]);
  assert.deepEqual(reports, []);
});

test('a sign-out in one window comes after a start that another one restores', async () => {
  const { backend, calls, reports } = host();
  const restored = backend.configureControlPlane(RESTORE);
  const signedOut = backend.clearAuth();
  const later = backend.configureControlPlane(RESTORE);
  assert.deepEqual(reports, [true], 'the main process knows before the host does it');
  assert.equal(await messageOf(restored), '');
  await signedOut;
  assert.equal(await messageOf(later), 'signed out');
  assert.deepEqual(calls, [
    'sign-in begins',
    'sign-in ends',
    'sign-out begins',
    'sign-out ends',
    'start without a sign-in begins',
    'start without a sign-in ends',
  ]);
});

for (const [name, signIn] of [
  ['auth.retry()', (backend: NativeBackend) => backend.retryControlPlane()],
  ['a start', (backend: NativeBackend) => backend.configureControlPlane(START)],
] as const) {
  test(`${name} signs in again, and so does the next host`, async () => {
    const { backend, calls, reports } = host({ signedOut: true });
    await signIn(backend);
    assert.deepEqual(reports, [false]);
    await backend.configureControlPlane(RESTORE);
    assert.equal(calls.at(-1), 'sign-in ends');
  });
}

test('options that the core refuses are reported, also when the app signed out', async () => {
  const refused = SdkInitResult.encode(
    SdkInitResult.fromPartial({ error: SDKError.fromPartial({ message: 'not https' }) })
  ).finish();
  const { backend } = host({ signedOut: true, started: refused });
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

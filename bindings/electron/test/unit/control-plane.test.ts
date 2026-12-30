// Which backend `initialize()` talks to when the caller leaves things out, and
// what `auth.state()` says about it. The native side is a stand-in here;
// test/feature/telemetry-auth.feature.test.ts runs the real one.
import assert from 'node:assert/strict';
import { test } from 'node:test';

import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';
import { SdkInitPhase1Request, SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

import type { ControlPlaneRequest, RaBackend } from '../../dist/api/backend';
import { createRunAnywhere } from '../../dist/api/facade';
import type { InitializeOptions, RunAnywhereApi } from '../../dist/api/facade';

const BAKED_URL = 'https://baked.example.test';
const KEY = { apiKey: 'key', baseUrl: 'https://backend.example.test' };

/** Start the SDK over a backend that accepts everything, and keep what it was asked. */
async function start(options?: InitializeOptions, bakedUrl = BAKED_URL, onSignIn?: (sdk: RunAnywhereApi) => void) {
  const requests: ControlPlaneRequest[] = [];
  let hasToken = false;
  const signIn = (): Uint8Array => {
    hasToken = Boolean(requests[0].apiKey);
    return SdkInitResult.encode(
      SdkInitResult.create({ httpApplicable: true, hasCompletedHttpSetup: true })
    ).finish();
  };
  const loseToken = async (): Promise<void> => {
    hasToken = false;
  };
  const backend = {
    initialize: async () => undefined,
    version: async () => '0.0.0',
    secureGet: async () => null,
    devicePersistentId: async () => 'device-1',
    hasControlPlane: async () => true,
    devStagingBaseUrl: async () => bakedUrl,
    configureControlPlane: async (request: ControlPlaneRequest) => {
      requests.push(request);
      onSignIn?.(sdk);
      return signIn();
    },
    retryControlPlane: async () => signIn(),
    clearAuth: loseToken,
    authState: async () => ({ authenticated: hasToken }),
  } as unknown as RaBackend;
  const sdk = createRunAnywhere(backend);
  await sdk.initialize(options);
  return { sdk, request: requests[0], state: await sdk.auth.state(), loseToken };
}

for (const options of [undefined, {}, { apiKey: ' ', baseUrl: ' ' }]) {
  test(`initialize(${JSON.stringify(options) ?? ''}) means keyless development`, async () => {
    const { sdk, request, state } = await start(options);

    assert.equal(sdk.environment, 'development');
    assert.equal(request.environment, 0);
    assert.equal(request.apiKey, '');
    assert.equal(request.baseUrl, BAKED_URL);
    const phase1 = SdkInitPhase1Request.decode(request.phase1Bytes);
    assert.equal(phase1.environment, SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT);
    assert.equal(phase1.baseUrl, BAKED_URL);

    assert.equal(state.status, 'disabled', 'without an account there is no live token');
    assert.equal(state.authenticated, false);
  });
}

test('without a baked URL the control plane is disabled when nothing is given', async () => {
  const { request, state } = await start({}, '');
  assert.equal(request, undefined);
  assert.equal(state.status, 'disabled');
});

test('an explicit production environment without a key sends nothing', async () => {
  for (const options of [
    { environment: 'production' as const },
    { environment: 'production' as const, baseUrl: KEY.baseUrl },
  ]) {
    const { sdk, request, state } = await start(options);
    assert.equal(sdk.environment, 'production');
    assert.equal(request, undefined);
    assert.equal(state.status, 'disabled');
  }
});

test('a key and a URL mean production on that URL', async () => {
  const { sdk, request, state } = await start(KEY);
  assert.equal(sdk.environment, 'production');
  assert.equal(request.environment, 2);
  assert.equal(request.apiKey, KEY.apiKey);
  assert.equal(request.baseUrl, KEY.baseUrl);
  assert.equal(state.status, 'authenticated');
});

test('an explicit development environment keeps the key and the URL', async () => {
  const { sdk, request } = await start({ ...KEY, environment: 'development' });
  assert.equal(sdk.environment, 'development');
  assert.equal(request.apiKey, KEY.apiKey);
  assert.equal(request.baseUrl, KEY.baseUrl);
});

test('auth.state() says so when the core lost the token later', async () => {
  const { sdk, loseToken } = await start(KEY);
  await loseToken();
  const { status, message } = await sdk.auth.state();
  assert.deepEqual(
    { status, message },
    { status: 'offline', message: 'the access token could not be renewed' }
  );
});

test('auth.clear() signs out until the app signs in again', async () => {
  const { sdk } = await start(KEY);
  await sdk.auth.clear();
  const { status, message } = await sdk.auth.state();
  assert.deepEqual({ status, message }, { status: 'offline', message: 'signed out' });
  assert.equal((await sdk.auth.retry()).status, 'authenticated');
});

test('auth.clear() during the first sign-in signs out after it', async () => {
  let cleared: Promise<void> | undefined;
  const { sdk } = await start(KEY, BAKED_URL, (starting) => {
    cleared = starting.auth.clear();
  });
  await cleared;
  const { authenticated, message } = await sdk.auth.state();
  assert.deepEqual({ authenticated, message }, { authenticated: false, message: 'signed out' });
});

test('auth.clear() without an account changes nothing', async () => {
  const { sdk, state } = await start();
  await sdk.auth.clear();
  assert.deepEqual(await sdk.auth.state(), state);
});

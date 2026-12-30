// Which backend `initialize()` talks to when the caller leaves things out, and
// what `auth.state()` says about it. The native side is a stand-in here;
// test/feature/telemetry-auth.feature.test.ts runs the real one.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { setImmediate } from 'node:timers/promises';

import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';
import { SdkInitPhase1Request, SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

import type { ControlPlaneRequest, RaBackend } from '../../dist/api/backend';
import { createFacade, createRunAnywhere } from '../../dist/api/facade';
import type { InitializeOptions, RunAnywhereApi } from '../../dist/api/facade';

const BAKED_URL = 'https://baked.example.test';
const KEY = { apiKey: 'key', baseUrl: 'https://backend.example.test' };

/** What the app does while the SDK starts. */
interface DuringStart {
  onNativeStart?: (sdk: RunAnywhereApi) => void;
  onSignIn?: (sdk: RunAnywhereApi) => void;
}

/** Start the SDK over a backend that accepts everything, and keep what it was asked. */
async function start(options?: InitializeOptions, bakedUrl = BAKED_URL, during: DuringStart = {}) {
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
    initialize: async () => {
      await setImmediate(); // the real one runs on another thread
      during.onNativeStart?.(sdk);
    },
    version: async () => '0.0.0',
    secureGet: async () => null,
    devicePersistentId: async () => 'device-1',
    hasControlPlane: async () => true,
    devStagingBaseUrl: async () => bakedUrl,
    configureControlPlane: async (request: ControlPlaneRequest) => {
      requests.push(request);
      during.onSignIn?.(sdk);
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

for (const [moment, hook] of [
  ['the native start', 'onNativeStart'],
  ['the first sign-in', 'onSignIn'],
] as const) {
  test(`auth.clear() during ${moment} signs out after the start`, async () => {
    let cleared: Promise<void> | undefined;
    const { sdk } = await start(KEY, BAKED_URL, {
      [hook]: (starting: RunAnywhereApi) => {
        cleared = starting.auth.clear();
      },
    });
    await cleared;
    const { authenticated, message } = await sdk.auth.state();
    assert.deepEqual({ authenticated, message }, { authenticated: false, message: 'signed out' });
  });
}

test('auth.clear() without a start that worked is refused', async () => {
  const sdk = createRunAnywhere({
    initialize: async () => {
      throw new Error('no native core');
    },
  } as unknown as RaBackend);
  await assert.rejects(sdk.auth.clear());
  const starting = sdk.initialize(KEY);
  const cleared = assert.rejects(sdk.auth.clear());
  await assert.rejects(starting, /no native core/);
  await cleared;
});

test('auth.clear() without an account changes nothing', async () => {
  const { sdk, state } = await start();
  await sdk.auth.clear();
  assert.deepEqual(await sdk.auth.state(), state);
});

test('a restored start that fails still finds the local models', async () => {
  let searches = 0;
  const { api } = createFacade(
    {
      initialize: async () => undefined,
      version: async () => '0.0.0',
      secureGet: async () => null,
      devicePersistentId: async () => 'device-1',
      hasControlPlane: async () => true,
      configureControlPlane: async () => {
        throw new Error('refused');
      },
      modelRegistryDiscover: async () => {
        searches += 1;
        return new Uint8Array();
      },
      authState: async () => ({ authenticated: false }),
    } as unknown as RaBackend,
    { restoring: true }
  );
  await api.initialize(KEY);
  assert.equal((await api.auth.state()).message, 'refused');
  assert.equal(searches, 1);
});

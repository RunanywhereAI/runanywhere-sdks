import { afterEach, describe, expect, it, vi } from 'vitest';
import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

import { DeviceRegistrationAdapter } from '../../../src/Adapters/DeviceRegistrationAdapter';
import { BrowserStorageAnalyzerAdapter } from '../../../src/Adapters/StorageAdapter';
import { getBackendTelemetryRelay } from '../../../src/runtime/BackendWorkerHostRegistry';
import { CommonsModule } from '../../../src/runtime/CommonsModule';
import {
  getModuleForCapability,
  type EmscriptenRunanywhereModule,
} from '../../../src/runtime/EmscriptenModule';
import { BODY, createFakeTelemetryModule } from '../Adapters/fakeTelemetryModule';

vi.mock('../../../src/runtime/EmscriptenModule', async (importOriginal) => ({
  ...(await importOriginal<object>()),
  getModuleForCapability: vi.fn(),
}));

const RAC_ENV_DEVELOPMENT = '0';
const RAC_ENV_PRODUCTION = '2';

/** A loaded module whose other browser adapters do nothing. */
async function loadCommons(
  environment: SDKEnvironment,
  shutdown: (fake: ReturnType<typeof createFakeTelemetryModule>) => void = () => undefined,
) {
  const adapter = { cleanup: () => undefined };
  vi.spyOn(DeviceRegistrationAdapter, 'install')
    .mockReturnValue(adapter as unknown as DeviceRegistrationAdapter);
  vi.spyOn(BrowserStorageAnalyzerAdapter, 'install')
    .mockResolvedValue(adapter as unknown as BrowserStorageAnalyzerAdapter);
  const fake = createFakeTelemetryModule();
  vi.mocked(getModuleForCapability).mockReturnValue(
    Object.assign(fake.module, {
      _rac_shutdown: () => shutdown(fake),
    }) as unknown as EmscriptenRunanywhereModule,
  );
  const bridge = new CommonsModule();
  await bridge.ensureLoaded({ deviceId: 'web-device-id', environment, sdkVersion: '1.2.3' });
  return { bridge, fake };
}

describe('CommonsModule telemetry', () => {
  afterEach(() => {
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it.each([
    ['production waits for sign-in', SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION, RAC_ENV_PRODUCTION],
    ['development does not', SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT, RAC_ENV_DEVELOPMENT],
  ])('is installed for the module and the workers: %s', async (_name, environment, nativeEnvironment) => {
    const { bridge, fake } = await loadCommons(environment);

    expect(fake.createdWith).toEqual([nativeEnvironment, 'web-device-id', 'web', '1.2.3']);
    expect(getBackendTelemetryRelay()?.identity).toEqual({
      deviceId: 'web-device-id',
      sdkVersion: '1.2.3',
    });
    // Without a key in production there is never a sign-in to send with.
    expect(getBackendTelemetryRelay()?.isReady())
      .toBe(environment === SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT);

    bridge.shutdown();
    expect(getBackendTelemetryRelay()).toBeNull();
  });

  it('sends the batches that the core hands over while it shuts down', async () => {
    const post = vi.fn(async (_url: string, _request: RequestInit) => new Response('{}'));
    vi.stubGlobal('fetch', post);
    // The core sends the last events and the failed batches, then clears the URL.
    const { bridge, fake } = await loadCommons(
      SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
      ({ send, state }) => {
        send();
        state.baseURL = '';
      },
    );
    fake.state.baseURL = 'https://backend.example.test';

    bridge.shutdown();

    expect(post.mock.calls.map(([, request]) => request.body)).toEqual([BODY]);
  });
});

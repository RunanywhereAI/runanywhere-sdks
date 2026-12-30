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
import { createFakeTelemetryModule } from '../Adapters/fakeTelemetryModule';

vi.mock('../../../src/runtime/EmscriptenModule', async (importOriginal) => ({
  ...(await importOriginal<object>()),
  getModuleForCapability: vi.fn(),
}));

const RAC_ENV_DEVELOPMENT = '0';
const RAC_ENV_PRODUCTION = '2';

describe('CommonsModule telemetry', () => {
  afterEach(() => vi.restoreAllMocks());

  it.each([
    ['production waits for sign-in', SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION, RAC_ENV_PRODUCTION],
    ['development does not', SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT, RAC_ENV_DEVELOPMENT],
  ])('is installed for the module and the workers: %s', async (_name, environment, nativeEnvironment) => {
    const adapter = { cleanup: () => undefined };
    vi.spyOn(DeviceRegistrationAdapter, 'install')
      .mockReturnValue(adapter as unknown as DeviceRegistrationAdapter);
    vi.spyOn(BrowserStorageAnalyzerAdapter, 'install')
      .mockResolvedValue(adapter as unknown as BrowserStorageAnalyzerAdapter);
    const fake = createFakeTelemetryModule();
    vi.mocked(getModuleForCapability).mockReturnValue(
      Object.assign(fake.module, {
        _rac_shutdown: () => undefined,
      }) as unknown as EmscriptenRunanywhereModule,
    );
    const bridge = new CommonsModule();

    await bridge.ensureLoaded({ deviceId: 'web-device-id', environment, sdkVersion: '1.2.3' });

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
});

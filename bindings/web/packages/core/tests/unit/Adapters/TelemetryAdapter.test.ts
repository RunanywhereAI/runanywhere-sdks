import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

import { TelemetryAdapter, type TelemetryModule } from '../../../src/Adapters/TelemetryAdapter';
import {
  createTelemetryDelivery,
  type BackendStateModule,
  type TelemetryConfiguration,
} from '../../../src/Adapters/TelemetryDelivery';
import { BODY, createFakeTelemetryModule, ENDPOINT } from './fakeTelemetryModule';

function install(
  module: TelemetryModule & BackendStateModule,
  configuration: TelemetryConfiguration,
): TelemetryAdapter | null {
  return TelemetryAdapter.install(
    module,
    configuration,
    configuration.environment === SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
    createTelemetryDelivery(module, configuration),
  );
}

describe('TelemetryAdapter backend contract', () => {
  let fetchStub: ReturnType<typeof vi.fn>;
  let adapter: TelemetryAdapter | null;

  beforeEach(() => {
    adapter = null;
    fetchStub = vi.fn(async () => new Response('{}', { status: 200 }));
    vi.stubGlobal('fetch', fetchStub);
  });

  afterEach(() => {
    adapter?.uninstall();
    vi.unstubAllGlobals();
  });

  function sentRequest(): { url: string; method?: string; body: unknown; headers: Headers } {
    expect(fetchStub).toHaveBeenCalledOnce();
    const [url, init] = fetchStub.mock.calls[0] as [string, RequestInit];
    return { url, method: init.method, body: init.body, headers: new Headers(init.headers) };
  }

  it('keyless development: posts to the URL the core resolved, without credentials', async () => {
    const fake = createFakeTelemetryModule();
    adapter = install(fake.module, {
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
      sdkVersion: '1.2.3',
    });
    expect(fake.createdWith).toEqual(['0', 'web-device-id', 'web', '1.2.3']);

    // The core learns the URL after the adapter is installed, and asks for
    // authentication on every batch.
    fake.state.baseURL = 'https://baked.test/';
    // Left over from an earlier run with an account: not this run's to use.
    fake.state.accessToken = 'stale-jwt';
    fake.send(true);
    await vi.waitFor(() => expect(fake.completions).toEqual([{ batchId: 1, success: true, error: '' }]));

    const request = sentRequest();
    expect(request.url).toBe(`https://baked.test${ENDPOINT}`);
    expect(request.method).toBe('POST');
    expect(request.body).toBe(BODY);
    expect(request.headers.get('content-type')).toBe('application/json');
    expect(request.headers.get('accept')).toBe('application/json');
    expect(request.headers.get('x-platform')).toBe('web');
    expect(request.headers.get('x-sdk-client')).toBe('RunAnywhereSDK');
    expect(request.headers.get('x-sdk-version')).toBe('1.2.3');
    expect(request.headers.has('apikey')).toBe(false);
    expect(request.headers.has('authorization')).toBe(false);
  });

  it('with an API key: sends the key and the access token separately', async () => {
    const fake = createFakeTelemetryModule();
    fake.state.baseURL = 'https://backend.test';
    fake.state.accessToken = 'jwt';
    adapter = install(fake.module, {
      apiKey: 'test-key',
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
      sdkVersion: '1.2.3',
    });
    expect(fake.createdWith[0]).toBe('2');

    fake.send(true);

    const { headers } = sentRequest();
    expect(headers.get('apikey')).toBe('test-key');
    expect(headers.get('authorization')).toBe('Bearer jwt');
  });

  it('sends nothing until it is signed in, and never uses the API key as the bearer token', async () => {
    const fake = createFakeTelemetryModule();
    fake.state.baseURL = 'https://backend.test';
    adapter = install(fake.module, {
      apiKey: 'test-key',
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
      sdkVersion: '1.2.3',
    });

    fake.send(true);
    await vi.waitFor(() => expect(fake.completions).toEqual([
      { batchId: 1, success: false, error: 'not signed in yet' },
    ]));
    expect(fetchStub).not.toHaveBeenCalled();

    fake.state.accessToken = 'jwt';
    fake.send(true);
    expect(sentRequest().headers.get('authorization')).toBe('Bearer jwt');
  });

  it('production without a key sends nothing', async () => {
    const fake = createFakeTelemetryModule();
    fake.state.baseURL = 'https://backend.test';
    adapter = install(fake.module, {
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
      sdkVersion: '1.2.3',
    });

    fake.send(true);
    await vi.waitFor(() => expect(fake.completions).toEqual([
      { batchId: 1, success: false, error: 'not signed in yet' },
    ]));
    expect(fetchStub).not.toHaveBeenCalled();
  });

  it('reports each outcome for its own batch when the posts finish out of order', async () => {
    const fake = createFakeTelemetryModule();
    fake.state.baseURL = 'https://baked.test';
    adapter = install(fake.module, {
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
      sdkVersion: '1.2.3',
    });
    let answerFirst: (response: Response) => void = () => undefined;
    fetchStub.mockReturnValueOnce(new Promise<Response>((resolve) => { answerFirst = resolve; }));

    const first = fake.send(false);
    const second = fake.send(false);
    await vi.waitFor(() => expect(fake.completions).toHaveLength(1));
    answerFirst(new Response('no', { status: 503 }));
    await vi.waitFor(() => expect(fake.completions).toHaveLength(2));

    expect(fake.completions).toEqual([
      { batchId: second, success: true, error: '' },
      { batchId: first, success: false, error: 'HTTP 503' },
    ]);
  });

  it('reports a refused batch and a missing backend URL so the core can retry', async () => {
    const fake = createFakeTelemetryModule();
    adapter = install(fake.module, {
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
      sdkVersion: '1.2.3',
    });

    fake.send(false);
    await vi.waitFor(() => expect(fake.completions).toEqual([
      { batchId: 1, success: false, error: 'telemetry base URL unavailable' },
    ]));
    expect(fetchStub).not.toHaveBeenCalled();

    fake.state.baseURL = 'https://baked.test';
    fetchStub.mockResolvedValueOnce(new Response('no', { status: 503 }));
    fake.send(false);
    await vi.waitFor(() => {
      expect(fake.completions[1]).toEqual({ batchId: 2, success: false, error: 'HTTP 503' });
    });
  });

  it('sends what is still queued when it is uninstalled', () => {
    const fake = createFakeTelemetryModule();
    fake.state.baseURL = 'https://baked.test';
    adapter = install(fake.module, {
      deviceId: 'web-device-id',
      environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
      sdkVersion: '1.2.3',
    });
    fake.onFlush = () => fake.send(false);

    adapter?.uninstall();

    expect(sentRequest().url).toBe(`https://baked.test${ENDPOINT}`);
  });
});

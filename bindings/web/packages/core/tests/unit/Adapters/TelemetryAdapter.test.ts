import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

import { TelemetryAdapter, type TelemetryModule } from '../../../src/Adapters/TelemetryAdapter';
import {
  createTelemetryRoute,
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
    createTelemetryRoute(module, configuration).deliver,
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
    expect(init.redirect).toBe('error');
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

    // The core learns the URL after the adapter is installed.
    fake.state.baseURL = 'https://baked.test/';
    // Left over from an earlier run with an account: not this run's to use.
    fake.state.accessToken = 'stale-jwt';
    fake.send();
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

    fake.send();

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

    fake.send();
    await vi.waitFor(() => expect(fake.completions).toEqual([
      { batchId: 1, success: false, error: 'not signed in yet' },
    ]));
    expect(fetchStub).not.toHaveBeenCalled();

    fake.state.accessToken = 'jwt';
    fake.send();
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

    fake.send();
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

    const first = fake.send();
    const second = fake.send();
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

    fake.send();
    await vi.waitFor(() => expect(fake.completions).toEqual([
      { batchId: 1, success: false, error: 'telemetry base URL unavailable' },
    ]));
    expect(fetchStub).not.toHaveBeenCalled();

    fake.state.baseURL = 'https://baked.test';
    fetchStub.mockResolvedValueOnce(new Response('no', { status: 503 }));
    fake.send();
    await vi.waitFor(() => {
      expect(fake.completions[1]).toEqual({ batchId: 2, success: false, error: 'HTTP 503' });
    });
  });

  describe('when the access token is about to expire', () => {
    const REFRESH = '/api/v1/auth/sdk/refresh';
    const AUTHENTICATE = '/api/v1/auth/sdk/authenticate';

    function signedIn(): ReturnType<typeof createFakeTelemetryModule> {
      const fake = createFakeTelemetryModule();
      Object.assign(fake.state, {
        baseURL: 'https://backend.test',
        accessToken: 'old-jwt',
        refreshToken: 'refresh-1',
        deviceId: 'backend-device',
        expiring: true,
      });
      adapter = install(fake.module, {
        apiKey: 'test-key',
        deviceId: 'web-device-id',
        environment: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
        sdkVersion: '1.2.3',
      });
      return fake;
    }

    /** Answer each path with its own response; telemetry is accepted. */
    function answer(byPath: Record<string, () => Response | Promise<Response>>): void {
      fetchStub.mockImplementation(async (url: string) => {
        const path = new URL(url).pathname;
        return byPath[path]?.() ?? new Response('{}', { status: 200 });
      });
    }

    const tokens = (access: string, refresh: string, lifetime = 3600) => () => new Response(
      JSON.stringify({
        access_token: access,
        refresh_token: refresh,
        device_id: 'backend-device',
        expires_in: lifetime,
      }),
      { status: 200 },
    );

    function sent(path: string): Array<{ body: unknown; headers: Headers }> {
      return (fetchStub.mock.calls as Array<[string, RequestInit]>)
        .filter(([url]) => new URL(url).pathname === path)
        .map(([, init]) => ({ body: init.body, headers: new Headers(init.headers) }));
    }

    const bearers = () => sent(ENDPOINT).map(({ headers }) => headers.get('authorization'));

    it('refreshes it once for all waiting batches and sends them with the new one', async () => {
      const fake = signedIn();
      answer({ [REFRESH]: tokens('new-jwt', 'refresh-2') });

      fake.send();
      fake.send();
      // The third batch is the event the core publishes about the refresh.
      await vi.waitFor(() => expect(fake.completions).toHaveLength(3));

      expect(sent(REFRESH)).toHaveLength(1);
      expect(sent(REFRESH)[0].body).toBe('refresh:refresh-1');
      expect(sent(REFRESH)[0].headers.get('apikey')).toBe('test-key');
      expect(sent(REFRESH)[0].headers.has('authorization')).toBe(false);
      expect(bearers()).toEqual(['Bearer new-jwt', 'Bearer new-jwt', 'Bearer new-jwt']);
    });

    it.each([
      [30, 23_000],
      [10, 3_000],
    ])('renews a token that lives %d seconds before it is used after its end, but not at once', async (lifetime, later) => {
      vi.useFakeTimers({ toFake: ['Date'] });
      try {
        const fake = signedIn();
        answer({ [REFRESH]: tokens('short-jwt', 'refresh-2', lifetime) });
        fake.send();
        await vi.waitFor(() => expect(fake.completions).toHaveLength(2));

        // The core's flush timer sends the event about the renewal a few seconds later.
        vi.setSystemTime(Date.now() + 8_000);
        fake.send();
        await vi.waitFor(() => expect(fake.completions).toHaveLength(3));
        expect(sent(REFRESH)).toHaveLength(1);
        expect(new Set(bearers())).toEqual(new Set(['Bearer short-jwt']));

        answer({ [REFRESH]: tokens('new-jwt', 'refresh-3') });
        vi.setSystemTime(Date.now() + later);
        fake.send();
        await vi.waitFor(() => expect(fake.completions).toHaveLength(5));
        expect(sent(REFRESH)).toHaveLength(2);
        expect(bearers().slice(3)).toEqual(['Bearer new-jwt', 'Bearer new-jwt']);
      } finally {
        vi.useRealTimers();
      }
    });

    it('does not renew at every batch when the answer does not say how long the token lives', async () => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => new Response(
          '{"access_token":"new-jwt","refresh_token":"refresh-2","device_id":"backend-device"}',
        ),
      });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(2));
      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(3));

      expect(sent(REFRESH)).toHaveLength(1);
      expect(new Set(bearers())).toEqual(new Set(['Bearer new-jwt']));
    });

    it.each([
      ['shuts down', { baseURL: '' }],
      ['starts with another account', {
        baseURL: 'https://other.test', accessToken: 'other-jwt', refreshToken: 'other-refresh', deviceId: 'web-device-id',
      }],
    ])('still sends the last batch when the SDK %s during the renewal', async (_name, next) => {
      const fake = signedIn();
      let answerRefresh: (response: Response) => void = () => undefined;
      answer({ [REFRESH]: () => new Promise<Response>((resolve) => { answerRefresh = resolve; }) });

      fake.send();
      await vi.waitFor(() => expect(sent(REFRESH)).toHaveLength(1));
      fake.signOut();
      Object.assign(fake.state, next);
      adapter?.uninstall();
      answerRefresh(tokens('new-jwt', 'refresh-2')());

      await vi.waitFor(() => expect(bearers()).toEqual(['Bearer old-jwt']));
      expect(new URL(fetchStub.mock.calls.at(-1)?.[0] as string).origin).toBe('https://backend.test');
      expect(fake.state).toMatchObject({ accessToken: '', refreshToken: '', ...next });
    });

    it('signs in with the key when the refresh token is refused', async () => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => new Response('no', { status: 401 }),
        [AUTHENTICATE]: tokens('signed-in-jwt', 'refresh-2'),
      });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(2));

      expect(sent(AUTHENTICATE)).toHaveLength(1);
      expect(sent(AUTHENTICATE)[0].body).toBe('sign-in');
      expect(sent(AUTHENTICATE)[0].headers.has('authorization')).toBe(false);
      expect(bearers()).toEqual(['Bearer signed-in-jwt', 'Bearer signed-in-jwt']);
    });

    it.each([
      ['cannot be reached', () => Promise.reject(new TypeError('offline'))],
      ['is down', () => new Response('no', { status: 503 })],
      ['has too many requests', () => new Response('no', { status: 429 })],
    ])('keeps the old token when the backend %s, and tries again later', async (_name, refreshAnswer) => {
      const fake = signedIn();
      answer({ [REFRESH]: refreshAnswer });
      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(1));
      expect(sent(AUTHENTICATE)).toHaveLength(0);
      expect(bearers()).toEqual(['Bearer old-jwt']);

      answer({ [REFRESH]: tokens('new-jwt', 'refresh-2') });
      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(3));
      expect(bearers()).toEqual(['Bearer old-jwt', 'Bearer new-jwt', 'Bearer new-jwt']);
    });

    it('ends the account when the backend refuses the key as well', async () => {
      const fake = signedIn();
      const refused = () => new Response('no', { status: 401 });
      answer({ [REFRESH]: refused, [AUTHENTICATE]: refused });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toEqual([
        { batchId: 1, success: false, error: 'not signed in yet' },
      ]));
      expect(fake.state.accessToken).toBe('');
      expect(sent(ENDPOINT)).toHaveLength(0);
    });

    it('keeps an account that signed in meanwhile with the same tokens', async () => {
      const fake = signedIn();
      const refused = () => new Response('no', { status: 401 });
      answer({
        [REFRESH]: refused,
        [AUTHENTICATE]: () => {
          const tokensOfBoth = { ...fake.state };
          fake.signOut();
          Object.assign(fake.state, tokensOfBoth);
          return refused();
        },
      });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(1));
      expect(sent(AUTHENTICATE)).toHaveLength(1);
      expect(fake.state.accessToken).toBe('old-jwt');
    });

    it.each([404, 503])('keeps the account when the sign-in with the key fails with %i', async (status) => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => new Response('no', { status: 401 }),
        [AUTHENTICATE]: () => new Response('no', { status }),
      });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(1));
      expect(sent(AUTHENTICATE)).toHaveLength(1);
      expect(bearers()).toEqual(['Bearer old-jwt']);
    });

    it('signs in with the key when there is nothing to refresh with', async () => {
      const fake = signedIn();
      fake.state.deviceId = '';
      answer({ [AUTHENTICATE]: tokens('signed-in-jwt', 'refresh-2') });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(2));

      expect(sent(REFRESH)).toHaveLength(0);
      expect(bearers()).toEqual(['Bearer signed-in-jwt', 'Bearer signed-in-jwt']);
    });

    it('signs in with the key when the core cannot read the refresh answer', async () => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => new Response('not json', { status: 200 }),
        [AUTHENTICATE]: tokens('signed-in-jwt', 'refresh-2'),
      });

      fake.send();
      // Each answer makes the core publish an event, which is a batch of its own.
      await vi.waitFor(() => expect(fake.completions).toHaveLength(3));

      expect(sent(REFRESH)).toHaveLength(1);
      expect(sent(AUTHENTICATE)).toHaveLength(1);
      expect(new Set(bearers())).toEqual(new Set(['Bearer signed-in-jwt']));
    });

    it('does not loop when the core can read neither answer', async () => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => new Response('not json', { status: 200 }),
        [AUTHENTICATE]: () => new Response('{"access_token":1}', { status: 200 }),
      });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toHaveLength(3));

      expect(sent(REFRESH)).toHaveLength(1);
      expect(sent(AUTHENTICATE)).toHaveLength(1);
      expect(new Set(bearers())).toEqual(new Set(['Bearer old-jwt']));
    });

    it.each([
      ['accepted', tokens('late-jwt', 'refresh-2')],
      ['refused', () => new Response('no', { status: 401 })],
    ])('keeps newer tokens of the same session when the refresh is %s after them', async (_name, refreshAnswer) => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => {
          Object.assign(fake.state, { accessToken: 'newer-jwt', refreshToken: 'newer-refresh', expiring: false });
          return refreshAnswer();
        },
        [AUTHENTICATE]: () => new Response('no', { status: 401 }),
      });

      fake.send();
      await vi.waitFor(() => expect(bearers()).toEqual(['Bearer newer-jwt']));
      expect(fake.state).toMatchObject({ accessToken: 'newer-jwt', refreshToken: 'newer-refresh' });
      expect(sent(AUTHENTICATE)).toHaveLength(0);
    });

    it.each([
      ['accepted', tokens('new-jwt', 'refresh-2')],
      ['refused', () => new Response('no', { status: 401 })],
    ])('stays signed out when the app signs out before the refresh is %s', async (_name, refreshAnswer) => {
      const fake = signedIn();
      answer({
        [REFRESH]: () => {
          fake.signOut();
          return refreshAnswer();
        },
        [AUTHENTICATE]: tokens('signed-in-jwt', 'refresh-2'),
      });

      fake.send();
      await vi.waitFor(() => expect(fake.completions).toEqual([
        { batchId: 1, success: false, error: 'not signed in yet' },
      ]));
      expect(fake.state.accessToken).toBe('');
      expect(sent(AUTHENTICATE)).toHaveLength(0);
      expect(sent(ENDPOINT)).toHaveLength(0);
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
    fake.onFlush = () => fake.send();

    adapter?.uninstall();

    expect(sentRequest().url).toBe(`https://baked.test${ENDPOINT}`);
  });
});

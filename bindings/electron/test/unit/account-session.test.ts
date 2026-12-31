// What the windows of an app do to each other, and who stays signed out after a host crash.
// All windows share one utility host, so each test here is one NativeBackend that gets the
// requests of several of them.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { setImmediate } from 'node:timers/promises';

import {
  DownloadCancelRequest,
  DownloadCancelResult,
  DownloadStartResult,
} from '@runanywhere/proto-ts/download_service';
import { SDKError } from '@runanywhere/proto-ts/errors';
import { ModelLoadRequest } from '@runanywhere/proto-ts/model_types';
import { SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

import { AccountSession } from '../../dist/api/account-session';
import type { ControlPlaneRequest, RaBackend } from '../../dist/api/backend';
import { createRunAnywhere } from '../../dist/api/facade';
import type { RunAnywhereApi } from '../../dist/api/facade';
import { NativeBackend } from '../../dist/api/native-backend';
import { Environment } from '../../dist/api/types';
import type { NativeAddon } from '../../dist/bridge';
import { clearCatalog, registerCatalog } from '../../dist/catalog';
import type { Catalog } from '../../dist/catalog';

/** What the core says to a try to cancel a download. */
const STOPPED = DownloadCancelResult.fromPartial({ wasRunning: true });
const STILL_RUNNING = DownloadCancelResult.fromPartial({
  wasRunning: true,
  error: { message: 'cancel timed out' },
});
const NOT_FOUND = DownloadCancelResult.fromPartial({ error: { message: 'not found' } });

const START = { apiKey: 'key' } as ControlPlaneRequest;
const RESTORE = { ...START, restoring: true };
const SIGNED_IN = SdkInitResult.encode(
  SdkInitResult.fromPartial({ httpApplicable: true, hasCompletedHttpSetup: true })
).finish();
const REFUSED = SdkInitResult.encode(
  SdkInitResult.fromPartial({ error: SDKError.fromPartial({ message: 'not https' }) })
).finish();

/** A backend over a stand-in addon, and what that was asked to do, in order. */
function host({
  signedOut = false,
  started = SIGNED_IN,
  reported = Promise.resolve(),
  windowsKnow = Promise.resolve(),
  others = {} as Partial<NativeAddon>,
} = {}) {
  const calls: string[] = [];
  const reports: boolean[] = [];
  const endedRuns: string[] = [];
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
    ...others,
  } as unknown as NativeAddon;
  const account = new AccountSession(signedOut, (now) => {
    reports.push(now);
    return reported;
  });
  const backend = new NativeBackend(addon, account, (run) => {
    endedRuns.push(run);
    return windowsKnow;
  });
  return { backend, calls, reports, endedRuns };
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
  const begun = await backend.initialize();
  await backend.configureControlPlane({ ...START, begun });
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
  await backend.configureControlPlane({ ...RESTORE, begun: await backend.initialize() });
  assert.deepEqual(
    calls.filter((call) => call.endsWith('begins')),
    ['sign-in begins', 'shutdown begins', 'native start begins', 'sign-in begins']
  );
});

const ACCOUNT = { apiKey: 'key', baseUrl: 'https://backend.example.test' };
const NO_BACKEND = { environment: 'production' } as const;
const CATALOG = {
  'fixture-llm': {
    type: 'llm',
    files: [{ url: 'https://example.com/model.gguf', as: 'model.gguf' }],
    primary: 'model.gguf',
  },
} satisfies Catalog;
/** What the facade reads from the addon during a start. */
const FACADE_READS = {
  version: '0.0.0',
  hasControlPlane: true,
  devicePersistentId: () => 'device-1',
  modelRegistryDiscover: async () => new Uint8Array(),
} as Partial<NativeAddon>;

for (const [moment, call, answer, options] of [
  ['adds its catalog', 'modelRegistryRegister', new Uint8Array(), ACCOUNT],
  ['adds its catalog, without a backend', 'modelRegistryRegister', new Uint8Array(), NO_BACKEND],
  ['is about to sign in', 'devicePersistentId', 'device-1', ACCOUNT],
  ['is about to be done, without a backend', 'devicePersistentId', 'device-1', NO_BACKEND],
] as const) {
  for (const restarts of [false, true]) {
    const what = restarts ? 'shuts the host down and starts it' : 'shuts the host down';
    test(`a start fails when another window ${what} while it ${moment}`, async () => {
      registerCatalog(CATALOG);
      try {
        let meanwhile: (() => Promise<void>) | undefined;
        let wasReady = false;
        const { backend, calls } = host({
          others: {
            ...FACADE_READS,
            devicePersistentId: () => {
              wasReady ||= window.isReady;
              return 'device-1';
            },
            [call]: async () => {
              const others = meanwhile;
              meanwhile = undefined;
              await others?.();
              return answer;
            },
          },
        });
        const [window, other] = [createRunAnywhere(backend), createRunAnywhere(backend)];
        await other.initialize(options);
        meanwhile = async () => {
          await other.reset();
          if (restarts) await other.initialize(options);
        };
        calls.length = 0;
        await assert.rejects(window.initialize(options), /was shut down meanwhile/);
        assert.deepEqual([window.isReady, window.version, window.deviceId], [false, '', '']);
        // The other calls come after the window is ready for local use.
        if (call === 'modelRegistryRegister') assert.equal(wasReady, false, 'nor was it before');
        assert.equal(other.isReady, restarts, 'the other window is not disturbed');
        const signIns = () => calls.filter((name) => name === 'sign-in begins').length;
        const perStart = options === ACCOUNT ? 1 : 0;
        assert.equal(signIns(), restarts ? perStart : 0, 'the start that failed did not sign in');

        await window.initialize(options);
        assert.equal(window.isReady, true, 'and it can be repeated');
        assert.equal(signIns(), restarts ? 2 * perStart : perStart);
      } finally {
        clearCatalog();
      }
    });
  }
}

test('a backend of the app can be frozen', async () => {
  const { backend } = host({ others: FACADE_READS });
  const own = Object.fromEntries(
    Object.getOwnPropertyNames(NativeBackend.prototype).map((name) => {
      const operation = Reflect.get(backend, name) as (...args: unknown[]) => unknown;
      return [name, (...args: unknown[]) => operation.apply(backend, args)];
    })
  );
  const window = createRunAnywhere(Object.freeze(own) as unknown as RaBackend);
  await window.initialize(ACCOUNT);
  assert.equal(window.isReady, true);
});

for (const [signIn, started] of [
  ['works', SIGNED_IN],
  ['is refused', REFUSED],
] as const) {
  test(`a start fails when another window shuts the host down during a sign-in that ${signIn}`, async () => {
    const { backend, calls } = host({ started, others: FACADE_READS });
    const [window, other] = [createRunAnywhere(backend), createRunAnywhere(backend)];
    await other.initialize(ACCOUNT);
    calls.length = 0;
    const start = window.initialize(ACCOUNT);
    const failed = assert.rejects(start, /was shut down meanwhile/);
    while (!calls.includes('sign-in begins')) await setImmediate();
    await other.reset();
    await failed;
    assert.deepEqual([window.isReady, window.version, window.deviceId], [false, '', '']);
    assert.equal((await window.auth.state()).status, 'disabled');
  });
}

for (const [call, last] of [
  ['initialize', 'sign-in ends'],
  ['clear', 'sign-out ends'],
] as const) {
  test(`reset(), initialize() and auth.clear() at once run in that order, up to ${call}()`, async () => {
    const keys: string[] = [];
    const { backend, calls } = host({ others: FACADE_READS });
    const configure = backend.configureControlPlane.bind(backend);
    backend.configureControlPlane = (request) => {
      keys.push(request.apiKey);
      return configure(request);
    };
    const window = createRunAnywhere(backend);
    await window.initialize(ACCOUNT);
    calls.length = 0;
    const asked = [window.reset(), window.initialize({ ...ACCOUNT, apiKey: 'next-key' })];
    if (call === 'clear') asked.push(window.auth.clear());
    await Promise.all(asked);
    assert.deepEqual(
      calls.filter((name) => name.endsWith('begins')).slice(0, 3),
      ['shutdown begins', 'native start begins', 'sign-in begins']
    );
    assert.equal(calls.at(-1), last);
    assert.equal(window.isReady, true);
    assert.deepEqual(keys, ['key', 'next-key']);
  });
}

test('auth.clear() right after reset() leaves the account of the run that ends alone', async () => {
  const { backend, calls, reports } = host({ others: FACADE_READS });
  const window = createRunAnywhere(backend);
  await window.initialize(ACCOUNT);
  calls.length = 0;
  const shutdown = window.reset();
  await assert.rejects(window.auth.clear(), /not.*initialized/i, 'as when it waits for reset()');
  await shutdown;
  assert.deepEqual(calls, ['shutdown begins', 'shutdown ends']);
  assert.deepEqual(reports, [], 'and the next host is not told of a sign-out');
});

/** `window` starts, and `meanwhile` happens in another one while the native `call` is running. */
async function startWhile(
  call: keyof NativeAddon,
  options: { apiKey?: string; baseUrl?: string },
  meanwhile: (other: RunAnywhereApi) => Promise<unknown>
) {
  let hold: (() => Promise<unknown>) | undefined;
  const { backend, calls } = host({
    others: {
      ...FACADE_READS,
      [call]: async () => {
        const held = hold;
        hold = undefined;
        await held?.();
        return call === 'devicePersistentId' ? 'device-1' : new Uint8Array();
      },
    },
  });
  const [window, other] = [createRunAnywhere(backend), createRunAnywhere(backend)];
  await other.initialize(options);
  calls.length = 0;
  hold = () => meanwhile(other);
  registerCatalog(CATALOG);
  try {
    await window.initialize(options);
  } finally {
    clearCatalog();
  }
  assert.equal(hold, undefined, 'it happened during the start');
  assert.equal(calls[0], 'native start begins');
  return { window, other, calls: calls.slice(2).filter((name) => name.endsWith('begins')) };
}

for (const [moment, call] of [
  ['adds its catalog', 'modelRegistryRegister'],
  ['is about to sign in', 'devicePersistentId'],
] as const) {
  test(`a sign-out in another window counts for a start that ${moment}`, async () => {
    const { window, other, calls } = await startWhile(call, ACCOUNT, (app) => app.auth.clear());
    assert.deepEqual(calls, ['sign-out begins'], 'nothing signs in after it');
    assert.equal(window.isReady, true, 'the window works without an account');
    for (const { auth } of [window, other]) {
      const { status, message } = await auth.state();
      assert.deepEqual([status, message], ['offline', 'signed out']);
    }
  });

  test(`a start shares the sign-in that the app asked for again while it ${moment}`, async () => {
    const { window, calls } = await startWhile(call, ACCOUNT, async (app) => {
      await app.auth.clear();
      await app.auth.retry();
    });
    assert.deepEqual(calls, ['sign-out begins', 'retry begins']);
    assert.equal(window.isReady, true);
  });
}

test('without an account, a sign-out in another window does not hold up a start', async () => {
  const keyless = { environment: Environment.DEVELOPMENT, baseUrl: ACCOUNT.baseUrl };
  const { calls } = await startWhile('devicePersistentId', keyless, (app) => app.auth.clear());
  assert.deepEqual(calls, ['sign-out begins', 'sign-in begins']);
});

test('a second sign-out counts for a start that began after the first', async () => {
  const { backend, calls } = host();
  await backend.clearAuth();
  const begun = await backend.initialize();
  await backend.clearAuth();
  calls.length = 0;
  assert.equal(await messageOf(backend.configureControlPlane({ ...START, begun })), 'signed out');
  assert.equal(calls[0], 'start without a sign-in begins');
});

test('a start from before a sign-out leaves the account of the next one alone', async () => {
  const { backend, calls } = host();
  const begun = await backend.initialize();
  await backend.clearAuth();
  const next = { ...START, apiKey: 'next-key', begun: await backend.initialize() };
  await backend.configureControlPlane(next);
  calls.length = 0;
  assert.equal(await messageOf(backend.configureControlPlane({ ...START, begun })), '');
  assert.deepEqual(calls, []);
});

test('a start that began after a sign-out signs in', async () => {
  const { backend, calls, reports } = host();
  await backend.clearAuth();
  const begun = await backend.initialize();
  assert.equal(await messageOf(backend.configureControlPlane({ ...START, begun })), '');
  assert.equal(calls.at(-1), 'sign-in ends');
  assert.deepEqual(reports, [true, false]);
});

test('a sign-out during the sign-in of another window is what both of them see', async () => {
  const { backend, calls } = host({ others: FACADE_READS });
  const [window, other] = [createRunAnywhere(backend), createRunAnywhere(backend)];
  await other.initialize(ACCOUNT);
  calls.length = 0;
  const start = window.initialize(ACCOUNT);
  while (!calls.includes('sign-in begins')) await setImmediate();
  await other.auth.clear();
  await start;
  assert.equal(calls.at(-1), 'sign-out ends');
  assert.equal((await window.auth.state()).message, 'signed out');
});

test('a host that the app shut down is not restored', async () => {
  const { backend, calls } = host();
  await backend.initialize({ restoring: true });
  await backend.shutdown();
  calls.length = 0;
  await assert.rejects(backend.initialize({ restoring: true }), /nothing is restored/);
  assert.deepEqual(calls, [], 'it stays shut down');
  await backend.initialize();
  assert.equal(calls.length, 2, 'until the app starts it');
});

test('a call asks for nothing more once its own window shuts the SDK down', async () => {
  const calls: string[] = [];
  let answer = () => {};
  const answered = new Promise<void>((resolve) => (answer = resolve));
  const { backend } = host({
    others: {
      ...FACADE_READS,
      modelRegistryGet: async () => {
        calls.push('get');
        await answered;
        return new Uint8Array();
      },
      storageDeleteProto: async () => {
        calls.push('delete');
        return new Uint8Array();
      },
      shutdown: async () => {
        answer();
        for (let i = 0; i < 4; i++) await setImmediate();
        calls.push('shutdown');
      },
    },
  });
  const window = createRunAnywhere(backend);
  await window.initialize(NO_BACKEND);
  const refused = assert.rejects(window.models.delete('model'), /shut down meanwhile/);
  await window.reset();
  await refused;
  assert.deepEqual(calls, ['get', 'shutdown']);
});

test('a RAG session whose files come after a reset is not opened in the next start', async () => {
  const calls: string[] = [];
  let answer = () => {};
  const answered = new Promise<void>((resolve) => (answer = resolve));
  const { backend } = host({
    others: {
      ...FACADE_READS,
      registerModel: () => void calls.push('register'),
      ragCreateSession: async () => calls.push('open'),
    },
  });
  backend.resolveModel = async (id) => {
    calls.push('resolve');
    await answered;
    return { id, type: 'path', dir: '/', primary: `/${id}` };
  };
  const window = createRunAnywhere(backend);
  await window.initialize(NO_BACKEND);
  const refused = assert.rejects(window.rag.open({ id: 'embedder' }), /shut down meanwhile/);
  await window.reset();
  await window.initialize(NO_BACKEND);
  answer();
  await refused;
  for (let i = 0; i < 4; i++) await setImmediate();
  assert.deepEqual(calls, ['resolve']);
});

test('a RAG session of an earlier start can be closed, and answers nothing', async () => {
  const { backend } = host({
    others: { ...FACADE_READS, registerModel: () => {}, ragCreateSession: async () => 1 },
  });
  const window = createRunAnywhere(backend);
  await window.initialize(NO_BACKEND);
  const [first, second] = [await window.rag.open({ id: '/a' }), await window.rag.open({ id: '/a' })];
  await window.reset();
  await assert.rejects(first.stats(), /shut down meanwhile/);
  await first.close();
  await second.close();
});

/** What a window opens in the host, and the calls of the addon that open and release it. */
const OPENED = [
  {
    name: 'a model',
    open: (backend: NativeBackend, id: string) => backend.ensure('rerank', id),
    opens: 'loadRerankModel',
    releases: 'unloadRerankModel',
  },
  {
    name: 'a VAD',
    open: (backend: NativeBackend) => backend.vadOpen({}),
    opens: 'createVad',
    releases: 'unloadVad',
  },
  {
    name: 'a voice session',
    open: (backend: NativeBackend) => backend.voiceOpen(new Uint8Array()),
    opens: 'voiceCreateProto',
    releases: 'voiceDestroyProto',
  },
  {
    name: 'a RAG session',
    open: (backend: NativeBackend) => backend.ragOpen(new Uint8Array()),
    opens: 'ragCreateSession',
    releases: 'ragDestroySession',
  },
] as const;
const SHUT_DOWN = /was shut down: call initialize\(\) again/;

for (const { name, open, opens, releases } of OPENED) {
  test(`a shutdown waits for ${name} that is being opened, and releases it`, async () => {
    const calls: string[] = [];
    let begin = () => {};
    let finish = (_handle: number) => {};
    const begun = new Promise<void>((resolve) => (begin = resolve));
    const opened = new Promise<number>((resolve) => (finish = resolve));
    const { backend } = host({
      others: {
        [opens]: () => {
          begin();
          return opened;
        },
        [releases]: async (handle: number) => {
          await setImmediate();
          calls.push(`release ${handle}`);
        },
        shutdown: async () => void calls.push('shutdown'),
      },
    });
    const refused = assert.rejects(open(backend, '/model'), SHUT_DOWN);
    await begun;
    const shutdown = backend.shutdown();
    for (let i = 0; i < 4; i++) await setImmediate();
    assert.deepEqual(calls, []);
    finish(7);
    await Promise.all([refused, shutdown]);
    assert.deepEqual(calls, ['release 7', 'shutdown']);
  });
}

// The core drops the rest itself, but a voice session only when it is closed.
test('a voice session that opens as a shutdown begins is closed by it', async () => {
  for (let steps = 0; steps < 9; steps++) {
    const calls: string[] = [];
    const { backend } = host({
      others: {
        voiceCreateProto: async () => 7,
        voiceDestroyProto: async (handle: number) => void calls.push(`release ${handle}`),
        shutdown: async () => void calls.push('shutdown'),
      },
    });
    const opened = backend.voiceOpen(new Uint8Array()).catch(() => undefined);
    for (let i = 0; i < steps; i++) await Promise.resolve();
    await Promise.all([opened, backend.shutdown()]);
    assert.deepEqual(calls, ['release 7', 'shutdown'], `${steps} steps after the call`);
  }
});

for (const { name, open, opens, releases } of OPENED.slice(0, 2)) {
  test(`${name} that replaces another one does not open after a shutdown`, async () => {
    const opened: unknown[] = [];
    const { backend } = host({
      others: {
        [opens]: async (what: unknown) => opened.push(what),
        [releases]: () => backend.shutdown(),
      },
    });
    await open(backend, '/model');
    await assert.rejects(open(backend, '/other'), SHUT_DOWN);
    assert.equal(opened.length, 1);
  });
}

test('a model whose files come after a shutdown leaves the next start alone', async () => {
  const calls: string[] = [];
  const { backend } = host({
    others: {
      loadRerankModel: async (file: string) => calls.push(`load ${file}`),
      unloadRerankModel: async () => void calls.push('unload'),
    },
  });
  await backend.ensure('rerank', '/first');
  const late = assert.rejects(backend.ensure('rerank', '/late'), SHUT_DOWN);
  const shutdown = backend.shutdown();
  await Promise.all([late, shutdown]);
  assert.deepEqual(calls, ['load /first']);
});

test('a shutdown waits for a model that the core is loading', async () => {
  let finish = () => {};
  const loaded = new Promise<void>((resolve) => (finish = resolve));
  const { backend, calls } = host({
    others: { modelLoad: () => loaded.then(() => new Uint8Array()) },
  });
  const load = backend.modelLoad(new Uint8Array());
  const shutdown = backend.shutdown();
  for (let i = 0; i < 4; i++) await setImmediate();
  assert.deepEqual(calls, []);
  finish();
  await Promise.all([load, shutdown]);
  assert.deepEqual(calls, ['shutdown begins', 'shutdown ends']);
});

for (const [name, answers] of [
  ['also a late one', [NOT_FOUND, STILL_RUNNING, STOPPED]],
  ['also after a try that fails', [new Error('no answer'), STOPPED]],
] as const) {
  test(`a shutdown ends the download in a model load, ${name}`, async () => {
    const left = [...answers];
    let finish = () => {};
    const loaded = new Promise<void>((resolve) => (finish = resolve));
    const { backend, calls } = host({
      others: {
        modelLoad: () => loaded.then(() => new Uint8Array()),
        downloadCancelProto: async (request: Uint8Array) => {
          const { modelId, deletePartialBytes } = DownloadCancelRequest.decode(request);
          assert.equal(deletePartialBytes, false, 'the next load goes on from there');
          calls.push(`cancel ${modelId}`);
          const answer = left.shift();
          if (answer === STOPPED) finish();
          if (!answer || answer instanceof Error) throw answer;
          return DownloadCancelResult.encode(answer).finish();
        },
      },
    });
    const request = ModelLoadRequest.fromPartial({ modelId: 'new', validateAvailability: true });
    const load = backend.modelLoad(ModelLoadRequest.encode(request).finish());
    await backend.shutdown();
    await load;
    const cancels = answers.map(() => 'cancel new');
    assert.deepEqual(calls, [...cancels, 'shutdown begins', 'shutdown ends']);
  });
}

test('a shutdown ends the stream of download progress', async () => {
  const { backend, calls } = host({
    others: {
      downloadSubscribeProgress: () => {},
      downloadUnsubscribeProgress: () => void calls.push('unsubscribe'),
    },
  });
  const watched = backend.downloadWatch(() => {});
  await backend.shutdown();
  await watched;
  assert.deepEqual(calls, ['unsubscribe', 'shutdown begins', 'shutdown ends']);
});

/** A host with two downloads, and what the core says to each try to cancel one. */
async function hostWithDownloads(
  answer: (attempt: number, taskId: string) => DownloadCancelResult
) {
  const attempts = new Map<string, number>();
  let started = 0;
  const { backend, calls } = host({
    others: {
      downloadStartProto: async () => {
        await setImmediate();
        const taskId = `task-${++started}`;
        return DownloadStartResult.encode(DownloadStartResult.fromPartial({ taskId })).finish();
      },
      downloadCleanupProto: async () => calls.push('forget the finished ones'),
      downloadCancelProto: async (request: Uint8Array) => {
        const { taskId, deletePartialBytes } = DownloadCancelRequest.decode(request);
        assert.equal(deletePartialBytes, false, 'the next download goes on from there');
        const attempt = (attempts.get(taskId) ?? 0) + 1;
        attempts.set(taskId, attempt);
        calls.push(`cancel ${taskId}`);
        return DownloadCancelResult.encode(answer(attempt, taskId)).finish();
      },
    },
  });
  await backend.downloadStart(new Uint8Array());
  return { backend, calls };
}

test('a shutdown ends the downloads of its run, also one that is just being started', async () => {
  const { backend, calls } = await hostWithDownloads((attempt) =>
    attempt === 1 ? STILL_RUNNING : STOPPED
  );
  await Promise.all([backend.downloadStart(new Uint8Array()), backend.shutdown()]);
  assert.deepEqual(calls, [
    'forget the finished ones',
    ...['cancel task-1', 'cancel task-2', 'cancel task-1', 'cancel task-2'],
    ...['shutdown begins', 'shutdown ends'],
  ]);
  calls.length = 0;
  await backend.shutdown();
  assert.deepEqual(calls, ['shutdown begins', 'shutdown ends'], 'the next run has none');
});

test('a shutdown waits for a download that unpacks its archive, however long', async () => {
  const { backend, calls } = await hostWithDownloads((attempt) =>
    attempt < 20 ? STILL_RUNNING : STOPPED
  );
  await backend.shutdown();
  assert.deepEqual(calls, [
    'forget the finished ones',
    ...Array(20).fill('cancel task-1'),
    ...['shutdown begins', 'shutdown ends'],
  ]);
});

test('a shutdown that cannot cancel a download says so, and the next one tries again', async () => {
  let isBroken = true;
  const { backend, calls } = await hostWithDownloads((attempt, taskId) => {
    if (isBroken && taskId === 'task-1') throw new Error('no cancel');
    return attempt < 3 ? STILL_RUNNING : STOPPED;
  });
  await backend.downloadStart(new Uint8Array());
  await assert.rejects(backend.shutdown(), /no cancel/);
  assert.deepEqual(calls, [
    'forget the finished ones',
    ...['cancel task-1', 'cancel task-2', 'cancel task-2', 'cancel task-2'],
    ...['shutdown begins', 'shutdown ends'],
  ]);
  isBroken = false;
  calls.length = 0;
  await backend.shutdown();
  assert.equal(calls[1], 'cancel task-1');
  assert.ok(!calls.includes('cancel task-2'), 'that one has stopped');
});

for (const works of [true, false]) {
  test(`a shutdown that ${works ? 'works' : 'fails'} begins when every window knows`, async () => {
    let confirm = () => {};
    const windowsKnow = new Promise<void>((resolve) => (confirm = resolve));
    const { backend, calls, endedRuns } = host({
      windowsKnow,
      others: works ? {} : { shutdown: () => Promise.reject(new Error('native')) },
    });
    const { run } = await backend.initialize();
    await backend.voiceOpen(new Uint8Array());
    calls.length = 0;
    assert.equal(backend.endOf(run), undefined);
    const shutdown = backend.shutdown();
    shutdown.catch(() => {});
    assert.equal(backend.endOf(run), shutdown, 'a second window gets the same one');
    for (let i = 0; i < 4; i++) await setImmediate();
    assert.deepEqual(endedRuns, [run]);
    assert.deepEqual(calls, [], 'the host can die in the teardown');
    confirm();
    await (works ? shutdown : assert.rejects(shutdown, /native/));
    assert.notEqual(await backend.hostRun(), run);
  });
}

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

// Unit tests for the renderer preload (src/process/preload.ts): it exposes the
// window.runanywhere API over contextBridge, correlates request/reply by id over
// a MessagePort, routes streamed tokens to onToken callbacks, and gates every
// call on the port handshake. We mock 'electron' (contextBridge + ipcRenderer)
// and drive a fake MessagePort — no real Electron / renderer needed.
import { test } from 'node:test';
import assert from 'node:assert/strict';

import { SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

import { isSDKException, ErrorCodes } from '../../dist/errors';
import { registerCatalog, clearCatalog } from '../../dist/catalog';
import type { ControlPlaneRequest } from '../../dist/api/backend';
import type { AuthNamespace } from '../../dist/api/facade';

let electronPath: string | null = null;
try {
  electronPath = require.resolve('electron');
} catch {
  /* electron devDep missing */
}
const SKIP = electronPath ? false : 'electron devDependency not installed';
const preloadPath = electronPath ? require.resolve('../../dist/process/preload') : null;

const tick = (): Promise<void> => new Promise((r) => setImmediate(r));

// The preload assembles two objects in the main world. What the page sees is a
// dynamic surface (namespaces plus loose helpers), so it is read through index
// signatures rather than the SDK's own interface — several of the assertions are
// about members that must NOT exist.
type MainWorldApi = Record<string, unknown> & {
  llm: Record<string, unknown> & { tools: Record<string, unknown> };
  models: Record<string, unknown>;
  rag: Record<string, unknown>;
  voice: Record<string, unknown>;
  vad: Record<string, unknown>;
  secure: Record<string, unknown>;
  ready(): Promise<void>;
  version(): Promise<unknown>;
  initialize(
    secureDir?: string,
    baseDir?: string,
    controlPlane?: { apiKey?: string; baseUrl?: string }
  ): Promise<void>;
  reset(): Promise<void>;
  catalog(): Record<string, { type: string }>;
};
interface MainWorldTest {
  done(ok: boolean): void;
  log(line: string): void;
}
interface Exposed {
  runanywhere: MainWorldApi;
  runanywhereTest: MainWorldTest;
}

/** The bridge globals the preload's main-world assembly step reads and writes. */
type BridgeGlobals = typeof globalThis & {
  __runanywhereBridge?: unknown;
  runanywhere?: unknown;
};
const bridgeGlobal = globalThis as BridgeGlobals;

interface FakeState {
  ipcOn: Record<string, ((event: { ports: FakePort[] }, value?: unknown) => void) | undefined>;
  ipcSends: Array<{ channel: string; args: unknown[] }>;
  mainWorld: Record<string, unknown>;
}

// The real contextBridge hands the page a FROZEN clone, so the preload assembles
// window.runanywhere in the main world via executeInMainWorld. The fake models
// both halves: exposeInMainWorld freezes what it publishes, and executeInMainWorld
// runs the serialized function against a stand-in main-world global.
function installFakeElectron(): { exposed: Partial<Exposed>; state: FakeState } {
  const exposed: Partial<Exposed> = {};
  const mainWorld: Record<string, unknown> = {};
  const state: FakeState = { ipcOn: {}, ipcSends: [], mainWorld };
  const fakeElectron = {
    contextBridge: {
      exposeInMainWorld(name: string, api: unknown) {
        mainWorld[name] = Object.freeze(api);
      },
      executeInMainWorld({ func, args = [] }: { func: (...a: unknown[]) => unknown; args?: unknown[] }) {
        const saved = bridgeGlobal.__runanywhereBridge;
        bridgeGlobal.__runanywhereBridge = mainWorld.__runanywhereBridge;
        try {
          const ok = func(...args);
          if (bridgeGlobal.runanywhere) mainWorld.runanywhere = bridgeGlobal.runanywhere;
          return ok;
        } finally {
          bridgeGlobal.__runanywhereBridge = saved;
          delete bridgeGlobal.runanywhere;
        }
      },
    },
    ipcRenderer: {
      on(channel: string, cb: (event: { ports: FakePort[] }) => void) {
        state.ipcOn[channel] = cb;
      },
      send(channel: string, ...args: unknown[]) {
        state.ipcSends.push({ channel, args });
      },
    },
  };
  require.cache[electronPath!] = {
    id: electronPath!,
    filename: electronPath!,
    loaded: true,
    exports: fakeElectron,
  } as unknown as NodeModule;
  return { exposed, state };
}

// Re-require the preload fresh so its module-level port/pending/ready reset.
function freshPreload(): { exposed: Exposed; state: FakeState } {
  const { exposed, state } = installFakeElectron();
  delete require.cache[preloadPath!];
  // eslint-disable-next-line @typescript-eslint/no-var-requires
  require(preloadPath!);
  // What the page ends up with is the assembled main-world object.
  exposed.runanywhere = state.mainWorld.runanywhere as MainWorldApi;
  exposed.runanywhereTest = state.mainWorld.runanywhereTest as MainWorldTest;
  return { exposed: exposed as Exposed, state };
}

/** A request posted to the host: the preload's own `{ id, method, args }`. */
interface PostedRequest {
  id: number;
  method: string;
  args: unknown[];
}

/** The MessagePort surface the preload uses, recorded. */
interface FakePort {
  posts: PostedRequest[];
  started: boolean;
  onmessage: ((ev: { data: unknown }) => void) | null;
  onmessageerror?: (() => void) | null;
  postMessage(m: unknown): void;
  start(): void;
  last(): PostedRequest;
}

function fakePort(): FakePort {
  return {
    posts: [],
    started: false,
    onmessage: null,
    postMessage(m: unknown) {
      this.posts.push(m as PostedRequest);
    },
    start() {
      this.started = true;
    },
    last() {
      return this.posts[this.posts.length - 1];
    },
  };
}

// Connect the preload to a port (simulate main delivering it over ipc).
function connect(state: FakeState): FakePort {
  const port = fakePort();
  state.ipcOn['runanywhere-port']!({ ports: [port] });
  return port;
}

// v3 initialize() is a handshake rather than one call: v3.initialize, then
// v3.version, then the secure-store round trip that mints a device id. Answer
// every request as it is posted so the promise can settle. `unanswered` is the
// one method the host still works on.
async function pump(
  port: FakePort,
  replies: Record<string, unknown> = {},
  unanswered?: string
): Promise<void> {
  let answered = 0;
  for (let i = 0; i < 16; i++) {
    await tick();
    while (answered < port.posts.length) {
      const msg = port.posts[answered++];
      if (msg.method === unanswered) continue;
      port.onmessage!({
        data: { id: msg.id, ok: true, result: replies[msg.method] },
      });
    }
  }
}

test.afterEach(() => {
  try {
    const { bindAudioBackend, setAudioNativeForTests } = require('../../dist/audio');
    setAudioNativeForTests(null);
    bindAudioBackend(null);
  } catch {
    /* dist may be absent in odd skip paths */
  }
});

test('exposes window.runanywhere as the v3 surface', { skip: SKIP }, () => {
  const { exposed } = freshPreload();
  const api = exposed.runanywhere;
  assert.ok(api, 'runanywhere API exposed');
  // All fourteen namespaces reach the page, so main-process and renderer code is
  // written once against the same shape.
  for (const ns of [
    'llm', 'vlm', 'stt', 'tts', 'vad', 'embeddings', 'rerank', 'images',
    'diarization', 'segmentation', 'voice', 'rag', 'models', 'lora',
  ]) {
    assert.equal(typeof api[ns], 'object', `runanywhere.${ns} namespace exposed`);
  }
  for (const extra of ['secure', 'auth', 'telemetry', 'audio', 'image', 'ragDocument']) {
    assert.equal(typeof api[extra], 'object', `runanywhere.${extra} exposed`);
  }
  for (const m of [
    'ready', 'initialize', 'reset', 'capabilities', 'version', 'catalog',
    'downsample', 'pcm16Bytes', 'rms',
  ]) {
    assert.equal(typeof api[m], 'function', `runanywhere.${m} is a function`);
  }
  assert.equal(typeof api.llm.generate, 'function');
  assert.equal(typeof api.llm.generateStream, 'function');
  assert.equal(typeof api.llm.tools.register, 'function');
  assert.equal(typeof api.models.download, 'function');
  assert.equal(typeof api.rag.open, 'function');
  assert.equal(typeof api.voice.createSession, 'function');
  assert.equal(typeof api.vad.detect, 'function');
  assert.equal(typeof api.secure.set, 'function');
});

test('the pre-v3 flat surface is gone', { skip: SKIP }, () => {
  const { exposed } = freshPreload();
  const api = exposed.runanywhere;
  for (const gone of [
    'loadLLM', 'generate', 'generateStream', 'generateStructured', 'generateObject',
    'generateToolCall', 'unloadLLM', 'loadVLM', 'generateVlm', 'unloadVLM',
    'loadEmbedder', 'embed', 'unloadEmbedder', 'loadSTT', 'transcribe', 'unloadSTT',
    'loadTTS', 'synthesize', 'unloadTTS', 'registerModel', 'modelStatus', 'exists',
    'downloadModel', 'createVad', 'vadProcess', 'vadIsActive', 'vadSetThreshold',
    'vadReset', 'unloadVad', 'secureSet', 'secureGet', 'secureDelete', 'onEvent',
    'splitThinking', 'speakableText', 'formatChat', 'shutdown',
  ]) {
    assert.equal(api[gone], undefined, `runanywhere.${gone} was removed`);
  }
});

test('exposes the runanywhereTest hook that forwards over ipc', { skip: SKIP }, () => {
  const { exposed, state } = freshPreload();
  assert.equal(typeof exposed.runanywhereTest.done, 'function');
  assert.equal(typeof exposed.runanywhereTest.log, 'function');
  exposed.runanywhereTest.done(true);
  exposed.runanywhereTest.log('hi');
  assert.deepEqual(state.ipcSends[0], { channel: 'runanywhere-test-done', args: [true] });
  assert.deepEqual(state.ipcSends[1], { channel: 'runanywhere-test-log', args: ['hi'] });
});

test('the port handshake starts the port and resolves ready()', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  assert.ok(port.started, 'port.start() called');
  assert.equal(typeof port.onmessage, 'function', 'onmessage handler installed');
  // ready() resolves now that the port is connected.
  await exposed.runanywhere.ready();
});

test('a unary call posts {id,method,args} and resolves with the reply result', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const p = exposed.runanywhere.version();
  await tick();
  const msg = port.last();
  assert.equal(msg.method, 'version');
  assert.deepEqual(msg.args, []);
  assert.equal(typeof msg.id, 'number');
  port.onmessage!({ data: { id: msg.id, ok: true, result: '1.2.3' } });
  assert.equal(await p, '1.2.3');
});

test('initialize folds the pre-v3 positional form into the v3 handshake', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const p = exposed.runanywhere.initialize('/sec', '/base');
  await Promise.all([p, pump(port, { 'v3.version': '9.9.9' })]);
  const init = port.posts.find((m) => m.method === 'v3.initialize');
  assert.ok(init, 'initialize reaches the host as a v3 backend call');
  assert.deepEqual(init.args, [{ secureDir: '/sec', baseDir: '/base' }]);
});

test('a namespace call reaches the host as its v3 backend method', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const get = exposed.runanywhere.secure.get as (k: string) => Promise<unknown>;
  const p = get('api-key');
  await tick();
  const msg = port.last();
  assert.equal(msg.method, 'v3.secureGet');
  assert.deepEqual(msg.args, ['api-key']);
  port.onmessage!({ data: { id: msg.id, ok: true, result: 'sk-1' } });
  assert.equal(await p, 'sk-1');
});

test('a failing reply rejects with the error message', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const get = exposed.runanywhere.secure.get as (k: string) => Promise<unknown>;
  const p = get('k');
  await tick();
  const msg = port.last();
  port.onmessage!({ data: { id: msg.id, ok: false, error: 'boom' } });
  await assert.rejects(() => p, /boom/);
});

test('a structured failing reply rejects with a typed SDKException', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const get = exposed.runanywhere.secure.get as (k: string) => Promise<unknown>;
  const p = get('k');
  await tick();
  const msg = port.last();
  port.onmessage!({
    data: {
      id: msg.id,
      ok: false,
      error: {
        message: 'load_model failed: -111',
        code: 111,
        cAbiCode: -111,
        category: 3,
      },
    },
  });
  await assert.rejects(() => p, (e: unknown) => {
    assert.ok(isSDKException(e));
    assert.equal(e.code, ErrorCodes.MODEL_LOAD_FAILED);
    assert.equal(e.cAbiCode, -111);
    return true;
  });
});

test('catalog() returns whatever the process has registered', { skip: SKIP }, () => {
  // catalog.ts is a per-process REGISTRY, not a built-in catalog (the app
  // supplies its own table via registerCatalog()) -- register a fixture so
  // catalog() has something to return.
  clearCatalog();
  registerCatalog({
    'fixture-llm': {
      type: 'llm',
      files: [{ url: 'https://example.com/model.gguf', as: 'model.gguf' }],
      primary: 'model.gguf',
    },
  });
  try {
    const { exposed } = freshPreload();
    const cat = exposed.runanywhere.catalog();
    assert.equal(typeof cat, 'object');
    assert.ok(cat['fixture-llm'], 'includes the registered catalog id');
    assert.equal(cat['fixture-llm'].type, 'llm');
  } finally {
    clearCatalog();
  }
});

test('calls made BEFORE the handshake wait for the port, then post once connected', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  // No connect() yet — the port is null and ready is unresolved.
  const p = exposed.runanywhere.version();
  await tick();
  // Nothing could have been posted (no port). Now connect.
  const port = connect(state);
  await tick();
  assert.equal(port.posts.length, 1, 'the queued call posts after the handshake');
  const msg = port.last();
  port.onmessage!({ data: { id: msg.id, ok: true, result: 'ok' } });
  assert.equal(await p, 'ok');
});

test('reply ids are unique per in-flight call and route independently', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const p1 = exposed.runanywhere.version();
  const del = exposed.runanywhere.secure.delete as (k: string) => Promise<void>;
  const p2 = del('k');
  await tick();
  assert.equal(port.posts.length, 2);
  const [m1, m2] = port.posts;
  assert.notEqual(m1.id, m2.id, 'each call gets a distinct id');
  // Resolve out of order: reply to the 2nd first.
  port.onmessage!({ data: { id: m2.id, ok: true } });
  port.onmessage!({ data: { id: m1.id, ok: true, result: 'v' } });
  await p2;
  assert.equal(await p1, 'v');
});

test('an unknown reply id is ignored (no throw, no cross-talk)', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const port = connect(state);
  const p = exposed.runanywhere.version();
  await tick();
  const msg = port.last();
  // A stray message for an id we never sent must be a no-op.
  assert.doesNotThrow(() => port.onmessage!({ data: { id: 999999, ok: true, result: 'nope' } }));
  port.onmessage!({ data: { id: msg.id, ok: true, result: 'real' } });
  assert.equal(await p, 'real');
});

// What a host with a control plane answers while the SDK starts.
const HOST_REPLIES = {
  'v3.version': '9.9.9',
  'v3.hasControlPlane': true,
  'v3.devStagingBaseUrl': 'https://baked.example.test',
  'v3.devicePersistentId': 'device-1',
  'v3.configureControlPlane': SdkInitResult.encode(
    SdkInitResult.fromPartial({ httpApplicable: true, hasCompletedHttpSetup: true })
  ).finish(),
  version: '9.9.9',
};

for (const credentials of [undefined, { apiKey: 'key', baseUrl: 'https://backend.example.test' }]) {
  const name = credentials ? 'the account' : 'keyless telemetry';
  test(`a replacement host gets ${name} back before queued calls run`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const first = connect(state);
    await Promise.all([api.initialize('/sec', '/base', credentials), pump(first, HOST_REPLIES)]);
    const configured = first.posts.find((m) => m.method === 'v3.configureControlPlane');
    assert.ok(configured, 'the first host is configured');

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const queued = api.version();
    const second = connect(state);
    await pump(second, HOST_REPLIES);

    const methods = second.posts.map((m) => m.method);
    assert.equal(methods[0], 'v3.initialize');
    assert.deepEqual(second.posts[0].args, first.posts[0].args);
    const restored = second.posts.find((m) => m.method === 'v3.configureControlPlane');
    assert.deepEqual(restored?.args, configured.args, 'with the same request as before');
    assert.equal(methods.at(-1), 'version', 'the queued call runs last');
    assert.equal(await queued, '9.9.9');
  });
}

test('a replacement host gets the options that were applied, not later ignored ones', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const account = (apiKey: string) => ({ apiKey, baseUrl: 'https://backend.example.test' });
  await Promise.all([
    api.initialize('/sec', '/base', account('first-key')),
    api.initialize('/other', '/other', account('second-key')),
    pump(first, HOST_REPLIES),
  ]);
  await Promise.all([api.initialize('/late', '/late', account('late-key')), pump(first, HOST_REPLIES)]);
  const configured = first.posts.filter((m) => m.method === 'v3.configureControlPlane');
  assert.equal(configured.length, 1, 'only the first initialize() configures the host');

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);

  assert.deepEqual(second.posts[0].args, first.posts[0].args);
  const restored = second.posts.find((m) => m.method === 'v3.configureControlPlane');
  assert.deepEqual(restored?.args, configured[0].args);
});

test('an ignored initialize() during the sign-in does not replace the options', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const account = (apiKey: string) => ({ apiKey, baseUrl: 'https://backend.example.test' });
  const started = api.initialize('/sec', '/base', account('first-key'));
  await pump(first, HOST_REPLIES, 'v3.configureControlPlane');
  // The SDK is ready for local use now, so this one returns before the first.
  await api.initialize('/other', '/other', account('second-key'));
  await Promise.all([started, pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);

  assert.deepEqual(second.posts[0].args, first.posts[0].args);
  assert.deepEqual(
    second.posts.find((m) => m.method === 'v3.configureControlPlane')?.args,
    first.posts.find((m) => m.method === 'v3.configureControlPlane')?.args
  );
});

test('after a start that failed, the options of the next one count', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const failed = api.initialize('/bad', '/bad');
  await tick();
  first.onmessage!({ data: { id: first.last().id, ok: false, error: 'boom' } });
  await assert.rejects(() => failed, /boom/);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);

  assert.deepEqual(second.posts[0].args, [{ secureDir: '/sec', baseDir: '/base' }]);
});

test('a second port during the restore neither opens the gate early nor blocks it', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const queued = api.version();
  const second = connect(state);
  await tick();
  const third = connect(state);
  await tick();
  assert.deepEqual(second.posts.map((m) => m.method), ['v3.initialize']);
  assert.equal(third.posts.length, 0, 'the call still waits');

  await Promise.all([queued, pump(second, HOST_REPLIES), pump(third, HOST_REPLIES)]);
  const methods = [...second.posts, ...third.posts].map((m) => m.method);
  assert.equal(methods.filter((m) => m === 'v3.initialize').length, 1, 'the host is started once');
  assert.equal(methods.at(-1), 'version');
  await Promise.all([api.reset(), pump(third, HOST_REPLIES)]);
  assert.ok(third.posts.some((m) => m.method === 'v3.shutdown'), 'the restore has ended');
});

test('a host that dies while it is being restored leaves the calls waiting for the next one', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const queued = api.version();
  const second = connect(state);
  await tick();
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  await tick();
  const third = connect(state);
  await pump(third, HOST_REPLIES);

  assert.deepEqual(second.posts.map((m) => m.method), ['v3.initialize']);
  assert.ok(third.posts.some((m) => m.method === 'v3.configureControlPlane'));
  assert.equal(await queued, '9.9.9');
});

test('auth.state() tells how the sign-in of a replacement host went', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const auth = api.auth as AuthNamespace;
  const first = connect(state);
  const account = { apiKey: 'key', baseUrl: 'https://backend.example.test' };
  await Promise.all([api.initialize('/sec', '/base', account), pump(first, HOST_REPLIES)]);
  const signedIn = auth.state();
  await pump(first, { 'v3.authState': { authenticated: true } });
  assert.equal((await signedIn).status, 'authenticated');

  const events = (api.events as () => AsyncIterableIterator<{ type: string }>)();
  const nextEvent = events.next();
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  const offline = SdkInitResult.encode(
    SdkInitResult.fromPartial({ httpApplicable: true, warning: 'no network' })
  ).finish();
  const now = auth.state();
  await pump(second, {
    ...HOST_REPLIES,
    'v3.configureControlPlane': offline,
    'v3.authState': { authenticated: false },
  });
  const { status, message } = await now;
  assert.deepEqual({ status, message }, { status: 'offline', message: 'no network' });
  assert.equal((await nextEvent).value.type, 'authFailed');
});

for (const [moment, signOutBeforeTheNextHost] of [
  ['before its host dies', true],
  ['while the next host starts', false],
] as const) {
  test(`an app that signs out ${moment} stays signed out, also in another window`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const auth = api.auth as AuthNamespace;
    const events = (api.events as () => AsyncIterableIterator<{ type: string }>)();
    const firstEvent = events.next();
    const first = connect(state);
    const account = { apiKey: 'key', baseUrl: 'https://backend.example.test' };
    await Promise.all([api.initialize('/sec', '/base', account), pump(first, HOST_REPLIES)]);
    assert.equal((await firstEvent).value.type, 'ready');
    const signOut = () => state.ipcOn['runanywhere-signed-out']!({ ports: [] }, true);
    if (signOutBeforeTheNextHost) signOut();

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const now = auth.state();
    const second = connect(state);
    if (!signOutBeforeTheNextHost) signOut();
    await pump(second, { ...HOST_REPLIES, 'v3.authState': { authenticated: false } });
    const configured = second.posts.find((m) => m.method === 'v3.configureControlPlane');
    assert.equal((configured?.args[0] as ControlPlaneRequest).signIn, false);
    assert.equal((await now).message, 'signed out');

    const signIn = auth.retry();
    await pump(second, {
      'v3.retryControlPlane': HOST_REPLIES['v3.configureControlPlane'],
      'v3.authState': { authenticated: true },
    });
    assert.equal((await signIn).status, 'authenticated');
    const nextEvent = events.next();
    await events.return!();
    assert.equal((await nextEvent).done, true, 'a sign-out is no failed sign-in');
  });
}

test('an app that signed in again is signed in on the next host', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const account = { apiKey: 'key', baseUrl: 'https://backend.example.test' };
  await Promise.all([api.initialize('/sec', '/base', account), pump(first, HOST_REPLIES)]);
  for (const signedOut of [true, false]) {
    state.ipcOn['runanywhere-signed-out']!({ ports: [] }, signedOut);
  }
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  const configured = second.posts.find((m) => m.method === 'v3.configureControlPlane');
  assert.equal((configured?.args[0] as ControlPlaneRequest).signIn, true);
});

test('without an account, a sign-out does not stop the telemetry of the next host', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);
  state.ipcOn['runanywhere-signed-out']!({ ports: [] }, true);
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  const configured = second.posts.find((m) => m.method === 'v3.configureControlPlane');
  assert.equal((configured?.args[0] as ControlPlaneRequest).signIn, true);
});

test('a host that dies late in its first start is replaced by one that is started', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base', { apiKey: 'key', baseUrl: 'https://backend.example.test' });
  await pump(first, HOST_REPLIES, 'v3.hasControlPlane');
  assert.equal(first.last().method, 'v3.hasControlPlane');

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  await start;
  const queued = api.version();
  const second = connect(state);
  const offline = SdkInitResult.encode(SdkInitResult.fromPartial({ httpApplicable: true })).finish();
  await pump(second, { ...HOST_REPLIES, 'v3.configureControlPlane': offline });

  assert.deepEqual(second.posts[0].args, first.posts[0].args);
  assert.equal(second.posts[0].method, 'v3.initialize');
  assert.equal(await queued, '9.9.9');

  // The replacement came up offline, so the app signs in later.
  const signIn = (api.auth as AuthNamespace).retry();
  await pump(second, {
    'v3.retryControlPlane': HOST_REPLIES['v3.configureControlPlane'],
    'v3.authState': { authenticated: true },
  });
  assert.equal((await signIn).status, 'authenticated');
});

test('a start whose host died while the catalog was read fails when the next host does not start', { skip: SKIP }, async () => {
  registerCatalog({
    'fixture-llm': {
      type: 'llm',
      files: [{ url: 'https://example.com/model.gguf', as: 'model.gguf' }],
      primary: 'model.gguf',
    },
  });
  try {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const first = connect(state);
    const start = api.initialize('/sec', '/base');
    start.catch(() => {});
    await pump(first, HOST_REPLIES, 'v3.modelRegistryRegister');
    assert.equal(first.last().method, 'v3.modelRegistryRegister');

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const second = connect(state);
    await tick();
    second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
    await assert.rejects(() => start, /boom/);

    second.posts.length = 0;
    await Promise.all([api.initialize('/sec', '/base'), pump(second, HOST_REPLIES)]);
    assert.equal(second.posts[0].method, 'v3.initialize', 'the next call starts the host');
  } finally {
    clearCatalog();
  }
});

test('without an account, a sign-in that is asked for again still means none', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base');
  await pump(first, HOST_REPLIES, 'v3.configureControlPlane');
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  await start;
  const second = connect(state);
  await pump(second, HOST_REPLIES);

  const signIn = (api.auth as AuthNamespace).retry();
  await pump(second, {
    'v3.retryControlPlane': HOST_REPLIES['v3.configureControlPlane'],
    'v3.authState': { authenticated: false },
  });
  assert.equal((await signIn).status, 'disabled');
});

test('a retry after a host died early starts the next one once, and can fail and be repeated', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base');
  start.catch(() => {});
  await tick();
  assert.equal(first.last().method, 'v3.initialize');
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  await assert.rejects(() => start, /exited unexpectedly/);

  const retry = api.initialize('/sec', '/base');
  retry.catch(() => {});
  const second = connect(state);
  await tick();
  assert.deepEqual(second.posts.map((m) => m.method), ['v3.initialize']);
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await assert.rejects(() => retry, /boom/);

  second.posts.length = 0;
  await Promise.all([api.initialize('/sec', '/other'), pump(second, HOST_REPLIES)]);
  assert.deepEqual(second.posts[0].args, [{ baseDir: '/other', secureDir: '/sec' }]);
  assert.equal(second.posts.filter((m) => m.method === 'v3.initialize').length, 1);
});

for (const starts of [true, false]) {
  const outcome = starts ? 'goes on in the next one' : 'fails with it, and can be repeated';
  test(`a start whose host died while it read the stored token ${outcome}`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const first = connect(state);
    const start = api.initialize('/sec', '/base');
    start.catch(() => {});
    await pump(first, HOST_REPLIES, 'v3.secureGet');
    assert.equal(first.last().method, 'v3.secureGet');

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const second = connect(state);
    await tick();
    assert.deepEqual(second.posts.map((m) => m.method), ['v3.initialize'], 'the host is started first');
    if (!starts) {
      second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
      await start.catch(() => {});
      second.posts.length = 0;
    }
    await Promise.all([starts ? start : api.initialize('/sec', '/base'), pump(second, HOST_REPLIES)]);
    assert.equal(second.posts.filter((m) => m.method === 'v3.initialize').length, 1);
    const version = api.version();
    await pump(second, HOST_REPLIES);
    assert.equal(await version, '9.9.9');
  });
}

for (const call of ['v3.secureGet', 'v3.modelRegistryDiscover', 'v3.devicePersistentId']) {
  test(`a start whose host died in ${call} signs in once on the next one`, { skip: SKIP }, async () => {
    registerCatalog({
      'fixture-llm': {
        type: 'llm',
        files: [{ url: 'https://example.com/model.gguf', as: 'model.gguf' }],
        primary: 'model.gguf',
      },
    });
    try {
      const { exposed, state } = freshPreload();
      const api = exposed.runanywhere;
      const first = connect(state);
      const account = { apiKey: 'key', baseUrl: 'https://backend.example.test' };
      const start = api.initialize('/sec', '/base', account);
      await pump(first, HOST_REPLIES, call);
      assert.equal(first.last().method, call);

      state.ipcOn['runanywhere-host-exited']!({ ports: [] });
      const second = connect(state);
      await Promise.all([start, pump(second, HOST_REPLIES)]);
      const signIns = second.posts.filter((m) => m.method === 'v3.configureControlPlane');
      assert.equal(signIns.length, 1);
      assert.equal((api.deviceId as () => string)(), 'device-1');
    } finally {
      clearCatalog();
    }
  });
}

test('a replacement host that does not start fails the calls until initialize() starts it', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const queued = api.version();
  const duringRestore = api.initialize('/sec', '/base');
  const second = connect(state);
  const waiting = api.initialize('/sec', '/base');
  await tick();
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await assert.rejects(() => duringRestore, /boom/);
  await assert.rejects(() => queued, /boom/);
  await assert.rejects(() => waiting, /boom/);
  await assert.rejects(() => api.ready(), /boom/);
  await assert.rejects(() => api.version(), /boom/);
  assert.deepEqual(second.posts.map((m) => m.method), ['v3.initialize'], 'nothing reaches the host');

  second.posts.length = 0;
  const retries = [api.initialize('/sec', '/base'), api.initialize('/sec', '/base')];
  const next = api.version();
  await Promise.all([...retries, pump(second, HOST_REPLIES)]);
  const starts = second.posts.filter((m) => m.method === 'v3.initialize');
  assert.deepEqual(starts.map((m) => m.args), [first.posts[0].args], 'both calls share one start');
  assert.equal(second.posts.at(-1)?.method, 'version');
  assert.equal(await next, '9.9.9');
});

test('isReady() is true only while a started host is there', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const isReady = api.isReady as () => boolean;
  const first = connect(state);
  assert.equal(isReady(), false);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);
  assert.equal(isReady(), true);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  assert.equal(isReady(), false, 'the host is gone');
  const second = connect(state);
  await tick();
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await assert.rejects(() => api.ready(), /boom/);
  assert.equal(isReady(), false, 'the next one did not start');

  second.posts.length = 0;
  await Promise.all([api.initialize('/sec', '/base'), pump(second, HOST_REPLIES)]);
  assert.equal(isReady(), true, 'now it did');
});

test('a new host after one that did not start gets a start of its own', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await tick();
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await assert.rejects(() => api.ready(), /boom/);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const queued = api.version();
  const third = connect(state);
  await pump(third, HOST_REPLIES);

  assert.equal(third.posts[0].method, 'v3.initialize');
  assert.equal(await queued, '9.9.9');
});

test('reset() after a replacement host did not start lets the app start with other options', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await tick();
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await assert.rejects(() => api.ready(), /boom/);

  second.posts.length = 0;
  await Promise.all([api.reset(), pump(second, HOST_REPLIES)]);
  assert.deepEqual(second.posts.map((m) => m.method), ['v3.unload', 'v3.shutdown']);

  second.posts.length = 0;
  await Promise.all([api.initialize('/sec', '/other'), pump(second, HOST_REPLIES)]);
  assert.equal(second.posts[0].method, 'v3.initialize');
  assert.deepEqual(second.posts[0].args, [{ baseDir: '/other', secureDir: '/sec' }]);
});

for (const connected of [false, true]) {
  const when = connected ? 'starts' : 'is due';
  test(`reset() while a replacement host ${when} shuts it down, also when it fails`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const first = connect(state);
    await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const early = connected ? null : api.reset();
    const second = connect(state);
    await tick();
    const reset = early ?? api.reset();
    second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
    await Promise.all([reset, pump(second, HOST_REPLIES)]);
    assert.deepEqual(
      second.posts.map((m) => m.method),
      ['v3.initialize', 'v3.unload', 'v3.shutdown']
    );

    second.posts.length = 0;
    await Promise.all([api.initialize('/sec', '/other'), pump(second, HOST_REPLIES)]);
    assert.deepEqual(second.posts[0].args, [{ baseDir: '/other', secureDir: '/sec' }]);
  });
}

test('reset() during the first start waits for it and shuts the host down', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base');
  await Promise.all([start, api.reset(), pump(first, HOST_REPLIES)]);
  assert.deepEqual(first.posts.slice(-2).map((m) => m.method), ['v3.unload', 'v3.shutdown']);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await Promise.all([api.initialize('/sec', '/other'), pump(second, HOST_REPLIES)]);
  assert.deepEqual(second.posts[0].args, [{ baseDir: '/other', secureDir: '/sec' }]);
});

test('reset() during a first start whose host died settles when the next host fails too', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base');
  start.catch(() => {});
  await pump(first, HOST_REPLIES, 'v3.secureGet');
  const reset = api.reset();

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await tick();
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await Promise.all([reset, pump(second, HOST_REPLIES)]);

  second.posts.length = 0;
  await Promise.all([api.initialize('/sec', '/other'), pump(second, HOST_REPLIES)]);
  assert.deepEqual(second.posts[0].args, [{ baseDir: '/other', secureDir: '/sec' }]);
});

test('a host replaced after reset() is not started again', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(first, HOST_REPLIES)]);
  await Promise.all([api.reset(), pump(first, HOST_REPLIES)]);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);

  assert.deepEqual(second.posts, []);
});

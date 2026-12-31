// Unit tests for the renderer preload (src/process/preload.ts): it exposes the
// window.runanywhere API over contextBridge, correlates request/reply by id over
// a MessagePort, routes streamed tokens to onToken callbacks, and gates every
// call on the port handshake. We mock 'electron' (contextBridge + ipcRenderer)
// and drive a fake MessagePort — no real Electron / renderer needed.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import * as path from 'node:path';

import {
  DownloadPlanResult,
  DownloadProgress,
  DownloadStartResult,
  DownloadState,
} from '@runanywhere/proto-ts/download_service';
import { LoraAdapterCatalogEntry } from '@runanywhere/proto-ts/lora_options';
import { ModelGetResult, ModelInfo } from '@runanywhere/proto-ts/model_types';
import { SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

import { isSDKException, ErrorCodes } from '../../dist/errors';
import { registerCatalog, clearCatalog } from '../../dist/catalog';
import type { Catalog } from '../../dist/catalog';
import type { LoraNamespace, ModelsNamespace } from '../../dist/api/assets';
import type { ControlPlaneRequest } from '../../dist/api/backend';
import type { AuthNamespace } from '../../dist/api/facade';
import { ModelCategory } from '../../dist/api/types';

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

/** A request posted to the host: the preload's own `{ id, method, args, run }`. */
interface PostedRequest {
  id: number;
  method: string;
  args: unknown[];
  run?: string;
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
  for (let i = 0; i < 24; i++) {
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
  'v3.initialize': { run: 'run-1', signOuts: 0 },
  'v3.hostRun': 'run-1',
  'v3.version': '9.9.9',
  'v3.hasControlPlane': true,
  'v3.devStagingBaseUrl': 'https://baked.example.test',
  'v3.devicePersistentId': 'device-1',
  'v3.configureControlPlane': SdkInitResult.encode(
    SdkInitResult.fromPartial({ httpApplicable: true, hasCompletedHttpSetup: true })
  ).finish(),
  version: '9.9.9',
};

/** The answers in a later run: no two runs have the same name. */
const laterRun = (run: string): typeof HOST_REPLIES => ({
  ...HOST_REPLIES,
  'v3.initialize': { run, signOuts: 0 },
  'v3.hostRun': run,
});
const SECOND_HOST = laterRun('run-2');

/** The main process says that some window shut the SDK down. */
function shutDown(state: FakeState, run: string): void {
  state.ipcOn['runanywhere-host-shut-down']!({ ports: [] }, run);
}

/** The arguments with which the next host is started and configured. */
function restoring(posted: PostedRequest | undefined): unknown[] {
  const request = posted?.args[0] as ControlPlaneRequest;
  assert.ok(!request.restoring);
  return [{ ...request, restoring: true }];
}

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
    assert.deepEqual(second.posts[0].args, restoring(first.posts[0]));
    const restored = second.posts.find((m) => m.method === 'v3.configureControlPlane');
    assert.deepEqual(restored?.args, restoring(configured), 'with the same request as before');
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

  assert.deepEqual(second.posts[0].args, restoring(first.posts[0]));
  const restored = second.posts.find((m) => m.method === 'v3.configureControlPlane');
  assert.deepEqual(restored?.args, restoring(configured[0]));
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

  assert.deepEqual(second.posts[0].args, restoring(first.posts[0]));
  assert.deepEqual(
    second.posts.find((m) => m.method === 'v3.configureControlPlane')?.args,
    restoring(first.posts.find((m) => m.method === 'v3.configureControlPlane'))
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

  assert.deepEqual(second.posts[0].args, [
    { secureDir: '/sec', baseDir: '/base', restoring: true },
  ]);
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

test('an app that signed out stays signed out on the next host', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const auth = api.auth as AuthNamespace;
  const events = (api.events as () => AsyncIterableIterator<{ type: string }>)();
  const firstEvent = events.next();
  const first = connect(state);
  const account = { apiKey: 'key', baseUrl: 'https://backend.example.test' };
  await Promise.all([api.initialize('/sec', '/base', account), pump(first, HOST_REPLIES)]);
  assert.equal((await firstEvent).value.type, 'ready');

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const now = auth.state();
  const second = connect(state);
  const signedOut = SdkInitResult.encode(
    SdkInitResult.fromPartial({ httpApplicable: true, warning: 'signed out' })
  ).finish();
  await pump(second, {
    ...HOST_REPLIES,
    'v3.configureControlPlane': signedOut,
    'v3.authState': { authenticated: false },
  });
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

test('a host that dies late in its first start is replaced by one that is started', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  let isDone = false;
  const start = api
    .initialize('/sec', '/base', { apiKey: 'key', baseUrl: 'https://backend.example.test' })
    .then(() => (isDone = true));
  await pump(first, HOST_REPLIES, 'v3.hasControlPlane');
  assert.equal(first.last().method, 'v3.hasControlPlane');

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  await tick();
  assert.equal(isDone, false, 'there is no host that is started');
  const queued = api.version();
  const second = connect(state);
  const offline = SdkInitResult.encode(SdkInitResult.fromPartial({ httpApplicable: true })).finish();
  await Promise.all([
    start,
    pump(second, { ...HOST_REPLIES, 'v3.configureControlPlane': offline }),
  ]);

  assert.deepEqual(second.posts[0].args, restoring(first.posts[0]));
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
  const second = connect(state);
  await Promise.all([start, pump(second, HOST_REPLIES)]);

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

for (const call of [
  'v3.secureGet',
  'v3.modelRegistryDiscover',
  'v3.devicePersistentId',
  'v3.configureControlPlane',
  'v3.hostRun',
]) {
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
      await Promise.all([start, pump(second, SECOND_HOST)]);
      const signIns = second.posts.filter((m) => m.method === 'v3.configureControlPlane');
      assert.equal(signIns.length, 1);
      assert.equal((api.deviceId as () => string)(), 'device-1');
      const now = (api.auth as AuthNamespace).state();
      await pump(second, { 'v3.authState': { authenticated: false } });
      assert.doesNotMatch((await now).message, /exited/, 'the sign-in of the next host counts');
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
  assert.deepEqual(
    starts.map((m) => m.args),
    [restoring(first.posts[0])],
    'both calls share one start'
  );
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

const ONE_MODEL: Catalog = {
  'fixture-llm': {
    type: 'llm',
    files: [{ url: 'https://example.com/model.gguf', as: 'model.gguf' }],
    primary: 'model.gguf',
  },
};
const FIRST_ACCOUNT = { apiKey: 'first-key', baseUrl: 'https://backend.example.test' };
const NEXT_ACCOUNT = { ...FIRST_ACCOUNT, apiKey: 'next-key' };

/** The API keys that a host was configured with. */
function keysOf(port: FakePort): string[] {
  return port.posts
    .filter((m) => m.method === 'v3.configureControlPlane')
    .map((m) => (m.args[0] as ControlPlaneRequest).apiKey);
}

test('a shutdown in another window ends the start of this one', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const isReady = api.isReady as () => boolean;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);

  shutDown(state, 'an earlier run');
  assert.equal(isReady(), true, 'this window started after that one');
  shutDown(state, 'run-1');
  assert.equal(isReady(), false);
  assert.equal((api.deviceId as () => string)(), '');
  first.posts.length = 0;
  await assert.rejects((api.auth as AuthNamespace).retry(), /not initialized/i);
  assert.equal(first.posts.length, 0, 'nothing reaches the host');

  await Promise.all([api.initialize('/sec', '/other', NEXT_ACCOUNT), pump(first, SECOND_HOST)]);
  assert.equal(isReady(), true);
  assert.deepEqual(first.posts[0].args, [{ secureDir: '/sec', baseDir: '/other' }]);
  assert.deepEqual(keysOf(first), ['next-key']);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  assert.deepEqual(keysOf(second), ['next-key'], 'the next host gets the last options');
});

test('after a shutdown in another window the next host is not started by this one', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  shutDown(state, 'run-1');

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  assert.deepEqual(second.posts, []);
});

for (const [moment, restore] of [
  ['is due', async () => null],
  ['starts', async (state: FakeState) => {
    const second = connect(state);
    await pump(second, SECOND_HOST, 'v3.secureGet');
    return second;
  }],
  ['did not start', async (state: FakeState) => {
    const second = connect(state);
    await tick();
    second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
    await tick();
    return second;
  }],
] as const) {
  test(`a shutdown in another window while a replacement host ${moment} is not undone`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const first = connect(state);
    await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const queued = assert.rejects(api.version(), /another window shut the SDK down|boom/);
    let second = await restore(state);
    shutDown(state, 'run-2');
    await queued;
    second ??= connect(state);
    await pump(second, laterRun('run-3'));
    assert.deepEqual(keysOf(second), [], 'the old account is not signed in');
    assert.equal((api.isReady as () => boolean)(), false);

    second.posts.length = 0;
    await Promise.all([api.initialize('/sec', '/other', NEXT_ACCOUNT), pump(second, laterRun('run-3'))]);
    assert.deepEqual(second.posts[0].args, [{ secureDir: '/sec', baseDir: '/other' }]);
    assert.deepEqual(keysOf(second), ['next-key']);
    assert.equal((api.isReady as () => boolean)(), true);
  });
}

test('a start fails when it hears of the shutdown before the host answers', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base', FIRST_ACCOUNT);
  const failed = assert.rejects(start, /was shut down meanwhile/);
  await pump(first, HOST_REPLIES, 'v3.configureControlPlane');
  shutDown(state, 'run-1');
  await pump(first, HOST_REPLIES); // the answers were on their way before the shutdown
  await failed;
  assert.equal((api.isReady as () => boolean)(), false);

  first.posts.length = 0;
  await Promise.all([api.initialize('/sec', '/other', NEXT_ACCOUNT), pump(first, SECOND_HOST)]);
  assert.deepEqual(keysOf(first), ['next-key']);
});

test('a start fails when it hears of the shutdown while the last answer is on its way', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const answer = (method: keyof typeof HOST_REPLIES) => {
    assert.equal(first.last().method, method);
    first.onmessage!({ data: { id: first.last().id, ok: true, result: HOST_REPLIES[method] } });
  };
  const failed = assert.rejects(
    api.initialize('/sec', '/base', FIRST_ACCOUNT),
    /was shut down meanwhile/
  );
  await pump(first, HOST_REPLIES, 'v3.configureControlPlane');
  answer('v3.configureControlPlane');
  await tick();
  shutDown(state, 'run-1');
  answer('v3.hostRun');
  await failed;
  assert.equal((api.isReady as () => boolean)(), false);
});

test('a first start whose host died fails when another window shuts the next host down', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api.initialize('/sec', '/base', FIRST_ACCOUNT);
  const failed = assert.rejects(start, /was shut down meanwhile/);
  await pump(first, HOST_REPLIES, 'v3.secureGet');
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, SECOND_HOST, 'v3.secureGet');
  shutDown(state, 'run-2');
  await Promise.all([failed, pump(second, { ...SECOND_HOST, 'v3.hostRun': 'run-3' })]);
  assert.deepEqual(keysOf(second), []);
  assert.equal((api.isReady as () => boolean)(), false);
});

test('each request names the run of the host that it belongs to', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const auth = api.auth as AuthNamespace;
  const runsOf = (port: FakePort) => port.posts.map((m) => m.run);
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  assert.equal(runsOf(first)[0], undefined, 'the start does not know it yet');
  assert.deepEqual([...new Set(runsOf(first).slice(1))], ['run-1']);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const signOut = auth.clear(); // waits for the next host
  const second = connect(state);
  await Promise.all([signOut, pump(second, SECOND_HOST)]);
  assert.equal(second.last().method, 'v3.clearAuth');
  assert.equal(runsOf(second)[0], undefined);
  assert.deepEqual([...new Set(runsOf(second).slice(1))], ['run-2']);

  second.posts.length = 0;
  await Promise.all([api.reset(), pump(second, SECOND_HOST)]);
  assert.deepEqual(second.posts.map(({ method, run }) => [method, run]), [
    ['v3.unload', 'run-2'],
    ['v3.shutdown', 'run-2'],
  ]);
  void api.version();
  await tick();
  assert.equal(second.last().run, undefined, 'after the shutdown there is none');
});

const NOTHING = new Uint8Array(); // an answer without a model in it
const REGISTERED = ModelInfo.encode(ModelInfo.fromPartial({ id: 'model' })).finish();

/** Calls of several requests: the first one, and the last, which changes what is stored. */
const CALLS_IN_STEPS = [
  {
    name: 'models.delete()',
    call: ({ models }: MainWorldApi) => (models as unknown as ModelsNamespace).delete('model'),
    first: 'v3.modelRegistryGet',
    last: 'v3.deleteModel',
  },
  {
    name: 'lora.registerArtifact()',
    call: ({ lora }: MainWorldApi) =>
      (lora as LoraNamespace).registerArtifact(
        LoraAdapterCatalogEntry.fromPartial({ id: 'adapter' }),
        ModelInfo.fromPartial({})
      ),
    first: 'v3.loraRegisterProto',
    last: 'v3.modelRegistryRegister',
  },
];
for (const { name, call, first, last } of CALLS_IN_STEPS) {
  test(`${name} does not reach the next start of the SDK`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const port = connect(state);
    await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(port, HOST_REPLIES)]);
    const refused = assert.rejects(call(api), /shut down meanwhile/);
    await pump(port, HOST_REPLIES, first);
    shutDown(state, 'run-1');
    const next = api.initialize('/sec', '/other', NEXT_ACCOUNT);
    const replies = { ...SECOND_HOST, [first]: NOTHING, [last]: NOTHING };
    await Promise.all([refused, next, pump(port, replies)]);
    assert.equal(port.posts.some(({ method }) => method === last), false);

    port.posts.length = 0;
    await Promise.all([call(api), pump(port, replies)]);
    assert.deepEqual([port.last().method, port.last().run], [last, 'run-2']);
  });
}

test('models changes nothing in a window that has not started the SDK', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const models = api.models as unknown as ModelsNamespace;
  const port = connect(state);
  const refuseAll = () => {
    const changes = [
      models.delete('model'),
      models.cancel('model'),
      models.pause('model'),
      models.unregister('model'),
      models.unloadAll(),
      models.resume('model'),
    ];
    assert.throws(() => models.download('model'), /not initialized/i);
    return Promise.all(changes.map((change) => assert.rejects(change, /not initialized/i)));
  };
  /** An app may list its models before it starts the SDK. */
  const registerOne = async () => {
    const registration = {
      id: 'model',
      name: 'Model',
      category: ModelCategory.LANGUAGE,
      url: 'https://models.example.test/a.gguf',
    };
    const registered = models.register(registration);
    await tick();
    assert.deepEqual(port.posts.map(({ method }) => method), ['v3.modelRegisterFromUrl']);
    await Promise.all([registered, pump(port, { 'v3.modelRegisterFromUrl': REGISTERED })]);
  };
  await refuseAll();
  await registerOne();
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(port, HOST_REPLIES)]);
  shutDown(state, 'run-1');
  port.posts.length = 0;
  await refuseAll();
  await registerOne();
});

/** A window that waits for the progress of a download, and the port of its host. */
async function downloading(t: { after(cleanUp: () => void): void }) {
  const baseDir = mkdtempSync(path.join(tmpdir(), 'ra-download-'));
  t.after(() => rmSync(baseDir, { recursive: true, force: true }));
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const models = api.models as unknown as ModelsNamespace;
  const port = connect(state);
  await Promise.all([api.initialize('/sec', baseDir, FIRST_ACCOUNT), pump(port, HOST_REPLIES)]);
  const drained = (async () => {
    for await (const event of models.download('model')) void event;
  })();
  const ended = assert.rejects(drained, /shut down meanwhile/);
  const replies = {
    'v3.modelRegistryGet': ModelGetResult.encode(
      ModelGetResult.fromPartial({ found: true, model: { id: 'model' } })
    ).finish(),
    'v3.downloadPlan': DownloadPlanResult.encode(
      DownloadPlanResult.fromPartial({ canStart: true })
    ).finish(),
    'v3.downloadStart': DownloadStartResult.encode(
      DownloadStartResult.fromPartial({ accepted: true, taskId: 'task' })
    ).finish(),
  };
  await pump(port, replies, 'v3.downloadWatch');
  assert.equal(port.last().method, 'v3.downloadWatch');
  return { state, port, ended };
}

test('a download ends with the start that it belongs to', { skip: SKIP }, async (t) => {
  const { state, ended } = await downloading(t);
  shutDown(state, 'run-1');
  await ended;
});

test('a download that reads its progress when the start ends fails once', { skip: SKIP }, async (t) => {
  const { state, port, ended } = await downloading(t);
  const token = DownloadProgress.encode(
    DownloadProgress.fromPartial({
      modelId: 'model',
      state: DownloadState.DOWNLOAD_STATE_DOWNLOADING,
    })
  ).finish();
  port.onmessage!({ data: { id: port.last().id, token } });
  await tick();
  assert.equal(port.last().method, 'v3.downloadProgressPercent');
  shutDown(state, 'run-1');
  await ended; // the test runner reports a rejection that nothing handles
});

test('models.refresh() asks the host for nothing after a shutdown', { skip: SKIP }, async (t) => {
  const warn = t.mock.method(console, 'warn', () => {});
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const port = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(port, HOST_REPLIES)]);
  shutDown(state, 'run-1');
  port.posts.length = 0;
  await (api.models as unknown as ModelsNamespace).refresh();
  assert.equal(port.posts.length, 0);
  assert.match(String(warn.mock.calls.at(-1)?.arguments), /not initialized/);
});

test('a host that did not start is shut down without the name of a run', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await tick();
  second.onmessage!({ data: { id: second.last().id, ok: false, error: 'boom' } });
  await tick();
  second.posts.length = 0;
  await Promise.all([api.reset(), pump(second, SECOND_HOST)]);
  assert.deepEqual(second.posts.map(({ method, run }) => [method, run]), [
    ['v3.unload', undefined],
    ['v3.shutdown', undefined],
  ]);
});

test('a replacement host that is over sends nothing into the start of another window', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const first = connect(state);
  await Promise.all([
    exposed.runanywhere.initialize('/sec', '/base', FIRST_ACCOUNT),
    pump(first, HOST_REPLIES),
  ]);
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  registerCatalog(ONE_MODEL);
  try {
    await pump(second, SECOND_HOST, 'v3.secureGet');
    shutDown(state, 'run-2');
    second.posts.splice(0, second.posts.length - 1); // only the open question is left
    await pump(second, { ...laterRun('run-3'), 'v3.secureGet': 'token of the first' });
    assert.deepEqual(second.posts.map((m) => m.method), ['v3.secureGet']);
  } finally {
    clearCatalog();
  }
});

test('a host that answers the start in an unknown form is not used', { skip: SKIP }, async () => {
  const marks = [undefined, NaN, 0.5, -1].map((signOuts) => ({ run: 'run-1', signOuts }));
  for (const mark of [0, null, { run: '', signOuts: 0 }, ...marks]) {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const port = connect(state);
    await Promise.all([
      assert.rejects(api.initialize('/sec', '/base'), /not from this SDK version/),
      pump(port, { ...HOST_REPLIES, 'v3.initialize': mark }),
    ]);
    assert.equal((api.isReady as () => boolean)(), false);
  }
});

test('an older host, which tells nothing about its runs, still starts', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const port = connect(state);
  await Promise.all([api.initialize('/sec', '/base'), pump(port, { ...HOST_REPLIES, 'v3.initialize': undefined })]);
  assert.equal((api.isReady as () => boolean)(), true);
});

for (const [when, sendsWord] of [['was reported', true], ['was not reported', false]] as const) {
  test(`reset() whose shutdown fails ends the start, when it ${when}`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const first = connect(state);
    await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
    const failed = assert.rejects(api.reset(), /native/);
    await pump(first, HOST_REPLIES, 'v3.shutdown');
    if (sendsWord) shutDown(state, 'run-1');
    first.onmessage!({ data: { id: first.last().id, ok: false, error: 'native' } });
    await failed;
    assert.equal((api.isReady as () => boolean)(), false);

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const second = connect(state);
    await pump(second, SECOND_HOST);
    assert.deepEqual(second.posts, [], 'the next host does not start by itself');
    await Promise.all([api.initialize('/sec', '/other', NEXT_ACCOUNT), pump(second, SECOND_HOST)]);
    assert.deepEqual(keysOf(second), ['next-key']);
  });
}

test('reset() that could not unload leaves the SDK as it is', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const failed = assert.rejects(api.reset(), /busy/);
  await tick();
  first.onmessage!({ data: { id: first.last().id, ok: false, error: 'busy' } });
  await failed;
  assert.equal((api.isReady as () => boolean)(), true);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  assert.deepEqual(keysOf(second), ['first-key'], 'the next host is started as before');
});

test('a start that hears of the shutdown before its first answer is not made again', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const failed = assert.rejects(
    api.initialize('/sec', '/base', FIRST_ACCOUNT),
    /was shut down meanwhile/
  );
  await tick();
  shutDown(state, 'run-1');
  await pump(first, HOST_REPLIES, 'v3.secureGet');
  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await Promise.all([failed, pump(second, SECOND_HOST)]);
  assert.deepEqual(first.posts.map((m) => m.method), ['v3.initialize']);
  assert.deepEqual(second.posts, []);
});

test('late word of the shutdown that undid a start does not count for the next one', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([
    assert.rejects(api.initialize('/sec', '/base', FIRST_ACCOUNT), /was shut down meanwhile/),
    pump(first, { ...HOST_REPLIES, 'v3.hostRun': 'run-2' }),
  ]);
  first.posts.length = 0;
  const start = api.initialize('/sec', '/other', NEXT_ACCOUNT);
  await tick();
  shutDown(state, 'run-1');
  await Promise.all([start, pump(first, SECOND_HOST)]);
  assert.equal((api.isReady as () => boolean)(), true);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  assert.deepEqual(keysOf(second), ['next-key'], 'the next host is started again');
});

for (const comes of ['fails', 'comes late']) {
  test(`an auth.retry() that ${comes} after a shutdown in another window does not count`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const auth = api.auth as AuthNamespace;
    const first = connect(state);
    await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
    let port = first;
    if (comes === 'fails') state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const retry = assert.rejects(auth.retry(), /was shut down meanwhile/);
    await tick();
    const { id } = first.last();
    shutDown(state, comes === 'fails' ? 'run-2' : 'run-1');
    await retry; // without an answer

    const start = api.initialize('/sec', '/other', NEXT_ACCOUNT);
    await tick();
    if (comes === 'fails') port = connect(state);
    else first.onmessage!({ data: { id, ok: true, result: HOST_REPLIES['v3.configureControlPlane'] } });
    await Promise.all([start, pump(port, laterRun('run-3'))]);
    assert.equal(keysOf(port).at(-1), 'next-key', 'the new start signs in');
  });
}

test('an auth.retry() that another window interrupts while it reads the state fails', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const retry = assert.rejects((api.auth as AuthNamespace).retry(), /was shut down meanwhile/);
  const signedIn = HOST_REPLIES['v3.configureControlPlane'];
  await pump(first, { ...HOST_REPLIES, 'v3.retryControlPlane': signedIn }, 'v3.authState');
  assert.equal(first.last().method, 'v3.authState');
  shutDown(state, 'run-1');
  await retry;
});

test('an auth.retry() that a shutdown ends says nothing about the account', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const auth = api.auth as AuthNamespace;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const retry = assert.rejects(auth.retry(), /was shut down meanwhile/);
  await tick();
  shutDown(state, 'run-1');
  await retry;
  const replies = { ...HOST_REPLIES, 'v3.authState': { authenticated: false } };
  const [info] = await Promise.all([auth.state(), pump(first, replies)]);
  assert.equal(info.status, 'disabled');
});

test('setHfToken() stores nothing after a shutdown in another window', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const setToken = api.setHfToken as (token: string) => Promise<void>;
  const token = assert.rejects(setToken('hf_token'), /was shut down meanwhile/);
  await tick();
  const { id, method } = first.last();
  assert.equal(method, 'v3.hfTokenSet');
  shutDown(state, 'run-1');
  first.posts.length = 0;
  await Promise.all([api.initialize('/other', '/base', NEXT_ACCOUNT), pump(first, SECOND_HOST)]);
  first.onmessage!({ data: { id, ok: true } });
  await token;
  await pump(first, SECOND_HOST);
  assert.equal(first.posts.some((m) => m.method === 'v3.secureSet'), false);
});

test('two reset() calls at the same moment do not undo the start after them', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  first.posts.length = 0;
  const [reset, other] = [api.reset(), api.reset()];
  await pump(first, HOST_REPLIES, 'v3.shutdown');
  assert.deepEqual(first.posts.map((m) => m.method), ['v3.unload', 'v3.shutdown']);
  first.onmessage!({ data: { id: first.last().id, ok: true } });
  await reset;
  const start = api.initialize('/sec', '/other', NEXT_ACCOUNT);
  await Promise.all([other, start, pump(first, SECOND_HOST)]);
  assert.equal((api.isReady as () => boolean)(), true);

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, HOST_REPLIES);
  assert.deepEqual(keysOf(second), ['next-key'], 'the next host is started again');
});

for (const moment of ['is started', 'signs in', 'is restored'] as const) {
  test(`reset() and at once initialize() with other options, while the host ${moment}`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    let port = connect(state);
    const started = api.initialize('/sec', '/base', FIRST_ACCOUNT);
    await pump(port, HOST_REPLIES, moment === 'signs in' ? 'v3.configureControlPlane' : undefined);
    if (moment === 'is restored') {
      state.ipcOn['runanywhere-host-exited']!({ ports: [] });
      port = connect(state);
    }
    const done = Promise.all([started, api.reset(), api.initialize('/sec', '/other', NEXT_ACCOUNT)]);
    await Promise.all([done, pump(port, HOST_REPLIES), pump(port, HOST_REPLIES)]);
    assert.equal((api.isReady as () => boolean)(), true);
    assert.equal(keysOf(port).at(-1), 'next-key');

    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    const next = connect(state);
    await pump(next, SECOND_HOST);
    assert.deepEqual(keysOf(next), ['next-key'], 'the next host gets the last options');
  });
}

for (const [call, isBack] of [['v3.unload', true], ['v3.shutdown', false]] as const) {
  test(`initialize() at once after a reset() that fails with ${call} fails too`, { skip: SKIP }, async () => {
    const { exposed, state } = freshPreload();
    const api = exposed.runanywhere;
    const isReady = api.isReady as () => boolean;
    const first = connect(state);
    await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
    const failed = [api.reset(), api.initialize('/next', '/other', NEXT_ACCOUNT)].map((asked) =>
      assert.rejects(asked, /exited unexpectedly/)
    );
    await pump(first, HOST_REPLIES, call);
    state.ipcOn['runanywhere-host-exited']!({ ports: [] });
    await Promise.all(failed); // also when there is no other host yet

    const second = connect(state);
    await pump(second, SECOND_HOST);
    assert.equal(isReady(), isBack);
    assert.deepEqual(keysOf(second), isBack ? ['first-key'] : []);
    const again = [api.reset(), api.initialize('/next', '/other', NEXT_ACCOUNT)];
    await Promise.all([...again, pump(second, SECOND_HOST), pump(second, SECOND_HOST)]);
    assert.equal(isReady(), true);
    assert.equal(keysOf(second).at(-1), 'next-key');
    const starts = second.posts.filter(({ method }) => method === 'v3.initialize');
    assert.deepEqual(starts.at(-1)?.args, [{ secureDir: '/next', baseDir: '/other' }]);
  });
}

test('auth.clear() just before initialize() does not sign the new account out', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const signOut = assert.rejects((api.auth as AuthNamespace).clear(), /not initialized/i);
  const start = api.initialize('/sec', '/base', FIRST_ACCOUNT);
  await Promise.all([signOut, start, pump(first, HOST_REPLIES)]);
  assert.equal(first.posts.some(({ method }) => method === 'v3.clearAuth'), false);
});

test('auth.clear() at once after reset() and initialize() signs the new account out', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const start = [api.reset(), api.initialize('/sec', '/other', NEXT_ACCOUNT)];
  const signOut = (api.auth as AuthNamespace).clear();
  await Promise.all([...start, signOut, pump(first, HOST_REPLIES), pump(first, HOST_REPLIES)]);
  assert.deepEqual(keysOf(first), ['first-key', 'next-key']);
  assert.equal(first.last().method, 'v3.clearAuth');
});

test('auth.clear() at once after reset() fails as it does when the reset is over', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const reset = api.reset();
  const signOut = assert.rejects((api.auth as AuthNamespace).clear(), /not initialized/i);
  await Promise.all([reset, signOut, pump(first, HOST_REPLIES)]);
  assert.equal(first.posts.some(({ method }) => method === 'v3.clearAuth'), false);
});

test('auth.clear() during a start that fails does not sign the next account out', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const start = api
    .initialize('/sec', '/base', FIRST_ACCOUNT)
    .catch(() => api.initialize('/sec', '/other', NEXT_ACCOUNT));
  const signOut = assert.rejects((api.auth as AuthNamespace).clear(), /not initialized/i);
  await tick();
  const [{ id }] = first.posts.splice(0);
  first.onmessage!({ data: { id, ok: false, error: { message: 'no such folder' } } });
  await Promise.all([start, signOut, pump(first, HOST_REPLIES)]);
  assert.deepEqual(keysOf(first), ['next-key']);
  assert.equal(first.posts.some(({ method }) => method === 'v3.clearAuth'), false);
});

test('the first initialize() after reset() counts, not one that is made when the reset is over', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const later = api.reset().then(() => api.initialize('/late', '/late'));
  const start = api.initialize('/sec', '/other', NEXT_ACCOUNT);
  await Promise.all([later, start, pump(first, HOST_REPLIES), pump(first, HOST_REPLIES)]);
  assert.deepEqual(keysOf(first), ['first-key', 'next-key']);
});

test('the last of several reset() and initialize() calls at once counts', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const calls = [api.reset(), api.initialize('/sec', '/other', NEXT_ACCOUNT), api.reset()];
  await Promise.all([...calls, pump(first, HOST_REPLIES), pump(first, HOST_REPLIES)]);
  assert.equal((api.isReady as () => boolean)(), false);
  assert.equal(first.last().method, 'v3.shutdown');

  state.ipcOn['runanywhere-host-exited']!({ ports: [] });
  const second = connect(state);
  await pump(second, SECOND_HOST);
  assert.deepEqual(second.posts, [], 'the next host does not start by itself');
});

test('reset() leaves a start alone that came after a shutdown in another window', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const reset = api.reset();
  await pump(first, HOST_REPLIES, 'v3.unload');
  const { id } = first.last();
  shutDown(state, 'run-1');
  await reset; // the SDK is shut down
  assert.equal((api.isReady as () => boolean)(), false);

  first.posts.length = 0;
  await Promise.all([api.initialize('/sec', '/other', NEXT_ACCOUNT), pump(first, SECOND_HOST)]);
  first.onmessage!({ data: { id, ok: true } });
  await pump(first, SECOND_HOST);
  assert.equal(first.posts.some((m) => m.method === 'v3.shutdown'), false);
  assert.equal((api.isReady as () => boolean)(), true);
});

test('a start stays undone when more shutdowns follow', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  const failed = assert.rejects(api.initialize('/sec', '/base'), /was shut down meanwhile/);
  await pump(first, HOST_REPLIES, 'v3.hostRun');
  shutDown(state, 'run-1');
  shutDown(state, 'run-2');
  await pump(first, HOST_REPLIES);
  await failed;
});

const CALLS_OF_A_START = [
  'v3.secureGet',
  'v3.modelRegistryRegister',
  'v3.devicePersistentId',
  'v3.hasControlPlane',
  'v3.configureControlPlane',
  'v3.hostRun',
];

for (const call of CALLS_OF_A_START) {
  test(`a start that another window undid during ${call} waits for nothing`, { skip: SKIP }, async () => {
    registerCatalog(ONE_MODEL);
    try {
      const { exposed, state } = freshPreload();
      const first = connect(state);
      const start = exposed.runanywhere.initialize('/sec', '/base', FIRST_ACCOUNT);
      await pump(first, HOST_REPLIES, call);
      const sent = first.posts.length;
      shutDown(state, 'run-1');
      await assert.rejects(start, /was shut down meanwhile/); // without an answer
      await pump(first, HOST_REPLIES);
      assert.equal(first.posts.length, sent, 'and sends nothing');
    } finally {
      clearCatalog();
    }
  });

  test(`a start whose host died in ${call} does not wait for one that another window shut down`, { skip: SKIP }, async () => {
    registerCatalog(ONE_MODEL);
    try {
      const { exposed, state } = freshPreload();
      const first = connect(state);
      const start = exposed.runanywhere.initialize('/sec', '/base', FIRST_ACCOUNT);
      await pump(first, HOST_REPLIES, call);
      assert.equal(first.last().method, call);
      state.ipcOn['runanywhere-host-exited']!({ ports: [] });
      for (let i = 0; i < 9; i++) await tick();
      shutDown(state, 'run-2');
      await assert.rejects(start, /was shut down meanwhile/); // without a port
    } finally {
      clearCatalog();
    }
  });
}

test('reset() is told of its own shutdown, and ends as before', { skip: SKIP }, async () => {
  const { exposed, state } = freshPreload();
  const api = exposed.runanywhere;
  const first = connect(state);
  await Promise.all([api.initialize('/sec', '/base', FIRST_ACCOUNT), pump(first, HOST_REPLIES)]);
  const reset = api.reset();
  await pump(first, HOST_REPLIES, 'v3.shutdown');
  shutDown(state, 'run-1');
  assert.equal((api.isReady as () => boolean)(), true, 'until the host is done');
  await Promise.all([reset, pump(first, HOST_REPLIES)]);
  assert.equal((api.isReady as () => boolean)(), false);
  await Promise.all([api.initialize('/sec', '/other', NEXT_ACCOUNT), pump(first, SECOND_HOST)]);
  assert.deepEqual(keysOf(first).at(-1), 'next-key');
});

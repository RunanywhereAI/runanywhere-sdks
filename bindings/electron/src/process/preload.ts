// preload.ts — runs in the RENDERER's isolated preload context. Receives the
// MessagePort brokered by RunAnywhereMain, speaks the RPC protocol to the utility
// host, and exposes a safe `window.runanywhere` API via contextBridge (no direct
// port access leaks into the page). Runs with sandbox:false (it requires SDK
// modules). What it publishes is the v3 facade built over `RpcBackend`, plus the
// renderer-side DSP helpers and the app's staged catalog.
//
// Every event a stream carries is structured-clone safe by construction (see
// `bridgeStream` in iter.ts and `toProtoError` in api/types.ts): the union arms
// are plain objects, the terminal `failed` arms carry the generated `SDKError`
// message rather than an `SDKException` whose prototype the clone would strip,
// and `DownloadProgressSnapshot`'s derived `fraction`/`percent` are computed at
// emit time rather than declared as accessors. That is what lets a page read
// `e.error.code` and `e.snapshot.percent` the same way main-process code does.
import { contextBridge, ipcRenderer } from 'electron';

import { bindAudioBackend, downsample, pcm16Bytes, rms } from '../audio';
import { createFacade } from '../api/facade';
import type { InitializeOptions } from '../api/facade';
import type { SDKComponent } from '../api/model-abi';
import { Environment } from '../api/types';
import { RpcBackend } from '../api/rpc-backend';
import { StartOrder } from '../api/start-order';
import { catalogEntries } from '../catalog';
import { SDKException, asSDKException } from '../errors';
import type { RpcMessage } from './rpc';

type Pending = {
  resolve: (v: unknown) => void;
  reject: (e: Error) => void;
  onToken?: (t: unknown) => unknown;
};

let port: MessagePort | null = null;
let nextId = 1;
const pending = new Map<number, Pending>();
let ready: Promise<void>;
let markReady: () => void;
let failReady: (error: Error) => void;
let isWaiting = false;
// Close the ready gate until a fresh port (initial connect OR a reconnect after
// a host crash) re-enables send(). A gate that is still closed is kept: calls are
// already waiting on it.
function armReady(): void {
  if (isWaiting) return;
  isWaiting = true;
  ready = new Promise<void>((resolve, reject) => {
    markReady = () => {
      isWaiting = false;
      resolve();
    };
    failReady = (error) => {
      isWaiting = false;
      reject(error);
    };
  });
  // Every call that waits reports the failure; without one it is not an error.
  ready.catch(() => {});
}
armReady();

// Reject every in-flight request — used when the utility host dies, so awaiting
// loadLLM/generate calls settle with a clear error instead of hanging forever.
function rejectAllPending(err: Error): void {
  for (const [, p] of pending) p.reject(err);
  pending.clear();
}

// The options the SDK was initialised with, replayed onto a REPLACEMENT host.
// The native addon's initialised state is per-process, so a re-forked host starts
// uninitialised: without this, one host crash leaves the app alive but every
// feature failing "not initialized" until the user restarts it.
let initOptions: InitializeOptions | null = null;
/** The starts and shutdowns the page asks for. */
const order = new StartOrder();
/** Where a replacement host stands that has to be started; null when none is due. */
let restore: 'waiting' | 'running' | 'failed' | null = null;
/** Counts the hosts that died. A host can get a second port, so the port does not identify it. */
let deadHosts = 0;

ipcRenderer.on('runanywhere-port', (event) => {
  port = event.ports[0];
  port.onmessage = (ev: MessageEvent) => {
    const m = ev.data as RpcMessage;
    const p = pending.get(m.id);
    if (!p) return;
    if ('token' in m) {
      p.onToken?.(m.token);
      return;
    }
    // A duplex call: the host is parked inside native code until this answers,
    // so both outcomes have to post something back.
    if ('call' in m) {
      const { seq, event } = m.call;
      Promise.resolve(p.onToken?.(event))
        .then((result) => port?.postMessage({ id: m.id, seq, ok: true, result }))
        .catch((e: unknown) =>
          port?.postMessage({
            id: m.id,
            seq,
            ok: false,
            error: e instanceof Error ? e.message : String(e),
          })
        );
      return;
    }
    pending.delete(m.id);
    if ('done' in m) p.resolve((m as { result?: unknown }).result);
    else if (m.ok) p.resolve(m.result);
    else p.reject(asSDKException(m.error));
  };
  port.onmessageerror = () => { /* ignore an undeserializable message rather than wedge the port */ };
  port.start();
  if (restore === 'waiting' && initOptions) restoreHost(initOptions);
  // A second port to a host that is still being restored opens nothing: the
  // restore goes on over it.
  if (restore !== 'running') markReady();
});

// The main process reports when the utility host exits (crash or kill). Fail all
// outstanding calls and re-arm the gate so a subsequent connect() recovers.
ipcRenderer.on('runanywhere-host-exited', (_e, code?: number) => {
  port = null;
  deadHosts += 1;
  restore = initOptions ? 'waiting' : null;
  armReady();
  rejectAllPending(
    SDKException.unknown(
      `inference host exited unexpectedly (code ${code ?? 'unknown'}) — retrying`
    )
  );
});

// A window shut the SDK down for all of them, so this one must not start it again by itself:
// the app does, with the options it wants then.
ipcRenderer.on('runanywhere-host-shut-down', (_e, run: string) => {
  if (!forgetStart(restore ? undefined : run)) return;
  initOptions = null;
  if (restore) cancelRestore();
});

/** Fail the calls that wait for a replacement host, and leave that one as it is. */
function cancelRestore(): void {
  restore = null;
  failReady(SDKException.invalidState('another window shut the SDK down: call initialize() again'));
  armReady();
  if (port) markReady();
}

/** Let calls through to a host that did not start. */
function openGate(): void {
  armReady();
  markReady();
}

/** Post one request on the current port, whether or not the gate is open. `run` is the one it
 * belongs to, when a start of this window knows it. */
function post(
  run: string | undefined,
  method: string,
  args: unknown[],
  onToken?: (t: unknown) => unknown
): Promise<unknown> {
  return new Promise((resolve, reject) => {
    if (!port) {
      reject(SDKException.unknown('inference host is not connected'));
      return;
    }
    const id = nextId++;
    pending.set(id, { resolve, reject, onToken });
    port.postMessage({ id, method, args, ...(run !== undefined && { run }) });
  });
}

function send(method: string, args: unknown[], onToken?: (t: unknown) => unknown): Promise<unknown> {
  // Read after the wait, because a replacement host has a run of its own. `v3` knows nothing of
  // one that did not start.
  return ready.then(() => post(restore ? undefined : started().begun?.run, method, args, onToken));
}

/**
 * Bring a replacement host to where the last one was: native start, stored
 * Hugging Face token, catalog, sign-in and telemetry. `v3` is already
 * initialized and waits for the gate, so a facade of its own does the work,
 * straight on the port.
 *
 * The gate opens only after that, so calls queued behind `ready` do not race the
 * start. When it fails they fail with its error, and `initialize()` tries again.
 */
function restoreHost(options: InitializeOptions): void {
  const deadBefore = deadHosts;
  // A host that died meanwhile left the gate to its own replacement, and a shutdown opened it.
  const isOver = () => deadHosts !== deadBefore || restore !== 'running';
  restore = 'running';
  armReady();
  // What is left of a start that is over must not reach the next one.
  const postForRestore: typeof send = (...request) =>
    isOver()
      ? Promise.reject(SDKException.invalidState('this start is over'))
      : post(replacement.started().begun?.run, ...request);
  const replacement = createFacade(new RpcBackend(postForRestore), { restoring: true });
  // Creating a facade points the audio helpers at its backend.
  bindAudioBackend(backend);
  replacement.api.initialize(options).then(
    () => {
      if (isOver()) return;
      restore = null;
      continueFrom(replacement.started());
      markReady();
    },
    (error: Error) => {
      if (isOver()) return;
      restore = 'failed';
      failReady(error);
    }
  );
}

/** Control-plane credentials for {@link initialize}. */
type ControlPlaneOptions = { apiKey?: string; baseUrl?: string; environment?: string };

/** The page passes a plain string. Left out, the facade picks the default. */
function preloadEnvironment(name: string | undefined): Environment | undefined {
  if (!name) return undefined;
  return name === 'production' ? Environment.PRODUCTION : Environment.DEVELOPMENT;
}

// The v3 surface, built over the same utility host the verbs below talk to.
// `RpcBackend` forwards each call as `v3.<op>`, so the renderer gets the exact
// namespaces the main process has without a second implementation. Everything
// it returns is contextBridge-safe (see iter.ts's bridgeStream).
const backend = new RpcBackend(send);
const { api: v3, started, continueFrom, forgetStart } = createFacade(backend);

async function start(options: InitializeOptions): Promise<void> {
  // `v3` counts as started, so it would not start a replacement host.
  if (restore === 'failed' && initOptions) restoreHost(initOptions);
  if (restore) return ready;
  // Remembered so a re-forked host is initialised automatically (see above).
  // Only the call that starts the SDK counts: another one changes nothing, also
  // while the first is still running.
  initOptions ??= options;
  try {
    await v3.initialize(options);
  } catch (error) {
    if (initOptions === options) {
      initOptions = null;
      // The next call starts the host itself, so nothing is due any more.
      if (restore === 'failed') openGate();
      restore = null;
    }
    throw error;
  }
}

async function shutDown(): Promise<void> {
  if (restore) await ready.catch(() => {});
  // A host that did not start is still there, so it can be shut down.
  if (restore === 'failed') openGate();
  try {
    await v3.reset();
  } finally {
    // Also when the shutdown failed: the next host must not start by itself then.
    if (!v3.isReady) {
      initOptions = null;
      restore = null;
    }
  }
}

contextBridge.exposeInMainWorld('runanywhere', {
  ready: (): Promise<void> => ready,

  // ---- v3 namespaces ----
  // The same fourteen the main process gets, from the same `createFacade`,
  // so page code and Node code are written once against one shape.
  llm: v3.llm,
  vlm: v3.vlm,
  stt: v3.stt,
  tts: v3.tts,
  vad: v3.vad,
  embeddings: v3.embeddings,
  rerank: v3.rerank,
  images: v3.images,
  diarization: v3.diarization,
  segmentation: v3.segmentation,
  voice: v3.voice,
  rag: v3.rag,
  models: v3.models,
  lora: v3.lora,
  storage: v3.storage,
  // A Diagnostics pane is a renderer surface, so the level knob and the record
  // stream have to reach the page. `logging.records()` is a `bridgeStream` and
  // every `LogEntry` is a plain generated message, so both cross intact.
  logging: v3.logging,
  // Electron platform extras.
  secure: v3.secure,
  // `v3` does not know of a start that waits here, which would undo the sign-out.
  auth: { ...v3.auth, clear: () => order.afterStart(v3.auth.clear) },
  telemetry: v3.telemetry,
  // Input constructors: a renderer cannot `require` the package, so carrying
  // these is what lets page code build the same AudioInput / ImageInput /
  // RagDocument values main-process code builds.
  audio: v3.audio,
  image: v3.image,
  ragDocument: v3.ragDocument,

  capabilities: () => v3.capabilities(),
  reset: (): Promise<void> => order.end(shutDown),

  // ---- core members, every one a FUNCTION ----
  // `isReady`, `deviceId`, `environment`, and `events` are GETTERS on the
  // facade, and `contextBridge.exposeInMainWorld` clones what it publishes — so
  // a getter would be read exactly ONCE, at expose time, which is before
  // `initialize()` has anything to report. A page reading a cloned
  // `runanywhere.isReady` property would see `false` forever and a cloned
  // `deviceId` would stay `''`. That is why `version` has always been a function
  // here, and why every member below is one: each call re-reads the facade.
  // Functions themselves cross the bridge as proxies, so this works.
  version: () => send('version', []),
  // `v3` counts as started also while its host is gone.
  isReady: () => v3.isReady && restore === null,
  deviceId: () => v3.deviceId,
  environment: () => v3.environment,
  /**
   * The token a settings pane collects for gated HuggingFace repos. It travels
   * to the utility host, which puts it in the platform secure store (DPAPI on
   * Win32, an owner-only 0600 file elsewhere) and hands it to commons; the page
   * never gets it back, and nothing here writes it to `localStorage`.
   */
  setHfToken: (token: string | null) => v3.setHfToken(token),
  /**
   * Per-component lifecycle state straight from commons. Both the snapshot and
   * its nested `SDKError` are plain proto messages, so the clone survives.
   */
  componentLifecycleSnapshot: (component: SDKComponent) =>
    v3.componentLifecycleSnapshot(component),
  /**
   * A fresh SdkEvent stream per call, from the SAME facade instance the page's
   * own `models.load()` / `initialize()` calls run on — so `ready`,
   * `modelLoaded`, `modelUnloaded`, `memoryPressure`, and `authFailed` all land
   * here. Every arm is a plain object, so the clone survives intact.
   *
   * Structured clone drops symbol keys, so `for await` does not work in a page;
   * drive it by hand. `return()` is the unsubscribe — it removes this subscriber
   * from the hub and ends a `next()` the reader is already parked on, so the two
   * can live in different places (a loop on mount, a cancel on unmount):
   *
   *     const events = window.runanywhere.events();
   *     (async () => {
   *       for (;;) { const { value, done } = await events.next(); if (done) break; render(value); }
   *     })();
   *     onUnmount(() => events.return());
   */
  events: () => v3.events,
  initialize: (secureDir?: string, baseDir?: string, controlPlane?: ControlPlaneOptions) => {
    const options: InitializeOptions = {
      secureDir,
      baseDir,
      apiKey: controlPlane?.apiKey,
      baseUrl: controlPlane?.baseUrl,
      environment: preloadEnvironment(controlPlane?.environment),
    };
    return order.start(() => start(options));
  },

  // ---- audio helpers (commons DSP via utility-host RPC) ----
  // Rate conversion + PCM16 packing for the mic -> STT path. Commons owns the
  // math; these forward typed arrays over the same MessagePort as v3.* — never
  // by loading runanywhere_native.node in the preload/renderer.
  downsample: (samples: Float32Array, inRate: number, outRate: number) =>
    downsample(samples, inRate, outRate),
  pcm16Bytes: (samples: Float32Array) => pcm16Bytes(samples),
  rms: (samples: Float32Array) => rms(samples),

  // The app's own staged table, read back for the display metadata commons has
  // no field for: a friendly label, a licence link, a parameter count, and the
  // "heavy" warning. Everything about a model's STATE — downloaded, size on
  // disk, resident — comes from `models` above.
  catalog: () => catalogEntries(),
});

// Test-only hook (kept off the SDK surface) so the example app can signal the
// main process when the headless run finishes.
contextBridge.exposeInMainWorld('runanywhereTest', {
  done: (ok: boolean) => ipcRenderer.send('runanywhere-test-done', ok),
  log: (line: string) => ipcRenderer.send('runanywhere-test-log', line),
});

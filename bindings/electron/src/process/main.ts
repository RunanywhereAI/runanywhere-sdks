// main.ts — runs in the Electron MAIN process. Forks the utilityProcess that
// hosts the native addon and brokers a direct renderer<->utility MessagePort via
// MessageChannelMain, so heavy inference never touches the main or renderer
// process. When the utility exits (crash or kill) it sends 'runanywhere-host-exited'
// to every connected renderer (whose preload then fails all in-flight calls) and
// lazily re-forks on the next connect() — call connect() again to recover.
//
// Backend plugins are declared in main only: LlamaCPP/ONNX/Sherpa.register()
// record paths, and ensureChild copies them into RUNANYWHERE_PLUGIN_PATHS at
// fork time. There is no renderer/RPC registration path (security).
import * as path from 'path';

import { MessageChannelMain, utilityProcess } from 'electron';
import type { UtilityProcess, WebContents } from 'electron';

import {
  RUNANYWHERE_PLUGIN_PATHS_ENV,
  backendPluginPathsEnvValue,
} from '../backend/plugin-registry';
import { SIGNED_OUT_ENV, isShutdownReport, isSignOutReport } from './rpc';
import type { ReportReceipt } from './rpc';

export interface RunAnywhereMainOptions {
  /** Path to the compiled utility host (defaults to ./host.js beside this file). */
  hostPath?: string;
  /** Value for RUNANYWHERE_NATIVE_PATH inside the utility (locates the .node). */
  nativePath?: string;
  /**
   * A CommonJS module exporting `{ CATALOG }`, required by the utility host at
   * startup and staged with `registerCatalog`. Catalog registration is per
   * process and the host is the one that resolves and downloads models, so
   * without this the host cannot turn a catalog id into files.
   */
  catalogPath?: string;
  /**
   * Absolute paths to loadable backend plugins (`librunanywhere_*.{dylib,so,dll}`).
   * When omitted, uses paths recorded by `*.register()` / `RUNANYWHERE_PLUGIN_PATHS`.
   * Forwarded to the utility as `RUNANYWHERE_PLUGIN_PATHS` only — never via RPC.
   */
  pluginPaths?: readonly string[];
  /** Called when the utility exits (crash or intentional). */
  onExit?: (code: number) => void;
}

export class RunAnywhereMain {
  private child: UtilityProcess | undefined;
  /** The host that was forked last, also when it is gone. */
  private newest: UtilityProcess | undefined;
  private readonly connected = new Set<WebContents>();
  /** Whether the app signed out, as the last host reported it. The next one starts with it. */
  private signedOut = false;
  private readonly hostPath: string;
  private readonly nativePath?: string;
  private readonly catalogPath?: string;
  private readonly pluginPaths?: readonly string[];
  private readonly onExit?: (code: number) => void;

  constructor(opts: RunAnywhereMainOptions = {}) {
    this.hostPath = opts.hostPath ?? path.join(__dirname, 'host.js');
    this.nativePath = opts.nativePath;
    this.catalogPath = opts.catalogPath;
    this.pluginPaths = opts.pluginPaths;
    this.onExit = opts.onExit;
  }

  /** Fork the utility if needed and wire `webContents` to it over a fresh port. */
  connect(webContents: WebContents, channel = 'runanywhere-port'): void {
    const child = this.ensureChild();
    const { port1, port2 } = new MessageChannelMain();
    child.postMessage({ type: 'connect' }, [port1]);
    webContents.postMessage(channel, null, [port2]);
    // Remember so we can notify this renderer if the host later dies. Register the
    // 'destroyed' cleanup only ONCE per webContents — connect() is called on every
    // renderer reload, and adding a listener each time leaks them.
    if (!this.connected.has(webContents)) {
      this.connected.add(webContents);
      webContents.once('destroyed', () => this.connected.delete(webContents));
    }
  }

  /** Kill the utility (e.g. to exercise crash recovery); it re-forks on connect(). */
  kill(): void {
    const child = this.child;
    if (!child) return;
    child.kill();
    this.retire(child);
  }

  /**
   * Forget a host and tell every connected renderer, so its preload rejects the
   * calls in flight instead of waiting for a reply that never comes. A killed host
   * exits later, when a replacement can be there already: each is reported once.
   */
  private retire(child: UtilityProcess, code?: number): void {
    if (this.child !== child) return;
    this.child = undefined; // the next connect() forks a new one
    this.tellRenderers('runanywhere-host-exited', code);
  }

  private tellRenderers(channel: string, value: unknown): void {
    for (const wc of this.connected) {
      if (!wc.isDestroyed()) wc.send(channel, value);
    }
  }

  private ensureChild(): UtilityProcess {
    if (this.child) return this.child;
    const env: Record<string, string | undefined> = { ...process.env };
    if (this.nativePath) env.RUNANYWHERE_NATIVE_PATH = this.nativePath;
    if (this.catalogPath) env.RUNANYWHERE_CATALOG_PATH = this.catalogPath;
    const pluginPaths =
      this.pluginPaths && this.pluginPaths.length > 0
        ? this.pluginPaths.join(path.delimiter)
        : backendPluginPathsEnvValue();
    if (pluginPaths) env[RUNANYWHERE_PLUGIN_PATHS_ENV] = pluginPaths;
    if (this.signedOut) env[SIGNED_OUT_ENV] = '1';
    else delete env[SIGNED_OUT_ENV]; // the app's own environment can have it
    const child = utilityProcess.fork(this.hostPath, [], { env, stdio: 'inherit' });
    child.on('message', (message: unknown) => {
      // A host that was replaced can report late, and the next one knows better.
      if (this.newest !== child) return;
      if (isSignOutReport(message)) this.signedOut = message.signedOut;
      else if (isShutdownReport(message)) {
        this.tellRenderers('runanywhere-host-shut-down', message.endedRun);
      } else return;
      const receipt: ReportReceipt = { reportHandled: true };
      child.postMessage(receipt);
    });
    child.on('exit', (code) => {
      this.retire(child, code);
      this.onExit?.(code);
    });
    this.child = child;
    this.newest = child;
    return child;
  }
}

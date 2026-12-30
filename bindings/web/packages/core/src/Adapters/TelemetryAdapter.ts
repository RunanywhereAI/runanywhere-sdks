/*
 * Copyright 2026 RunAnywhere SDK
 * SPDX-License-Identifier: Apache-2.0
 *
 * Connects one WASM module to telemetry. It creates a commons telemetry manager, installs it as the SDK event sink, hands every
 * queued batch to a `TelemetryDelivery` and reports the outcome through
 * rac_telemetry_manager_http_complete_batch.
 *
 * Each module carries its own copy of commons, so each one that produces events
 * needs its own adapter: the core module and every backend worker.
 */

import { SDKLogger } from '../Foundation/SDKLogger.js';

const logger = new SDKLogger('TelemetryAdapter');

// rac_environment_t (rac_environment.h): DEVELOPMENT=0, PRODUCTION=2.
const RAC_ENV_DEVELOPMENT = 0;
const RAC_ENV_PRODUCTION = 2;

// Commons has no flush timer of its own. Finished operations flush at once;
// this picks up everything else, including batches waiting for a retry.
const FLUSH_INTERVAL_MS = 8_000;

/** Minimal view of the emscripten module surface this adapter needs. */
export interface TelemetryModule {
  _malloc(size: number): number;
  _free(ptr: number): void;
  UTF8ToString(ptr: number, maxRead?: number): string;
  lengthBytesUTF8(value: string): number;
  stringToUTF8(value: string, ptr: number, maxBytes: number): void;
  addFunction(fn: (...args: number[]) => void, signature: string): number;
  removeFunction(ptr: number): void;
  _rac_state_initialize(env: number, apiKeyPtr: number, baseURLPtr: number, deviceIdPtr: number): number;
  _rac_telemetry_manager_create(
    env: number,
    deviceIdPtr: number,
    platformPtr: number,
    sdkVersionPtr: number,
  ): number;
  _rac_telemetry_manager_set_http_callback(managerPtr: number, callbackPtr: number, userData: number): void;
  _rac_telemetry_current_batch_id(): number;
  _rac_telemetry_manager_http_complete_batch(
    managerPtr: number,
    batchId: number,
    success: number,
    errorPtr: number,
  ): void;
  _rac_telemetry_manager_flush(managerPtr: number): number;
  _rac_telemetry_manager_destroy(managerPtr: number): void;
  _rac_events_set_telemetry_sink(managerPtr: number): void;
}

const REQUIRED_EXPORTS: ReadonlyArray<keyof TelemetryModule> = [
  '_rac_state_initialize',
  '_rac_telemetry_manager_create',
  '_rac_telemetry_manager_set_http_callback',
  '_rac_telemetry_current_batch_id',
  '_rac_telemetry_manager_http_complete_batch',
  '_rac_telemetry_manager_flush',
  '_rac_telemetry_manager_destroy',
  '_rac_events_set_telemetry_sink',
];

/** Who the events belong to. Plain data, so it can be posted to a worker. */
export interface TelemetryIdentity {
  /** Persistent device UUID. The backend rejects a batch without one. */
  deviceId: string;
  sdkVersion: string;
}

/** One POST as the core prepared it. */
export interface TelemetryBatch {
  endpoint: string;
  body: string;
}

/** Resolves once the backend accepted the batch, rejects otherwise. */
export type TelemetryDelivery = (batch: TelemetryBatch) => Promise<void>;

export class TelemetryAdapter {
  private managerPtr = 0;
  private callbackPtr = 0;
  private flushTimer: ReturnType<typeof setInterval> | null = null;

  private constructor(
    private readonly module: TelemetryModule,
    private readonly deliver: TelemetryDelivery,
  ) {}

  /**
   * Create the telemetry manager and register it as the module's event sink.
   * Returns null (leaving telemetry off) if the module lacks the exports or the
   * manager cannot be created — telemetry is best-effort and must never block
   * initialization.
   *
   * `waitForSignIn` makes commons keep events until this module holds an access
   * token.
   */
  static install(
    module: TelemetryModule,
    identity: TelemetryIdentity,
    waitForSignIn: boolean,
    deliver: TelemetryDelivery,
  ): TelemetryAdapter | null {
    for (const name of REQUIRED_EXPORTS) {
      if (typeof module[name] !== 'function') {
        logger.warning(`Telemetry disabled: module missing ${String(name)}.`);
        return null;
      }
    }

    const adapter = new TelemetryAdapter(module, deliver);
    const env = waitForSignIn ? RAC_ENV_PRODUCTION : RAC_ENV_DEVELOPMENT;
    const deviceIdPtr = adapter.allocString(identity.deviceId);
    const platformPtr = adapter.allocString('web');
    const sdkVersionPtr = adapter.allocString(identity.sdkVersion);
    try {
      adapter.managerPtr = module._rac_telemetry_manager_create(env, deviceIdPtr, platformPtr, sdkVersionPtr);
    } finally {
      module._free(deviceIdPtr);
      module._free(platformPtr);
      module._free(sdkVersionPtr);
    }
    if (!adapter.managerPtr) {
      logger.warning('Telemetry disabled: rac_telemetry_manager_create returned null.');
      return null;
    }

    // Signature: void (i32 userData, i32 endpoint, i32 jsonBody, i32 jsonLen, i32 requiresAuth).
    // The last one goes unused: a worker's core does not know the account, the main thread does.
    adapter.callbackPtr = module.addFunction(
      (
        _userData: number,
        endpointPtr: number,
        jsonBodyPtr: number,
        jsonLength: number,
      ) => adapter.onBatch(endpointPtr, jsonBodyPtr, jsonLength),
      'viiiii',
    );
    module._rac_telemetry_manager_set_http_callback(adapter.managerPtr, adapter.callbackPtr, 0);
    module._rac_events_set_telemetry_sink(adapter.managerPtr);
    adapter.flushTimer = setInterval(() => adapter.flushSafely(), FLUSH_INTERVAL_MS);
    logger.info('Telemetry event delivery installed.');
    return adapter;
  }

  /**
   * The same for the module of a backend worker, which hands every event over at
   * once. Only the main thread starts the SDK and knows the account. Commons
   * sends nothing before a start, so the worker's gets one without an account.
   */
  static installInWorker(
    module: TelemetryModule,
    identity: TelemetryIdentity,
    deliver: TelemetryDelivery,
  ): TelemetryAdapter | null {
    const adapter = TelemetryAdapter.install(module, identity, false, deliver);
    if (adapter) {
      const deviceIdPtr = adapter.allocString(identity.deviceId);
      module._rac_state_initialize(RAC_ENV_DEVELOPMENT, 0, 0, deviceIdPtr);
      module._free(deviceIdPtr);
    }
    return adapter;
  }

  private onBatch(endpointPtr: number, jsonBodyPtr: number, jsonLength: number): void {
    // Posts run side by side and can finish in any order.
    const batchId = this.module._rac_telemetry_current_batch_id();
    if (!endpointPtr || !jsonBodyPtr) {
      this.complete(batchId, 'telemetry request had no payload');
      return;
    }
    this.deliver({
      endpoint: this.module.UTF8ToString(endpointPtr),
      body: this.module.UTF8ToString(jsonBodyPtr, jsonLength > 0 ? jsonLength : undefined),
    }).then(
      () => this.complete(batchId, null),
      (error: unknown) => this.complete(batchId, error instanceof Error ? error.message : String(error)),
    );
  }

  /** A batch that settles after `uninstall` has no manager left to report to. */
  private complete(batchId: number, error: string | null): void {
    if (!this.managerPtr) return;
    const errorPtr = error ? this.allocString(error) : 0;
    try {
      this.module._rac_telemetry_manager_http_complete_batch(
        this.managerPtr,
        batchId,
        error === null ? 1 : 0,
        errorPtr,
      );
    } finally {
      if (errorPtr) this.module._free(errorPtr);
    }
  }

  private flushSafely(): void {
    try {
      this.module._rac_telemetry_manager_flush(this.managerPtr);
    } catch {
      // Best-effort: a failed flush must not break the interval or the app.
    }
  }

  /** Hand over queued events, detach the sink, and free native + table resources. */
  uninstall(): void {
    if (!this.managerPtr) return;
    if (this.flushTimer !== null) {
      clearInterval(this.flushTimer);
      this.flushTimer = null;
    }
    const managerPtr = this.managerPtr;
    try {
      this.module._rac_telemetry_manager_flush(managerPtr);
      this.module._rac_events_set_telemetry_sink(0);
    } catch {
      logger.warning('Telemetry flush during teardown did not complete.');
    }
    this.managerPtr = 0;
    this.module._rac_telemetry_manager_destroy(managerPtr);
    this.module.removeFunction(this.callbackPtr);
    this.callbackPtr = 0;
  }

  private allocString(value: string): number {
    const size = this.module.lengthBytesUTF8(value) + 1;
    const ptr = this.module._malloc(size);
    this.module.stringToUTF8(value, ptr, size);
    return ptr;
  }
}

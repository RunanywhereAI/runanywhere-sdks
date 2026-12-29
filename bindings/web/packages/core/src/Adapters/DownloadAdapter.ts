import {
  DownloadCancelRequest,
  DownloadCancelResult,
  DownloadPlanRequest,
  DownloadPlanResult,
  DownloadProgress,
  DownloadStartRequest,
  DownloadStartResult,
  DownloadSubscribeRequest,
  type DownloadCancelRequest as ProtoDownloadCancelRequest,
  type DownloadCancelResult as ProtoDownloadCancelResult,
  type DownloadPlanRequest as ProtoDownloadPlanRequest,
  type DownloadPlanResult as ProtoDownloadPlanResult,
  type DownloadProgress as ProtoDownloadProgress,
  type DownloadStartRequest as ProtoDownloadStartRequest,
  type DownloadStartResult as ProtoDownloadStartResult,
  type DownloadSubscribeRequest as ProtoDownloadSubscribeRequest,
} from '@runanywhere/proto-ts/download_service';
import { SDKLogger } from '../Foundation/SDKLogger.js';
import { callEmscriptenAsyncNumber } from '../runtime/EmscriptenAsync.js';
import { ProtoWasmBridge, type ProtoWasmModule } from '../runtime/ProtoWasm.js';

const logger = new SDKLogger('DownloadAdapter');

export interface DownloadModule extends ProtoWasmModule {
  addFunction?(fn: (...args: number[]) => number | bigint | void, signature: string): number;
  removeFunction?(ptr: number): void;
  _rac_download_set_progress_proto_callback?(
    callbackPtr: number,
    userData: number,
  ): number;
  _rac_download_plan_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_start_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_cancel_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
  _rac_download_progress_poll_proto?(
    requestBytes: number,
    requestSize: number,
    outResult: number,
  ): number;
}

export type ProtoDownloadProgressHandler = (progress: ProtoDownloadProgress) => void;

let defaultModule: DownloadModule | null = null;
const progressCallbackPtrs = new WeakMap<DownloadModule, number>();
const activeCallbackDepths = new WeakMap<DownloadModule, number>();

function isInProgressCallback(mod: DownloadModule): boolean {
  return (activeCallbackDepths.get(mod) ?? 0) > 0;
}

export class DownloadAdapter {
  static setDefaultModule(module: DownloadModule): void {
    defaultModule = module;
  }

  static clearDefaultModule(): void {
    const mod = defaultModule;
    defaultModule = null;
    if (!mod) return;
    const callbackPtr = progressCallbackPtrs.get(mod);
    if (!callbackPtr) return;
    if (isInProgressCallback(mod)) {
      logger.warning(
        'clearDefaultModule: cannot clear progress handler from inside the progress callback; keeping progress callback registration',
      );
      return;
    }
    if (!mod._rac_download_set_progress_proto_callback) {
      logger.warning(
        'clearDefaultModule: module missing _rac_download_set_progress_proto_callback; keeping progress callback registration',
      );
      return;
    }
    const rc = mod._rac_download_set_progress_proto_callback(0, 0);
    if (rc !== 0) {
      logger.warning(
        `clearDefaultModule: rac_download_set_progress_proto_callback(0) returned rc=${rc}; keeping progress callback registration`,
      );
      return;
    }
    mod.removeFunction?.(callbackPtr);
    progressCallbackPtrs.delete(mod);
  }

  static tryDefault(): DownloadAdapter | null {
    return defaultModule ? new DownloadAdapter(defaultModule) : null;
  }

  constructor(private readonly module: DownloadModule) {}

  supportsProtoDownloads(): boolean {
    return this.missingExports().length === 0;
  }

  /**
   * Plan a download. Asynchronous because the native planner reaches the
   * network.
   *
   * `build_download_plan` runs a HEAD size probe (`rac_http_request_send`) to
   * confirm the catalog's byte count before any bytes are fetched. On WASM that
   * probe is served by the browser's fetch, so the export can suspend through
   * Asyncify. Called as a plain synchronous export, the suspension unwinds the
   * stack and returns immediately with the out-buffer still zero-initialised —
   * which decodes to an all-default plan (no model id, zero files) that reads
   * as "no files were resolved", and then corrupts the heap when the rewind
   * writes into the buffer the caller has already freed. Every bare `.gguf` in
   * the web catalog failed this way. `ccall({ async: true })` is the contract
   * for a suspending export, exactly as HTTPAdapter documents.
   */
  async plan(request: ProtoDownloadPlanRequest): Promise<ProtoDownloadPlanResult | null> {
    if (!this.ensureExports('plan', ['_rac_download_plan_proto'])) return null;
    return this.bridge().withEncodedRequestAsync(
      request,
      DownloadPlanRequest,
      DownloadPlanResult,
      (requestPtr, requestSize, outResult) => callEmscriptenAsyncNumber(
        this.module,
        'rac_download_plan_proto',
        ['number', 'number', 'number'],
        [requestPtr, requestSize, outResult],
        () => this.module._rac_download_plan_proto!(requestPtr, requestSize, outResult),
      ),
      'rac_download_plan_proto',
    );
  }

  start(request: ProtoDownloadStartRequest): ProtoDownloadStartResult | null {
    if (!this.ensureExports('start', ['_rac_download_start_proto'])) return null;
    return this.bridge().withEncodedRequest(
      request,
      DownloadStartRequest,
      DownloadStartResult,
      (requestPtr, requestSize, outResult) => (
        this.module._rac_download_start_proto!(requestPtr, requestSize, outResult)
      ),
      'rac_download_start_proto',
    );
  }

  cancel(request: ProtoDownloadCancelRequest): ProtoDownloadCancelResult | null {
    if (!this.ensureExports('cancel', ['_rac_download_cancel_proto'])) return null;
    return this.bridge().withEncodedRequest(
      request,
      DownloadCancelRequest,
      DownloadCancelResult,
      (requestPtr, requestSize, outResult) => (
        this.module._rac_download_cancel_proto!(requestPtr, requestSize, outResult)
      ),
      'rac_download_cancel_proto',
    );
  }

  poll(request: ProtoDownloadSubscribeRequest): ProtoDownloadProgress | null {
    if (!this.ensureExports('poll', ['_rac_download_progress_poll_proto'])) return null;
    return this.bridge().withEncodedRequest(
      request,
      DownloadSubscribeRequest,
      DownloadProgress,
      (requestPtr, requestSize, outResult) => (
        this.module._rac_download_progress_poll_proto!(requestPtr, requestSize, outResult)
      ),
      'rac_download_progress_poll_proto',
    );
  }

  setProgressHandler(handler: ProtoDownloadProgressHandler | null): boolean {
    const mod = this.module;
    if (!this.ensureExports('setProgressHandler', ['_rac_download_set_progress_proto_callback'])) {
      return false;
    }
    if (!mod.addFunction || !mod.removeFunction || !mod.HEAPU8) {
      logger.warning('setProgressHandler: module missing addFunction/removeFunction/HEAPU8');
      return false;
    }

    // Refuse reentrant changes before calling into WASM: native dispatch holds
    // the non-recursive progress_sink mutex, so re-entering the native setter
    // either deadlocks (pthreads) or returns RAC_ERROR_INVALID_STATE (#1676).
    if (isInProgressCallback(mod)) {
      logger.warning(
        'setProgressHandler: cannot change progress handler from inside the progress callback',
      );
      return false;
    }

    const previousPtr = progressCallbackPtrs.get(mod) ?? 0;

    if (!handler) {
      if (!previousPtr) return true;
      const rc = mod._rac_download_set_progress_proto_callback!(0, 0);
      if (rc !== 0) {
        logger.warning(
          `setProgressHandler: rac_download_set_progress_proto_callback(0) returned rc=${rc}`,
        );
        return false;
      }
      mod.removeFunction(previousPtr);
      progressCallbackPtrs.delete(mod);
      return true;
    }

    const callbackPtr = mod.addFunction((bytesPtr: number, size: number) => {
      if (!bytesPtr || size <= 0) return;
      const depth = activeCallbackDepths.get(mod) ?? 0;
      activeCallbackDepths.set(mod, depth + 1);
      try {
        const bytes = mod.HEAPU8!.slice(bytesPtr, bytesPtr + size);
        const result: unknown = handler(DownloadProgress.decode(bytes));
        if (result != null && typeof (result as { then?: unknown }).then === 'function') {
          void Promise.resolve(result).catch(() => {
            logger.warning('DownloadProgress callback failed');
          });
        }
      } catch {
        // Never unwind a decoder or consumer exception through the Emscripten
        // callback frame: Commons must always regain control and release its
        // in-flight dispatch guard. Keep diagnostics free of payload/error data.
        logger.warning('DownloadProgress callback failed');
      } finally {
        if (depth === 0) {
          activeCallbackDepths.delete(mod);
        } else {
          activeCallbackDepths.set(mod, depth);
        }
      }
    }, 'viii');
    if (!callbackPtr) {
      logger.warning('setProgressHandler: addFunction returned null callback pointer');
      return false;
    }

    const rc = mod._rac_download_set_progress_proto_callback!(callbackPtr, 0);
    if (rc !== 0) {
      mod.removeFunction(callbackPtr);
      logger.warning(`rac_download_set_progress_proto_callback returned rc=${rc}`);
      return false;
    }
    if (previousPtr) {
      mod.removeFunction(previousPtr);
    }
    progressCallbackPtrs.set(mod, callbackPtr);
    return true;
  }

  private bridge(): ProtoWasmBridge {
    return new ProtoWasmBridge(this.module, logger);
  }

  private missingExports(): string[] {
    const bridge = this.bridge();
    const required: Array<keyof DownloadModule> = [
      '_rac_download_set_progress_proto_callback',
      '_rac_download_plan_proto',
      '_rac_download_start_proto',
      '_rac_download_cancel_proto',
      '_rac_download_progress_poll_proto',
    ];
    return [
      ...bridge.missingProtoBufferExports(),
      ...required.filter((key) => !this.module[key]).map(String),
    ];
  }

  private ensureExports(operation: string, required: Array<keyof DownloadModule>): boolean {
    const bridgeMissing = this.bridge().missingProtoBufferExports();
    const missing = [
      ...bridgeMissing,
      ...required.filter((key) => !this.module[key]).map(String),
    ];
    if (missing.length > 0) {
      logger.warning(`${operation}: module missing download proto exports: ${missing.join(', ')}`);
      return false;
    }
    return true;
  }
}

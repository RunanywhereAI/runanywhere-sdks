import { DownloadProgress, DownloadState } from '@runanywhere/proto-ts/download_service';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  DownloadAdapter,
  type DownloadModule,
  type ProtoDownloadProgressHandler,
} from '../../../src/Adapters/DownloadAdapter.js';
import { LogLevel, SDKLogger } from '../../../src/Foundation/SDKLogger.js';

const RAC_ERROR_INVALID_STATE = -104;

interface FakeDownloadModuleHarness {
  module: DownloadModule;
  liveFunctions: Map<number, (...args: number[]) => number | bigint | void>;
  removedPtrs: number[];
  setterCalls: number[];
  activeCallbackPtr: () => number;
  dispatch: (bytes: Uint8Array) => void;
  setRejectSetter: (rc: number) => void;
}

function makeFakeDownloadModule(): FakeDownloadModuleHarness {
  const heap = new Uint8Array(512);
  const liveFunctions = new Map<number, (...args: number[]) => number | bigint | void>();
  const removedPtrs: number[] = [];
  const setterCalls: number[] = [];
  let nextPtr = 1;
  let activePtr = 0;
  let inCallback = false;
  let forcedRejectRc = 0;

  const module: DownloadModule = {
    HEAPU8: heap,
    _malloc: () => 16,
    _free: () => undefined,
    _rac_proto_buffer_init: () => undefined,
    _rac_proto_buffer_free: () => undefined,
    _rac_wasm_sizeof_proto_buffer: () => 16,
    _rac_wasm_offsetof_proto_buffer_data: () => 0,
    _rac_wasm_offsetof_proto_buffer_size: () => 4,
    _rac_wasm_offsetof_proto_buffer_status: () => 8,
    _rac_wasm_offsetof_proto_buffer_error_message: () => 12,
    addFunction: (fn) => {
      const ptr = nextPtr;
      nextPtr += 1;
      liveFunctions.set(ptr, fn);
      return ptr;
    },
    removeFunction: (ptr) => {
      removedPtrs.push(ptr);
      liveFunctions.delete(ptr);
    },
    _rac_download_set_progress_proto_callback: (callbackPtr: number) => {
      setterCalls.push(callbackPtr);
      if (inCallback) return RAC_ERROR_INVALID_STATE;
      if (forcedRejectRc !== 0) return forcedRejectRc;
      activePtr = callbackPtr;
      return 0;
    },
  };

  const dispatch = (bytes: Uint8Array): void => {
    if (!activePtr) return;
    const fn = liveFunctions.get(activePtr);
    if (!fn) {
      throw new Error(`Dangling callback pointer ${activePtr}: function entry was freed`);
    }
    const offset = 32;
    heap.set(bytes, offset);
    // Model native ProgressCallbackScope without try/finally: if a JS exception
    // escapes the callback, native cleanup is skipped and inCallback stays stuck.
    inCallback = true;
    fn(offset, bytes.length, 0);
    inCallback = false;
  };

  return {
    module,
    liveFunctions,
    removedPtrs,
    setterCalls,
    activeCallbackPtr: () => activePtr,
    dispatch,
    setRejectSetter: (rc: number) => {
      forcedRejectRc = rc;
    },
  };
}

function encodeProgress(modelId: string, bytesDownloaded: number): Uint8Array {
  return DownloadProgress.encode(
    DownloadProgress.fromPartial({
      modelId,
      state: DownloadState.DOWNLOAD_STATE_DOWNLOADING,
      bytesDownloaded,
      totalBytes: 1000,
    }),
  ).finish();
}

describe('DownloadAdapter progress handler lifecycle (#1691)', () => {
  afterEach(() => {
    DownloadAdapter.clearDefaultModule();
    vi.restoreAllMocks();
  });

  it('keeps the registered table entry alive when removing the handler from inside itself is refused', () => {
    const harness = makeFakeDownloadModule();
    const adapter = new DownloadAdapter(harness.module);
    const received: number[] = [];
    let removeResult: boolean | undefined;

    const priorEnabled = SDKLogger.enabled;
    const priorLevel = SDKLogger.level;
    SDKLogger.enabled = true;
    SDKLogger.level = LogLevel.LOG_LEVEL_WARNING;
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => undefined);

    try {
      expect(adapter.setProgressHandler((progress) => {
        received.push(progress.bytesDownloaded);
        if (progress.bytesDownloaded === 100) {
          removeResult = adapter.setProgressHandler(null);
        }
      })).toBe(true);

      const originalPtr = harness.activeCallbackPtr();
      expect(originalPtr).toBeGreaterThan(0);
      const setterCallsBeforeDispatch = harness.setterCalls.length;

      harness.dispatch(encodeProgress('model-a', 100));
      expect(removeResult).toBe(false);
      // Must not re-enter the native setter while dispatch holds the sink mutex.
      expect(harness.setterCalls).toHaveLength(setterCallsBeforeDispatch);
      expect(harness.removedPtrs).toEqual([]);
      expect(harness.liveFunctions.has(originalPtr)).toBe(true);
      expect(warnSpy).toHaveBeenCalled();

      // Later progress updates must still reach the live callback safely.
      harness.dispatch(encodeProgress('model-a', 200));
      expect(received).toEqual([100, 200]);

      // Clearing outside the callback now succeeds and frees the original entry.
      expect(adapter.setProgressHandler(null)).toBe(true);
      expect(harness.activeCallbackPtr()).toBe(0);
      expect(harness.removedPtrs).toEqual([originalPtr]);
    } finally {
      warnSpy.mockRestore();
      SDKLogger.enabled = priorEnabled;
      SDKLogger.level = priorLevel;
    }
  });

  it('keeps the current handler alive and frees the rejected candidate when replacing from inside itself', () => {
    const harness = makeFakeDownloadModule();
    const adapter = new DownloadAdapter(harness.module);
    const firstReceived: number[] = [];
    const secondReceived: number[] = [];
    let replaceResult: boolean | undefined;

    const secondHandler = (progress: { bytesDownloaded: number }): void => {
      secondReceived.push(progress.bytesDownloaded);
    };

    expect(adapter.setProgressHandler((progress) => {
      firstReceived.push(progress.bytesDownloaded);
      if (progress.bytesDownloaded === 100) {
        replaceResult = adapter.setProgressHandler(secondHandler);
      }
    })).toBe(true);

    const originalPtr = harness.activeCallbackPtr();
    const setterCallsBeforeDispatch = harness.setterCalls.length;
    harness.dispatch(encodeProgress('model-a', 100));

    expect(replaceResult).toBe(false);
    // Must not re-enter the native setter or churn table slots during dispatch.
    expect(harness.setterCalls).toHaveLength(setterCallsBeforeDispatch);
    expect(harness.activeCallbackPtr()).toBe(originalPtr);
    expect(harness.liveFunctions.has(originalPtr)).toBe(true);
    expect(harness.removedPtrs).toEqual([]);
    expect(harness.liveFunctions.size).toBe(1);

    harness.dispatch(encodeProgress('model-a', 250));
    expect(firstReceived).toEqual([100, 250]);
    expect(secondReceived).toEqual([]);

    // Replacing outside the callback atomically swaps to the new handler and retires the old one.
    expect(adapter.setProgressHandler(secondHandler)).toBe(true);
    const replacementPtr = harness.activeCallbackPtr();
    expect(replacementPtr).not.toBe(originalPtr);
    expect(harness.removedPtrs).toContain(originalPtr);

    harness.dispatch(encodeProgress('model-a', 500));
    expect(secondReceived).toEqual([500]);
  });

  it('keeps the table entry alive when clearDefaultModule is refused from inside the callback', () => {
    const harness = makeFakeDownloadModule();
    DownloadAdapter.setDefaultModule(harness.module);
    const adapter = DownloadAdapter.tryDefault()!;
    const received: number[] = [];

    const priorEnabled = SDKLogger.enabled;
    const priorLevel = SDKLogger.level;
    SDKLogger.enabled = true;
    SDKLogger.level = LogLevel.LOG_LEVEL_WARNING;
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => undefined);

    try {
      expect(adapter.setProgressHandler((progress) => {
        received.push(progress.bytesDownloaded);
        if (progress.bytesDownloaded === 100) {
          DownloadAdapter.clearDefaultModule();
        }
      })).toBe(true);

      const originalPtr = harness.activeCallbackPtr();
      const setterCallsBeforeDispatch = harness.setterCalls.length;
      harness.dispatch(encodeProgress('model-a', 100));

      expect(harness.setterCalls).toHaveLength(setterCallsBeforeDispatch);
      expect(harness.removedPtrs).toEqual([]);
      expect(harness.liveFunctions.has(originalPtr)).toBe(true);
      expect(warnSpy).toHaveBeenCalled();

      // Native still points at originalPtr, so later updates must not hit a freed entry.
      harness.dispatch(encodeProgress('model-a', 300));
      expect(received).toEqual([100, 300]);

      // Clearing outside the callback still finds and retires originalPtr cleanly.
      expect(new DownloadAdapter(harness.module).setProgressHandler(null)).toBe(true);
      expect(harness.activeCallbackPtr()).toBe(0);
      expect(harness.removedPtrs).toEqual([originalPtr]);
    } finally {
      warnSpy.mockRestore();
      SDKLogger.enabled = priorEnabled;
      SDKLogger.level = priorLevel;
    }
  });

  it('contains throwing handlers and malformed payloads so later progress updates still arrive', async () => {
    const unhandled: unknown[] = [];
    const onUnhandled = (reason: unknown): void => {
      unhandled.push(reason);
    };
    process.on('unhandledRejection', onUnhandled);

    const harness = makeFakeDownloadModule();
    const adapter = new DownloadAdapter(harness.module);
    const received: number[] = [];
    const privateError = 'private-signed-url-detail';

    const priorEnabled = SDKLogger.enabled;
    const priorLevel = SDKLogger.level;
    SDKLogger.enabled = true;
    SDKLogger.level = LogLevel.LOG_LEVEL_WARNING;
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => undefined);

    try {
      expect(adapter.setProgressHandler((progress) => {
        received.push(progress.bytesDownloaded);
        if (progress.bytesDownloaded === 100) {
          throw new Error(privateError);
        }
      })).toBe(true);

      // Truncated protobuf payload must not unwind through WASM.
      expect(() => harness.dispatch(Uint8Array.of(0x0a, 0x05, 0x41))).not.toThrow();

      // Throwing user handler must be caught and logged without leaking error details.
      expect(() => harness.dispatch(encodeProgress('model-a', 100))).not.toThrow();

      // Native dispatch state was cleanly exited, so later updates and unsubscribe still work.
      expect(() => harness.dispatch(encodeProgress('model-a', 400))).not.toThrow();
      expect(received).toEqual([100, 400]);

      // Async handlers returning a rejected promise must also be contained with no unhandledRejection.
      const asyncHandler = ((progress: { bytesDownloaded: number }) => {
        received.push(progress.bytesDownloaded);
        return Promise.reject(new Error(privateError));
      }) as unknown as ProtoDownloadProgressHandler;
      expect(adapter.setProgressHandler(asyncHandler)).toBe(true);
      expect(() => harness.dispatch(encodeProgress('model-a', 500))).not.toThrow();
      await new Promise((resolve) => setTimeout(resolve, 0));
      expect(received).toEqual([100, 400, 500]);
      expect(unhandled).toEqual([]);

      expect(adapter.setProgressHandler(null)).toBe(true);

      expect(warnSpy).toHaveBeenCalledTimes(3);
      const warningText = warnSpy.mock.calls.flat().join(' ');
      expect(warningText).toContain('DownloadProgress callback failed');
      expect(warningText).not.toContain(privateError);
    } finally {
      process.off('unhandledRejection', onUnhandled);
      warnSpy.mockRestore();
      SDKLogger.enabled = priorEnabled;
      SDKLogger.level = priorLevel;
    }
  });

  it('preserves the live table entry when native refuses clear or replacement outside dispatch', () => {
    const harness = makeFakeDownloadModule();
    DownloadAdapter.setDefaultModule(harness.module);
    const adapter = DownloadAdapter.tryDefault()!;
    const first: number[] = [];
    const second: number[] = [];

    expect(adapter.setProgressHandler((p) => first.push(p.bytesDownloaded))).toBe(true);
    const ptr1 = harness.activeCallbackPtr();

    // Native refusal on clear (setProgressHandler(null)) must keep ptr1 alive.
    harness.setRejectSetter(RAC_ERROR_INVALID_STATE);
    expect(adapter.setProgressHandler(null)).toBe(false);
    expect(harness.activeCallbackPtr()).toBe(ptr1);
    expect(harness.removedPtrs).toEqual([]);
    expect(harness.liveFunctions.has(ptr1)).toBe(true);

    // Native refusal on clearDefaultModule() must also keep ptr1 alive.
    DownloadAdapter.clearDefaultModule();
    expect(harness.activeCallbackPtr()).toBe(ptr1);
    expect(harness.removedPtrs).toEqual([]);
    expect(harness.liveFunctions.has(ptr1)).toBe(true);

    // Native refusal on replacement must free only the rejected candidate and keep ptr1 active.
    expect(adapter.setProgressHandler((p) => second.push(p.bytesDownloaded))).toBe(false);
    expect(harness.activeCallbackPtr()).toBe(ptr1);
    expect(harness.liveFunctions.has(ptr1)).toBe(true);
    expect(harness.removedPtrs).not.toContain(ptr1);
    expect(harness.liveFunctions.size).toBe(1);
    harness.dispatch(encodeProgress('model-a', 150));
    expect(first).toEqual([150]);

    // When native accepts the replacement, setter is called directly with ptr2 (no 0 gap).
    harness.setterCalls.length = 0;
    harness.setRejectSetter(0);
    expect(adapter.setProgressHandler((p) => second.push(p.bytesDownloaded))).toBe(true);
    const ptr2 = harness.activeCallbackPtr();
    expect(harness.setterCalls).toEqual([ptr2]);
    expect(harness.removedPtrs).toContain(ptr1);
    harness.dispatch(encodeProgress('model-a', 300));
    expect(second).toEqual([300]);
  });
});

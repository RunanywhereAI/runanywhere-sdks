import { SpeechActivityEvent, SpeechActivityKind } from '@runanywhere/proto-ts/vad_options';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  collectCallback,
  withOptionalCallback,
  type ModalityProtoModule,
  type ProtoEventHandler,
} from '../../../src/Adapters/ProtoAdapterTypes.js';
import { VADProtoAdapter } from '../../../src/Adapters/VADProtoAdapter.js';
import { ModalityProtoAdapter } from '../../../src/Adapters/ModalityProtoAdapter.js';
import { LogLevel, SDKLogger } from '../../../src/Foundation/SDKLogger.js';

function makeVadHarness() {
  const heap = new Uint8Array(512);
  let activeCallback: ((...args: number[]) => number | bigint | void) | undefined;
  let activePtr = 0;
  let nextPtr = 1;
  let dispatching = false;
  let destroyed = false;
  const removedPtrs: number[] = [];

  const module: ModalityProtoModule = {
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
      activeCallback = fn;
      return ptr;
    },
    removeFunction: (ptr) => {
      removedPtrs.push(ptr);
      if (ptr === activePtr) {
        activeCallback = undefined;
      }
    },
    _rac_vad_component_set_activity_proto_callback: (_handle, callbackPtr) => {
      activePtr = callbackPtr;
      return 0;
    },
  };

  // Model vad_module.cpp's dispatching flag without JS try/finally: if a JS
  // exception unwinds across the WASM callback boundary, `dispatching` stays
  // stuck true, suppressing later activity events and causing destroy to no-op.
  const dispatch = (bytes: Uint8Array): boolean => {
    if (destroyed || dispatching || !activePtr || !activeCallback) return false;
    heap.set(bytes, 32);
    dispatching = true;
    activeCallback(32, bytes.length, 0);
    dispatching = false;
    return true;
  };

  const destroyComponent = (): boolean => {
    if (dispatching) return false;
    destroyed = true;
    return true;
  };

  return {
    module,
    removedPtrs,
    dispatch,
    destroyComponent,
    isDispatching: () => dispatching,
    isDestroyed: () => destroyed,
  };
}

function encodeActivity(eventType: SpeechActivityKind, timestampMs: number): Uint8Array {
  return SpeechActivityEvent.encode(
    SpeechActivityEvent.fromPartial({ eventType, timestampMs }),
  ).finish();
}

describe('Web VAD and modality callback exception containment (#1689)', () => {
  afterEach(() => {
    ModalityProtoAdapter.clearDefaultModule();
    vi.restoreAllMocks();
  });

  it('contains throwing and async-rejecting VAD activity handlers so later events and destroy succeed', async () => {
    const unhandled: unknown[] = [];
    const onUnhandled = (reason: unknown): void => {
      unhandled.push(reason);
    };
    process.on('unhandledRejection', onUnhandled);

    const harness = makeVadHarness();
    const adapter = new VADProtoAdapter(harness.module);
    const seenTimestamps: number[] = [];
    const privateDetail = 'private-vad-audio-detail';

    const priorEnabled = SDKLogger.enabled;
    const priorLevel = SDKLogger.level;
    SDKLogger.enabled = true;
    SDKLogger.level = LogLevel.LOG_LEVEL_WARNING;
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => undefined);

    try {
      expect(adapter.setActivityHandler(42, (event) => {
        seenTimestamps.push(event.timestampMs);
        if (event.timestampMs === 100) {
          throw new Error(privateDetail);
        }
      })).toBe(true);

      // Corrupt protobuf bytes must not escape across WASM.
      expect(() => harness.dispatch(Uint8Array.of(0x0a, 0x05, 0x41))).not.toThrow();
      expect(harness.isDispatching()).toBe(false);

      // Sync throwing handler must be contained and leave native dispatching clear.
      expect(() => harness.dispatch(
        encodeActivity(SpeechActivityKind.SPEECH_ACTIVITY_KIND_SPEECH_STARTED, 100),
      )).not.toThrow();
      expect(harness.isDispatching()).toBe(false);

      // Subsequent activity events must still arrive.
      expect(harness.dispatch(
        encodeActivity(SpeechActivityKind.SPEECH_ACTIVITY_KIND_SPEECH_ENDED, 250),
      )).toBe(true);
      expect(seenTimestamps).toEqual([100, 250]);

      // Async rejecting handler must not produce an unhandled rejection.
      const asyncHandler = ((event: { timestampMs: number }) => {
        seenTimestamps.push(event.timestampMs);
        return Promise.reject(new Error(privateDetail));
      }) as unknown as ProtoEventHandler<SpeechActivityEvent>;
      expect(adapter.setActivityHandler(42, asyncHandler)).toBe(true);
      expect(harness.dispatch(
        encodeActivity(SpeechActivityKind.SPEECH_ACTIVITY_KIND_SPEECH_STARTED, 400),
      )).toBe(true);
      await new Promise((resolve) => setTimeout(resolve, 0));
      expect(seenTimestamps).toEqual([100, 250, 400]);
      expect(unhandled).toEqual([]);

      // Component destroy must succeed because dispatching was never left stuck.
      expect(harness.destroyComponent()).toBe(true);
      expect(harness.isDestroyed()).toBe(true);

      expect(warnSpy).toHaveBeenCalledTimes(3);
      const warningText = warnSpy.mock.calls.flat().join(' ');
      expect(warningText).toContain('VAD activity callback failed');
      expect(warningText).not.toContain(privateDetail);
    } finally {
      process.off('unhandledRejection', onUnhandled);
      warnSpy.mockRestore();
      SDKLogger.enabled = priorEnabled;
      SDKLogger.level = priorLevel;
    }
  });

  it('contains decode, sync-throw, and async-rejection errors in withOptionalCallback', async () => {
    const unhandled: unknown[] = [];
    const onUnhandled = (reason: unknown): void => {
      unhandled.push(reason);
    };
    process.on('unhandledRejection', onUnhandled);

    const heap = new Uint8Array(512);
    let installedCb: ((...args: number[]) => number | bigint | void) | undefined;
    let removedPtr = 0;
    const module: ModalityProtoModule = {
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
        installedCb = fn;
        return 11;
      },
      removeFunction: (ptr) => {
        removedPtr = ptr;
      },
    };

    const priorEnabled = SDKLogger.enabled;
    const priorLevel = SDKLogger.level;
    SDKLogger.enabled = true;
    SDKLogger.level = LogLevel.LOG_LEVEL_WARNING;
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => undefined);
    const privateDetail = 'private-diffusion-prompt';

    try {
      const seen: number[] = [];
      const returns: Array<number | bigint | void> = [];
      const syncResult = withOptionalCallback(
        module,
        SpeechActivityEvent,
        (event) => {
          seen.push(event.timestampMs);
          if (event.timestampMs === 10) {
            throw new Error(privateDetail);
          }
        },
        'diffusion.generate',
        (callbackPtr) => {
          expect(callbackPtr).toBe(11);
          const badBytes = Uint8Array.of(0x0a, 0x05, 0x41);
          heap.set(badBytes, 16);
          returns.push(installedCb?.(16, badBytes.length, 0));

          const first = encodeActivity(SpeechActivityKind.SPEECH_ACTIVITY_KIND_SPEECH_STARTED, 10);
          heap.set(first, 64);
          returns.push(installedCb?.(64, first.length, 0));

          const second = encodeActivity(SpeechActivityKind.SPEECH_ACTIVITY_KIND_SPEECH_ENDED, 20);
          heap.set(second, 128);
          returns.push(installedCb?.(128, second.length, 0));
          return 'ok';
        },
      );

      expect(syncResult).toBe('ok');
      expect(returns).toEqual([1, 1, 1]);
      expect(seen).toEqual([10, 20]);
      expect(removedPtr).toBe(11);

      const asyncHandler = ((event: { timestampMs: number }) => {
        seen.push(event.timestampMs);
        return Promise.reject(new Error(privateDetail));
      }) as unknown as ProtoEventHandler<SpeechActivityEvent>;

      withOptionalCallback(
        module,
        SpeechActivityEvent,
        asyncHandler,
        'diffusion.generate',
        () => {
          const third = encodeActivity(SpeechActivityKind.SPEECH_ACTIVITY_KIND_SPEECH_STARTED, 30);
          heap.set(third, 192);
          expect(installedCb?.(192, third.length, 0)).toBe(1);
          return 'ok';
        },
      );
      await new Promise((resolve) => setTimeout(resolve, 0));
      expect(seen).toEqual([10, 20, 30]);
      expect(unhandled).toEqual([]);

      expect(warnSpy).toHaveBeenCalledTimes(3);
      const warningText = warnSpy.mock.calls.flat().join(' ');
      expect(warningText).toContain('diffusion.generate: callback failed');
      expect(warningText).not.toContain(privateDetail);
    } finally {
      process.off('unhandledRejection', onUnhandled);
      warnSpy.mockRestore();
      SDKLogger.enabled = priorEnabled;
      SDKLogger.level = priorLevel;
    }
  });

  it('contains decode errors in collectCallback without unwinding through WASM', () => {
    const heap = new Uint8Array(256);
    let installedCb: ((...args: number[]) => number | bigint | void) | undefined;
    let removedPtr = 0;
    const module: ModalityProtoModule = {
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
        installedCb = fn;
        return 19;
      },
      removeFunction: (ptr) => {
        removedPtr = ptr;
      },
    };

    const priorEnabled = SDKLogger.enabled;
    const priorLevel = SDKLogger.level;
    SDKLogger.enabled = true;
    SDKLogger.level = LogLevel.LOG_LEVEL_WARNING;
    const warnSpy = vi.spyOn(console, 'warn').mockImplementation(() => undefined);

    try {
      const result = collectCallback(
        module,
        SpeechActivityEvent,
        'tts.listVoices',
        () => {
          const badBytes = Uint8Array.of(0x0a, 0x05, 0x41);
          heap.set(badBytes, 16);
          expect(() => installedCb?.(16, badBytes.length, 0)).not.toThrow();
          return 0;
        },
      );
      expect(result).toBeNull();
      expect(removedPtr).toBe(19);
      expect(warnSpy).toHaveBeenCalled();
    } finally {
      warnSpy.mockRestore();
      SDKLogger.enabled = priorEnabled;
      SDKLogger.level = priorLevel;
    }
  });
});

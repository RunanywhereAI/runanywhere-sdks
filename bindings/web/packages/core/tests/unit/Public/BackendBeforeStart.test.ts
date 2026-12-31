import { afterEach, describe, expect, it, vi } from 'vitest';
import { SdkInitPhase1Request } from '@runanywhere/proto-ts/sdk_init';
import type * as ProtoWasm from '../../../src/runtime/ProtoWasm';

const phase1Requests = vi.hoisted(() => new Map<unknown, Uint8Array>());

// Keeps the request of each module's phase 1 and answers that it succeeded.
vi.mock('../../../src/runtime/ProtoWasm', async (importOriginal) => {
  const actual = await importOriginal<typeof ProtoWasm>();
  return {
    ...actual,
    ProtoWasmBridge: class extends actual.ProtoWasmBridge {
      constructor(private readonly owner: never, logger: never) {
        super(owner, logger);
      }

      override async withHeapBytesAsync<T>(
        bytes: Uint8Array,
        callback: (ptr: number, size: number) => T | Promise<T>,
      ): Promise<T> {
        phase1Requests.set(this.owner, bytes);
        return callback(8, bytes.length);
      }

      override async callResultProtoAsync<T>(): Promise<T> {
        return {} as T;
      }
    },
  };
});

import { DeviceRegistrationAdapter } from '../../../src/Adapters/DeviceRegistrationAdapter';
import { ModelRegistryAdapter } from '../../../src/Adapters/ModelRegistryAdapter';
import { BrowserStorageAnalyzerAdapter } from '../../../src/Adapters/StorageAdapter';
import { completeNativePhase1ForModule, SDKCore } from '../../../src/Public/SDKCore';
import { CommonsModule } from '../../../src/runtime/CommonsModule';
import type { EmscriptenRunanywhereModule } from '../../../src/runtime/EmscriptenModule';

function fakeModule(): EmscriptenRunanywhereModule {
  return {
    _rac_wasm_ping: () => 42,
    _rac_sdk_init_phase1_proto: () => 0,
    ccall: () => 0,
  } as unknown as EmscriptenRunanywhereModule;
}

describe('a backend registered before the start', () => {
  afterEach(async () => {
    await SDKCore.shutdown();
    vi.unstubAllGlobals();
    vi.restoreAllMocks();
  });

  it('leaves the commons module its own phase 1, with the options of the app', async () => {
    const adapter = { cleanup: () => undefined };
    vi.spyOn(DeviceRegistrationAdapter, 'install')
      .mockReturnValue(adapter as unknown as DeviceRegistrationAdapter);
    vi.spyOn(BrowserStorageAnalyzerAdapter, 'install')
      .mockResolvedValue(adapter as unknown as BrowserStorageAnalyzerAdapter);
    vi.spyOn(ModelRegistryAdapter, 'setDefaultModule').mockReturnValue(undefined);
    vi.spyOn(
      CommonsModule.prototype as unknown as { _initRACommons: () => Promise<void> },
      '_initRACommons',
    ).mockResolvedValue(undefined);
    const stored = new Map<string, string>();
    vi.stubGlobal('localStorage', {
      getItem: (key: string) => stored.get(key) ?? null,
      setItem: (key: string, value: string) => stored.set(key, value),
    });
    const backend = fakeModule();
    const commons = fakeModule();
    vi.stubGlobal('createFakeCommons', async () => commons);
    CommonsModule.shared.wasmUrl = 'data:text/javascript,export default globalThis.createFakeCommons';

    await completeNativePhase1ForModule(backend);
    await SDKCore.initialize({ apiKey: 'app-key', baseURL: 'https://backend.example.test' });

    expect(phase1Requests.has(backend)).toBe(true);
    const request = phase1Requests.get(commons);
    expect(request && SdkInitPhase1Request.decode(request)).toMatchObject({
      apiKey: 'app-key',
      baseUrl: 'https://backend.example.test',
    });
  });
});

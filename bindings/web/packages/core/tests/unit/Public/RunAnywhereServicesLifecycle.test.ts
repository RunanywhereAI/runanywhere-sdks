import { afterEach, describe, expect, it, vi } from 'vitest';

const runtimeState = vi.hoisted(() => ({
  module: null as Record<string, unknown> | null,
}));
const registrationState = vi.hoisted(() => ({
  waitForPendingRegistration: vi.fn(),
}));
const protoState = vi.hoisted(() => ({
  hasCompletedHttpSetup: true,
  httpApplicable: true,
}));
const deviceIdentityStorage = vi.hoisted(() => new Map<string, string>());

vi.stubGlobal('localStorage', {
  getItem: (key: string) => deviceIdentityStorage.get(key) ?? null,
  setItem: (key: string, value: string) => {
    deviceIdentityStorage.set(key, value);
  },
});

vi.mock('../../../src/runtime/EmscriptenModule', async (importOriginal) => {
  const actual = await importOriginal<Record<string, unknown>>();
  const clearActual = actual.clearRunanywhereModule as () => void;
  return {
    ...actual,
    tryRunanywhereModule: () => runtimeState.module,
    getAllRegisteredModules: () => [],
    getCapabilityOwnerModules: () => [],
    clearRunanywhereModule: () => {
      runtimeState.module = null;
      clearActual();
    },
  };
});

vi.mock('../../../src/Adapters/DeviceRegistrationAdapter', () => ({
  DeviceRegistrationAdapter: {
    install: vi.fn(),
    waitForPendingRegistration: registrationState.waitForPendingRegistration,
  },
}));

vi.mock('../../../src/runtime/ProtoWasm', () => ({
  ProtoWasmBridge: class {
    withHeapBytes<T>(bytes: Uint8Array, callback: (ptr: number, size: number) => T): T {
      return callback(8, bytes.length);
    }

    async withHeapBytesAsync<T>(
      bytes: Uint8Array,
      callback: (ptr: number, size: number) => T | Promise<T>,
    ): Promise<T> {
      return callback(8, bytes.length);
    }

    callResultProto<T>(
      _messageType: unknown,
      callback: (outResult: number) => number,
    ): T {
      callback(16);
      return {
        success: true,
        ...protoState,
      } as T;
    }

    async callResultProtoAsync<T>(
      _messageType: unknown,
      callback: (outResult: number) => number | Promise<number>,
    ): Promise<T> {
      await callback(16);
      return {
        success: true,
        ...protoState,
      } as T;
    }
  },
}));

import { SDKCore as RunAnywhere } from '../../../src/Public/SDKCore';
import { CommonsModule } from '../../../src/runtime/CommonsModule';

function fakeSdkModule() {
  const heap = new ArrayBuffer(256);
  const mod: Record<string, unknown> = {
    HEAPU8: new Uint8Array(heap),
    HEAP32: new Int32Array(heap),
    HEAPU32: new Uint32Array(heap),
    _malloc: vi.fn(() => 32),
    _free: vi.fn(),
    UTF8ToString: vi.fn(() => ''),
    stringToUTF8: vi.fn(() => 0),
    lengthBytesUTF8: vi.fn((value: string) => value.length),
    addFunction: vi.fn(() => 1),
    removeFunction: vi.fn(),
    _rac_sdk_init_phase1_proto: vi.fn(() => 0),
    _rac_sdk_init_phase2_proto: vi.fn(() => 0),
  };
  // Mirror Emscripten's ccall: the async control-plane path (phase1/phase2/
  // retry) enters through module.ccall(name, …, { async: true }),
  // which dispatches to the matching `_name` export. Dispatching here keeps the
  // per-export vi.fn spies (asserted by these tests) accurate.
  mod.ccall = vi.fn((name: string, _ret: unknown, _types: unknown, args?: unknown[]) => {
    const fn = mod['_' + name];
    return typeof fn === 'function' ? (fn as (...a: unknown[]) => unknown)(...(args ?? [])) : 0;
  });
  return mod;
}

/** A started app whose core module says whether it still has an account. */
async function startWithAccountState(apiKey: string | undefined, account: { signedIn: boolean }) {
  vi.spyOn(CommonsModule.shared, 'ensureLoaded').mockResolvedValue(undefined);
  registrationState.waitForPendingRegistration.mockResolvedValue(undefined);
  const module = fakeSdkModule();
  const retry = vi.fn((): number | Promise<number> => 0);
  module._rac_sdk_retry_http_proto = retry;
  module._rac_auth_is_authenticated = () => Number(account.signedIn);
  runtimeState.module = module;
  await RunAnywhere.initialize({ apiKey, baseURL: 'https://backend.example' });
  await RunAnywhere.completeServicesInitialization();
  return retry;
}

describe('RunAnywhere services lifecycle', () => {
  afterEach(async () => {
    registrationState.waitForPendingRegistration.mockReset();
    protoState.hasCompletedHttpSetup = true;
    protoState.httpApplicable = true;
    runtimeState.module = null;
    deviceIdentityStorage.clear();
    await RunAnywhere.shutdown();
    vi.restoreAllMocks();
  });

  it('keeps a no-module Phase 2 attempt retryable after a module registers', async () => {
    runtimeState.module = null;

    await RunAnywhere.completeServicesInitialization();
    await expect(RunAnywhere.ensureServicesReady()).rejects.toMatchObject({
      proto: {
        message: expect.stringContaining('initialize()'),
      },
    });

    const module = fakeSdkModule();
    runtimeState.module = module;
    registrationState.waitForPendingRegistration.mockResolvedValue(undefined);
    await RunAnywhere.completeServicesInitialization();

    expect(module._rac_sdk_init_phase2_proto).toHaveBeenCalledOnce();
    expect(RunAnywhere.areServicesReady).toBe(true);
  });

  it('does not let a start that a shutdown ended mark the next one ready', async () => {
    let releaseRegistration!: () => void;
    registrationState.waitForPendingRegistration.mockReturnValueOnce(
      new Promise<void>((resolve) => { releaseRegistration = resolve; }),
    );
    const oldModule = fakeSdkModule();
    runtimeState.module = oldModule;

    const oldServices = RunAnywhere.completeServicesInitialization();
    await vi.waitFor(() => {
      expect(registrationState.waitForPendingRegistration).toHaveBeenCalledOnce();
    });

    let shutdownSettled = false;
    const shutdown = RunAnywhere.shutdown().finally(() => {
      shutdownSettled = true;
    });
    await Promise.resolve();
    expect(shutdownSettled).toBe(false);
    releaseRegistration();
    await Promise.all([oldServices, shutdown]);

    expect(RunAnywhere.areServicesReady).toBe(false);

    const newModule = fakeSdkModule();
    runtimeState.module = newModule;
    registrationState.waitForPendingRegistration.mockResolvedValueOnce(undefined);
    await RunAnywhere.completeServicesInitialization();

    expect(newModule._rac_sdk_init_phase2_proto).toHaveBeenCalledOnce();
    expect(RunAnywhere.areServicesReady).toBe(true);
  });

  it('retries HTTP setup only through the current proto API', async () => {
    protoState.hasCompletedHttpSetup = false;
    registrationState.waitForPendingRegistration.mockResolvedValue(undefined);
    const retry = vi.fn(() => 0);
    const legacyAuthProbe = vi.fn(() => 1);
    // Mutate (not spread) so the module's ccall dispatcher sees these exports.
    const module = fakeSdkModule();
    module._rac_sdk_retry_http_proto = retry;
    module._rac_auth_is_authenticated = legacyAuthProbe;
    runtimeState.module = module;

    await RunAnywhere.completeServicesInitialization();
    protoState.hasCompletedHttpSetup = true;
    await RunAnywhere.ensureServicesReady();

    expect(retry).toHaveBeenCalledOnce();
    expect(legacyAuthProbe).not.toHaveBeenCalled();
  });

  it('rejects a stale WASM artifact without the current HTTP retry API', async () => {
    protoState.hasCompletedHttpSetup = false;
    registrationState.waitForPendingRegistration.mockResolvedValue(undefined);
    const legacyAuthProbe = vi.fn(() => 1);
    runtimeState.module = {
      ...fakeSdkModule(),
      _rac_auth_is_authenticated: legacyAuthProbe,
    };

    await RunAnywhere.completeServicesInitialization();

    await expect(RunAnywhere.ensureServicesReady()).rejects.toMatchObject({
      proto: {
        nestedMessage: expect.stringContaining('_rac_sdk_retry_http_proto'),
      },
    });
    expect(legacyAuthProbe).not.toHaveBeenCalled();
  });

  it('signs in again after the backend refused the key while the app ran', async () => {
    const account = { signedIn: true };
    const retry = await startWithAccountState('app-key', account);
    await RunAnywhere.ensureServicesReady();
    expect(retry).not.toHaveBeenCalled();

    account.signedIn = false; // The token renewal dropped it.
    protoState.hasCompletedHttpSetup = false;
    await RunAnywhere.ensureServicesReady();
    expect(retry).toHaveBeenCalledTimes(1);

    protoState.hasCompletedHttpSetup = true;
    retry.mockImplementation(() => {
      account.signedIn = true;
      return 0;
    });
    await RunAnywhere.ensureServicesReady();
    await RunAnywhere.ensureServicesReady();
    expect(retry).toHaveBeenCalledTimes(2);
  });

  it('does not wait for an account without a key', async () => {
    const retry = await startWithAccountState(undefined, { signedIn: false });
    await RunAnywhere.ensureServicesReady();
    expect(retry).not.toHaveBeenCalled();
  });

  it('does not retry when there is no backend to ask', async () => {
    protoState.hasCompletedHttpSetup = false;
    protoState.httpApplicable = false;
    const retry = await startWithAccountState('app-key', { signedIn: false });
    await RunAnywhere.ensureServicesReady();
    expect(retry).not.toHaveBeenCalled();
  });

  it('stops retrying when a retry finds no backend to ask', async () => {
    protoState.hasCompletedHttpSetup = false;
    const retry = await startWithAccountState('app-key', { signedIn: false });
    protoState.httpApplicable = false;
    await RunAnywhere.ensureServicesReady();
    await RunAnywhere.ensureServicesReady();
    expect(retry).toHaveBeenCalledOnce();
  });

  it('asks the core that is loaded after one without a backend', async () => {
    protoState.hasCompletedHttpSetup = false;
    protoState.httpApplicable = false;
    registrationState.waitForPendingRegistration.mockResolvedValue(undefined);
    runtimeState.module = fakeSdkModule(); // A model package, before initialize().
    await RunAnywhere.ensureServicesReady();

    const retry = await startWithAccountState('app-key', { signedIn: false });
    protoState.httpApplicable = true;
    await RunAnywhere.ensureServicesReady();
    expect(retry).toHaveBeenCalledOnce();
  });

  it('shares one retry between callers, and a shutdown waits for it', async () => {
    const account = { signedIn: true };
    const retry = await startWithAccountState('app-key', account);
    account.signedIn = false;
    let answer!: (status: number) => void;
    retry.mockReturnValue(new Promise<number>((resolve) => { answer = resolve; }));

    const callers = [RunAnywhere.ensureServicesReady(), RunAnywhere.ensureServicesReady()];
    let hasShutDown = false;
    const shutdown = RunAnywhere.shutdown().then(() => { hasShutDown = true; });
    await new Promise((resolve) => { setTimeout(resolve, 0); });
    expect(retry).toHaveBeenCalledOnce();
    expect(hasShutDown).toBe(false);

    answer(0);
    await Promise.all([...callers, shutdown]);
  });
});

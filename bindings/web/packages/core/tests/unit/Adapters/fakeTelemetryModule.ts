import type { TelemetryModule } from '../../../src/Adapters/TelemetryAdapter';
import type { BackendStateModule } from '../../../src/Adapters/TelemetryDelivery';

type HttpCallback = (
  userData: number,
  endpoint: number,
  body: number,
  bodyLength: number,
  requiresAuth: number,
) => void;

export const ENDPOINT = '/api/v2/sdk/telemetry/llm';
export const BODY = '{"device_id":"web-device-id","timestamp":"2026-01-01T00:00:00Z","events":[]}';

/** The slice of the commons WASM the adapter calls, backed by a string table. */
export function createFakeTelemetryModule() {
  const strings = new Map<number, string>();
  let nextPtr = 1;
  let callback: HttpCallback | null = null;
  // Empty until phase 1 has run, like the real module.
  const state = { baseURL: '', accessToken: '' };
  const createdWith: string[] = [];
  const completions: Array<{ batchId: number; success: boolean; error: string }> = [];
  let batchId = 0;
  let nextBatchId = 1;

  const intern = (value: string): number => {
    const ptr = nextPtr++;
    strings.set(ptr, value);
    return ptr;
  };
  const read = (ptr: number): string => strings.get(ptr) ?? '';

  const module: TelemetryModule & BackendStateModule = {
    _malloc: () => nextPtr++,
    _free: (ptr) => { strings.delete(ptr); },
    UTF8ToString: (ptr) => read(ptr),
    lengthBytesUTF8: (value) => value.length,
    stringToUTF8: (value, ptr) => { strings.set(ptr, value); },
    addFunction: (fn) => { callback = fn as HttpCallback; return 99; },
    removeFunction: () => { callback = null; },
    _rac_telemetry_manager_create: (env, deviceId, platform, sdkVersion) => {
      createdWith.push(String(env), read(deviceId), read(platform), read(sdkVersion));
      return 7;
    },
    _rac_telemetry_manager_set_http_callback: () => undefined,
    _rac_telemetry_current_batch_id: () => batchId,
    _rac_telemetry_manager_http_complete_batch: (_manager, id, success, error) => {
      completions.push({ batchId: id, success: success !== 0, error: read(error) });
    },
    _rac_telemetry_manager_flush: () => { fake.onFlush(); return 0; },
    _rac_telemetry_manager_destroy: () => undefined,
    _rac_events_set_telemetry_sink: () => undefined,
    _rac_state_get_base_url: () => (state.baseURL ? intern(state.baseURL) : 0),
    _rac_auth_get_access_token: () => (state.accessToken ? intern(state.accessToken) : 0),
  };

  const fake = {
    module,
    state,
    createdWith,
    completions,
    /** Hand one batch over, as a flush does: its id is current only during the call. */
    send(requiresAuth: boolean): number {
      const id = nextBatchId++;
      batchId = id;
      callback?.(0, intern(ENDPOINT), intern(BODY), BODY.length, requiresAuth ? 1 : 0);
      batchId = 0;
      return id;
    },
    onFlush: (): void => undefined,
  };
  return fake;
}

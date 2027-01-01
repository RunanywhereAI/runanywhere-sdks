import type { TelemetryModule } from '../../../src/Adapters/TelemetryAdapter';
import type { BackendStateModule } from '../../../src/Adapters/TelemetryDelivery';

type HttpCallback = (
  userData: number,
  endpoint: number,
  body: number,
  bodyLength: number,
) => void;

export const ENDPOINT = '/api/v2/sdk/telemetry/llm';
const CONFIG_PTR = 1_000_000;
export const BODY = '{"device_id":"web-device-id","timestamp":"2026-01-01T00:00:00Z","events":[]}';

/** The slice of the commons WASM the adapter calls, backed by a string table. */
export function createFakeTelemetryModule() {
  const strings = new Map<number, string>();
  let nextPtr = 1;
  let callback: HttpCallback | null = null;
  // Empty until phase 1 has run, like the real module.
  const state = {
    baseURL: '', accessToken: '', refreshToken: '', deviceId: '', expiring: false, expiresAt: 0,
  };
  let session = 1;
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
  // What the core does with a token answer: a malformed one changes nothing, and one for
  // a session that ended not even publishes an event. An app that reacts to the event can
  // send a batch before this returns.
  const acceptTokens = (ofSession: bigint, answerPtr: number): number => {
    if (ofSession !== BigInt(session)) return -1;
    let accepted = false;
    try {
      const answer: unknown = JSON.parse(read(answerPtr));
      const fields = new Map<string, unknown>(Object.entries(answer ?? {}));
      const text = (name: string): string => {
        const value = fields.get(name);
        return typeof value === 'string' ? value : '';
      };
      if (text('access_token') && text('refresh_token')) {
        state.accessToken = text('access_token');
        state.refreshToken = text('refresh_token');
        state.deviceId = text('device_id');
        const seconds = fields.get('expires_in');
        const lifetime = typeof seconds === 'number' && Number.isFinite(seconds) ? Math.trunc(seconds) : 0;
        state.expiring = lifetime < 60;
        state.expiresAt = Math.floor(Date.now() / 1000) + lifetime;
        accepted = true;
      }
    } catch { /* not JSON */ }
    fake.send();
    return accepted ? 0 : -1;
  };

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
    _rac_auth_needs_refresh: () => (state.expiring ? 1 : 0),
    _rac_auth_get_token_expires_at: () => BigInt(state.expiresAt),
    _rac_sdk_get_config: () => CONFIG_PTR,
    _rac_auth_build_refresh_request: () => (
      state.refreshToken && state.deviceId ? intern(`refresh:${state.refreshToken}`) : 0
    ),
    _rac_auth_build_authenticate_request: (config) => (config === CONFIG_PTR ? intern('sign-in') : 0),
    _rac_auth_get_session_id: () => BigInt(session),
    _rac_auth_handle_session_response: acceptTokens,
    _rac_auth_clear: () => { fake.signOut(); return 0; },
  };

  const fake = {
    module,
    state,
    createdWith,
    completions,
    /** Hand one batch over, as a flush does: its id is current only during the call. */
    send(): number {
      const id = nextBatchId++;
      batchId = id;
      callback?.(0, intern(ENDPOINT), intern(BODY), BODY.length);
      batchId = 0;
      return id;
    },
    onFlush: (): void => undefined,
    signOut(): void {
      session += 1;
      Object.assign(state, {
        accessToken: '', refreshToken: '', deviceId: '', expiring: false, expiresAt: 0,
      });
    },
  };
  return fake;
}

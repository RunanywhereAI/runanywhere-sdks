/**
 * Renews the access token while the app runs.
 *
 * The core renews it too, but its HTTP suspends the WASM module, and that is
 * unsafe while another call may be suspended. Here the browser sends, and the
 * core only writes the request and reads the answer.
 */

const REFRESH_ENDPOINT = '/api/v1/auth/sdk/refresh';
const AUTHENTICATE_ENDPOINT = '/api/v1/auth/sdk/authenticate';

// The core reports every answer as an event, and its flush timer sends that a few
// seconds later. When the new token is about to run out as well, that batch must not
// ask for the next one. A token that ends sooner ends the pause as well, unless it
// had already run out when it came.
const PAUSE_AFTER_ANSWER_MS = 20_000;

/** The core exports that hold the account. */
export interface AuthModule {
  _malloc(size: number): number;
  _free(ptr: number): void;
  UTF8ToString(ptr: number): string;
  lengthBytesUTF8(value: string): number;
  stringToUTF8(value: string, ptr: number, maxBytes: number): void;
  _rac_sdk_get_config?(): number;
  _rac_auth_get_access_token?(): number;
  /** Changes when the account signs out, and when the SDK starts with another one. */
  _rac_auth_get_session_id?(): bigint;
  /** Unix seconds. */
  _rac_auth_get_token_expires_at?(): bigint;
  _rac_auth_build_refresh_request?(): number;
  _rac_auth_build_authenticate_request?(configPtr: number): number;
  /** Drops an answer that comes after the session ended. */
  _rac_auth_handle_session_response?(session: bigint, jsonPtr: number, isRefresh: number): number;
  _rac_auth_clear?(): number;
}

/** The backend answered, and the answer was no. */
export class BackendRefusal extends Error {
  /** Whether the answer is about the credentials, and not about the request. */
  readonly deniesAccess: boolean;

  constructor(status: number) {
    super(`HTTP ${status}`);
    this.name = 'BackendRefusal';
    this.deniesAccess = status === 401 || status === 403;
  }
}

/** The error for a failed request. A busy or broken backend says nothing about the credentials. */
export function backendError(status: number): Error {
  const isTemporary = status === 408 || status === 429 || status >= 500;
  return isTemporary ? new Error(`HTTP ${status}`) : new BackendRefusal(status);
}

/**
 * `send` posts a body and returns the answer. It throws `BackendRefusal` when the
 * backend says no, and anything else when it could not be reached or cannot answer now.
 *
 * Callers that ask while a renewal is running share it. Shortly after the core got an
 * answer nothing is renewed, and the token stays the one that answer left.
 */
export function createTokenRenewal(
  module: AuthModule,
  send: (endpoint: string, body: string) => Promise<string>,
): () => Promise<void> {
  let running: Promise<void> | null = null;
  let pausedUntil = 0;

  const takeString = (ptr = 0): string => {
    if (!ptr) return '';
    const value = module.UTF8ToString(ptr);
    module._free(ptr);
    return value;
  };
  const sessionId = (): bigint => module._rac_auth_get_session_id?.() ?? BigInt(0);
  /** The core's token, which it keeps owning. */
  const accessToken = (): string => {
    const ptr = module._rac_auth_get_access_token?.() ?? 0;
    return ptr ? module.UTF8ToString(ptr) : '';
  };
  /** Whether the core took the tokens out of a backend answer. */
  const accepts = (session: bigint, answer: string, isRefresh: boolean): boolean => {
    pausedUntil = Date.now() + PAUSE_AFTER_ANSWER_MS;
    const size = module.lengthBytesUTF8(answer) + 1;
    const answerPtr = module._malloc(size);
    try {
      module.stringToUTF8(answer, answerPtr, size);
      const result = module._rac_auth_handle_session_response?.(session, answerPtr, isRefresh ? 1 : 0);
      if (result !== 0) return false;
    } finally {
      module._free(answerPtr);
    }
    const tokenEndsAt = Number(module._rac_auth_get_token_expires_at?.() ?? 0) * 1000;
    if (tokenEndsAt > Date.now()) pausedUntil = Math.min(pausedUntil, tokenEndsAt);
    return true;
  };

  /** Resolves to false when there is no refresh token the backend still takes. */
  const refresh = async (session: bigint, isCurrent: () => boolean): Promise<boolean> => {
    const request = takeString(module._rac_auth_build_refresh_request?.());
    if (!request) return false;
    try {
      const answer = await send(REFRESH_ENDPOINT, request);
      return !isCurrent() || accepts(session, answer, true);
    } catch (error) {
      if (error instanceof BackendRefusal) return false;
      throw error;
    }
  };

  const renew = async (): Promise<void> => {
    const session = sessionId();
    const expiring = accessToken();
    // While a request is under way the app may sign out or switch to another
    // account, or the core may sign in again. The answer is dropped then. The token
    // alone does not tell: an app can start again with the same one.
    const isCurrent = (): boolean => sessionId() === session && accessToken() === expiring;
    if (!expiring || await refresh(session, isCurrent) || !isCurrent()) return;

    // Sign in with the key instead, as the core does.
    const request = takeString(module._rac_auth_build_authenticate_request?.(
      module._rac_sdk_get_config?.() ?? 0,
    ));
    if (!request) throw new Error('no sign-in request');
    const answer = await send(AUTHENTICATE_ENDPOINT, request).catch((error: unknown) => {
      // The backend takes neither the tokens nor the key.
      if (error instanceof BackendRefusal && error.deniesAccess && isCurrent()) {
        module._rac_auth_clear?.();
      }
      throw error;
    });
    if (isCurrent() && !accepts(session, answer, false)) {
      throw new Error('the backend answer has no usable tokens');
    }
  };

  return () => {
    if (!running && Date.now() < pausedUntil) return Promise.resolve();
    running ??= renew().finally(() => { running = null; });
    return running;
  };
}

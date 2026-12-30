/**
 * Renews the access token while the app runs.
 *
 * The core renews it too, but its HTTP suspends the WASM module, and that is
 * unsafe while another call may be suspended. Here the browser sends, and the
 * core only writes the request and reads the answer.
 */

const REFRESH_ENDPOINT = '/api/v1/auth/sdk/refresh';
const AUTHENTICATE_ENDPOINT = '/api/v1/auth/sdk/authenticate';

/** The core exports that hold the account. */
export interface AuthModule {
  _malloc(size: number): number;
  _free(ptr: number): void;
  UTF8ToString(ptr: number): string;
  lengthBytesUTF8(value: string): number;
  stringToUTF8(value: string, ptr: number, maxBytes: number): void;
  _rac_sdk_get_config?(): number;
  _rac_auth_build_refresh_request?(): number;
  _rac_auth_build_authenticate_request?(configPtr: number): number;
  _rac_auth_handle_refresh_response?(jsonPtr: number): number;
  _rac_auth_handle_authenticate_response?(jsonPtr: number): number;
}

/** The backend answered, and the answer was no. */
export class BackendRefusal extends Error {
  constructor(status: number) {
    super(`HTTP ${status}`);
    this.name = 'BackendRefusal';
  }
}

/**
 * `send` posts a body and returns the answer. It throws `BackendRefusal` when the
 * backend says no, and anything else when it could not be reached.
 *
 * Callers that ask while a renewal is running share it.
 */
export function createTokenRenewal(
  module: AuthModule,
  send: (endpoint: string, body: string) => Promise<string>,
): () => Promise<void> {
  let running: Promise<void> | null = null;

  const takeString = (ptr = 0): string => {
    if (!ptr) return '';
    const value = module.UTF8ToString(ptr);
    module._free(ptr);
    return value;
  };
  const refreshRequest = (): string => takeString(module._rac_auth_build_refresh_request?.());

  const renew = async (): Promise<void> => {
    const refresh = refreshRequest();
    if (!refresh) return;

    let handleAnswer = module._rac_auth_handle_refresh_response;
    let answer: string;
    try {
      answer = await send(REFRESH_ENDPOINT, refresh);
    } catch (error) {
      if (!(error instanceof BackendRefusal)) throw error;
      // The refresh token is spent, so sign in with the key as the core does.
      const signIn = takeString(module._rac_auth_build_authenticate_request?.(
        module._rac_sdk_get_config?.() ?? 0,
      ));
      if (!signIn) throw error;
      handleAnswer = module._rac_auth_handle_authenticate_response;
      answer = await send(AUTHENTICATE_ENDPOINT, signIn);
    }

    // Meanwhile the app may have signed out or switched to another account.
    if (refreshRequest() !== refresh) return;
    const size = module.lengthBytesUTF8(answer) + 1;
    const answerPtr = module._malloc(size);
    try {
      module.stringToUTF8(answer, answerPtr, size);
      handleAnswer?.call(module, answerPtr);
    } finally {
      module._free(answerPtr);
    }
  };

  return () => {
    running ??= renew().finally(() => { running = null; });
    return running;
  };
}

/**
 * Sends telemetry batches to the RunAnywhere backend with `fetch`.
 *
 * Only the main thread delivers: it owns the core module that knows the backend
 * URL and the access token. Backend workers hand their batches over instead.
 */

import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

import { SDKLogger } from '../Foundation/SDKLogger.js';
import {
  CONTROL_PLANE_REDIRECT,
  controlPlaneHeaders,
  resolveControlPlaneURL,
} from './ControlPlaneRequest.js';
import type { TelemetryDelivery, TelemetryIdentity } from './TelemetryAdapter.js';
import { backendError, createTokenRenewal, type AuthModule } from './TokenRenewal.js';

const DEFAULT_TIMEOUT_MS = 15_000;
const logger = new SDKLogger('TelemetryDelivery');

export interface TelemetryConfiguration extends TelemetryIdentity {
  environment: SDKEnvironment;
  apiKey?: string;
  requestTimeoutMs?: number;
}

/** The core exports that hold the backend URL and the access token. */
export interface BackendStateModule extends AuthModule {
  _rac_state_get_base_url?(): number;
  _rac_auth_needs_refresh?(): number;
}

/** Sends batches, and says whether it can: with an account, only after the sign-in. */
export interface TelemetryRoute {
  isReady(): boolean;
  deliver: TelemetryDelivery;
}

export function createTelemetryRoute(
  module: BackendStateModule,
  configuration: TelemetryConfiguration,
): TelemetryRoute {
  const apiKey = configuration.apiKey?.trim() ?? '';
  // The core's `rac_env_auth_expected`: only development without a key is anonymous.
  const needsAccount = apiKey !== ''
    || configuration.environment !== SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT;
  const requestedTimeout = Math.trunc(configuration.requestTimeoutMs ?? DEFAULT_TIMEOUT_MS);
  const timeoutMs = requestedTimeout > 0 ? requestedTimeout : DEFAULT_TIMEOUT_MS;
  const readString = (read?: () => number): string => {
    const ptr = read?.call(module) ?? 0;
    return ptr ? module.UTF8ToString(ptr) : '';
  };

  // Read per request: the core learns the URL in phase 1 (it fills in the baked
  // one for keyless development).
  const readBaseURL = (): string => readString(module._rac_state_get_base_url);

  const post = async (
    baseURL: string,
    endpoint: string,
    body: string,
    accessToken = '',
  ): Promise<string> => {
    const url = resolveControlPlaneURL(baseURL, endpoint);
    if (!url) throw new Error('telemetry base URL unavailable');

    // Not AbortSignal.timeout: the SDK supports browsers that lack it.
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), timeoutMs);
    try {
      const response = await fetch(url, {
        method: 'POST',
        headers: controlPlaneHeaders({
          sdkVersion: configuration.sdkVersion,
          apiKey,
          accessToken,
        }),
        body,
        redirect: CONTROL_PLANE_REDIRECT,
        signal: controller.signal,
      });
      if (!response.ok) throw backendError(response.status);
      return await response.text();
    } finally {
      clearTimeout(timer);
    }
  };
  const renewToken = createTokenRenewal(
    module,
    (endpoint, body) => post(readBaseURL(), endpoint, body),
  );
  const readAccessToken = (): string => readString(module._rac_auth_get_access_token);

  const deliver: TelemetryDelivery = async ({ endpoint, body }) => {
    const baseURL = readBaseURL();
    let accessToken = '';
    if (needsAccount) {
      accessToken = readAccessToken();
      if (module._rac_auth_needs_refresh?.()) {
        const session = module._rac_auth_get_session_id?.();
        // Without a new token the backend refuses the batch and the core retries it.
        await renewToken().catch(() => logger.warning('Access token not renewed.'));
        // A shutdown clears the core's URL and token, and another account may start after
        // it. The last batches still go out, with the token they had.
        const token = readAccessToken();
        const isSignedOut = token === '' && readBaseURL() !== '';
        if (isSignedOut || module._rac_auth_get_session_id?.() === session) accessToken = token;
      }
      if (!accessToken) throw new Error('not signed in yet');
    }
    await post(baseURL, endpoint, body, accessToken);
  };
  return { isReady: () => !needsAccount || readAccessToken() !== '', deliver };
}

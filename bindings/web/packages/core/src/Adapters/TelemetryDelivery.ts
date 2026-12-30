/**
 * Sends telemetry batches to the RunAnywhere backend with `fetch`.
 *
 * Only the main thread delivers: it owns the core module that knows the backend
 * URL and the access token. Backend workers hand their batches over instead.
 */

import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

import { controlPlaneHeaders, resolveControlPlaneURL } from './ControlPlaneRequest.js';
import type { TelemetryDelivery, TelemetryIdentity } from './TelemetryAdapter.js';

const DEFAULT_TIMEOUT_MS = 15_000;

export interface TelemetryConfiguration extends TelemetryIdentity {
  environment: SDKEnvironment;
  apiKey?: string;
  requestTimeoutMs?: number;
}

/** The core exports that hold the backend URL and the access token. */
export interface BackendStateModule {
  UTF8ToString(ptr: number): string;
  _rac_state_get_base_url?(): number;
  _rac_auth_get_access_token?(): number;
}

export function createTelemetryDelivery(
  module: BackendStateModule,
  configuration: TelemetryConfiguration,
): TelemetryDelivery {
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

  return async ({ endpoint, body, requiresAuth }) => {
    // Read per batch: the core learns the URL in phase 1 (it fills in the baked
    // one for keyless development) and renews the token while the app runs.
    const url = resolveControlPlaneURL(readString(module._rac_state_get_base_url), endpoint);
    if (!url) throw new Error('telemetry base URL unavailable');
    const needsToken = requiresAuth && needsAccount;
    const accessToken = needsToken ? readString(module._rac_auth_get_access_token) : '';
    // The backend would answer 401. Failing here leaves the batch to the core's retry.
    if (needsToken && !accessToken) throw new Error('not signed in yet');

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
        signal: controller.signal,
      });
      if (!response.ok) throw new Error(`HTTP ${response.status}`);
    } finally {
      clearTimeout(timer);
    }
  };
}

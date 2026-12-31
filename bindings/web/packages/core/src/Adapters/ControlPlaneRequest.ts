/**
 * What every browser request to the RunAnywhere backend has in common. The C++
 * core owns the paths and the backend URL; the browser only sends.
 */

/** Join the backend URL and an endpoint path, rejecting credential-bearing bases. */
export function resolveControlPlaneURL(baseURL: string, endpoint: string): string | null {
  const trimmedBase = baseURL.trim();
  let baseEnd = trimmedBase.length;
  while (baseEnd > 0 && trimmedBase[baseEnd - 1] === '/') baseEnd -= 1;
  const normalizedBase = trimmedBase.slice(0, baseEnd);
  if (!normalizedBase || !endpoint.startsWith('/') || endpoint.startsWith('//')) return null;
  // Even an empty query or fragment would swallow the endpoint path.
  if (/[?#]/.test(normalizedBase)) return null;
  try {
    const base = new URL(normalizedBase);
    if (
      (base.protocol !== 'https:' && base.protocol !== 'http:')
      || base.username.length > 0
      || base.password.length > 0
    ) {
      return null;
    }
    return `${normalizedBase}/${endpoint.replace(/^\/+/, '')}`;
  } catch {
    return null;
  }
}

/**
 * A redirect is a failure, as in the core. The browser would drop
 * `Authorization` on the way to another host, but not `apikey`.
 */
export const CONTROL_PLANE_REDIRECT: RequestRedirect = 'error';

/**
 * SDK identity plus credentials. `apikey` and `Authorization` are independent:
 * the bearer value is only ever an access token, never the API key.
 */
export function controlPlaneHeaders(options: {
  sdkVersion: string;
  apiKey: string;
  accessToken: string;
}): Headers {
  const headers = new Headers({
    'Content-Type': 'application/json',
    Accept: 'application/json',
    'X-SDK-Client': 'RunAnywhereSDK',
    'X-SDK-Version': options.sdkVersion,
    'X-Platform': 'web',
  });
  if (options.apiKey) headers.set('apikey', options.apiKey);
  if (options.accessToken) headers.set('Authorization', `Bearer ${options.accessToken}`);
  return headers;
}

import { environmentDefaults } from '@runanywhere/proto-ts/defaults/pool';
import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';
import {
  isUsableCredential,
  isUsableHTTPURL,
  resolveBaseURL,
  resolveEnvironment,
} from '../../src/services/Network/NetworkConfiguration';

describe('NetworkConfiguration validation', () => {
  test('rejects empty and scaffolding credentials', () => {
    expect(isUsableCredential('')).toBe(false);
    expect(isUsableCredential('YOUR_API_KEY')).toBe(false);
    expect(isUsableCredential('your-key')).toBe(false);
    expect(isUsableCredential(' client-issued-key ')).toBe(true);
    expect(isUsableCredential('valid-placeholder-inside-opaque-key')).toBe(true);
  });

  test('accepts only absolute HTTP(S) base URLs with a host', () => {
    expect(isUsableHTTPURL('https://api.runanywhere.ai')).toBe(true);
    expect(isUsableHTTPURL(' http://127.0.0.1:8080/v1 ')).toBe(true);
    expect(isUsableHTTPURL('api.runanywhere.ai')).toBe(false);
    expect(isUsableHTTPURL('file:///tmp/config')).toBe(false);
    expect(isUsableHTTPURL('https://<your-host>')).toBe(false);
    expect(isUsableHTTPURL('https://user:secret@example.com')).toBe(false);
    expect(isUsableHTTPURL('https://example.com?api_key=secret')).toBe(false);
    expect(isUsableHTTPURL('https://example.com/#token')).toBe(false);
  });

  test('leaves the development URL to commons unless the app gives one', () => {
    const {
      SDK_ENVIRONMENT_DEVELOPMENT,
      SDK_ENVIRONMENT_PRODUCTION,
      SDK_ENVIRONMENT_UNSPECIFIED,
    } = SDKEnvironment;
    // Commons treats an unspecified environment as development.
    expect(resolveBaseURL(undefined, SDK_ENVIRONMENT_UNSPECIFIED)).toBe('');
    expect(resolveBaseURL(undefined, SDK_ENVIRONMENT_DEVELOPMENT)).toBe('');
    expect(resolveBaseURL('  ', SDK_ENVIRONMENT_DEVELOPMENT)).toBe('');
    expect(
      resolveBaseURL(' http://127.0.0.1:8080 ', SDK_ENVIRONMENT_DEVELOPMENT)
    ).toBe('http://127.0.0.1:8080');
    expect(resolveBaseURL(undefined, SDK_ENVIRONMENT_PRODUCTION)).toBe(
      environmentDefaults.productionBaseUrl
    );
  });

  test('a key or a URL means production unless the app says otherwise', () => {
    const { SDK_ENVIRONMENT_DEVELOPMENT, SDK_ENVIRONMENT_PRODUCTION } =
      SDKEnvironment;
    expect(resolveEnvironment({})).toBe(SDK_ENVIRONMENT_DEVELOPMENT);
    expect(resolveEnvironment({ apiKey: ' ' })).toBe(
      SDK_ENVIRONMENT_DEVELOPMENT
    );
    expect(resolveEnvironment({ apiKey: 'key' })).toBe(
      SDK_ENVIRONMENT_PRODUCTION
    );
    expect(resolveEnvironment({ baseUrl: 'https://backend.test' })).toBe(
      SDK_ENVIRONMENT_PRODUCTION
    );
    expect(
      resolveEnvironment({
        apiKey: 'key',
        environment: SDK_ENVIRONMENT_DEVELOPMENT,
      })
    ).toBe(SDK_ENVIRONMENT_DEVELOPMENT);
  });

  test('requires HTTPS only for production validation', () => {
    expect(isUsableHTTPURL('http://127.0.0.1:8080', { requireHTTPS: true })).toBe(false);
    expect(isUsableHTTPURL('https://api.runanywhere.ai', { requireHTTPS: true })).toBe(true);
  });
});

import { describe, expect, it } from 'vitest';
import { environmentDefaults } from '@runanywhere/proto-ts/defaults/pool';
import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

import { resolveConnection } from '../../../src/Public/API/RunAnywhere';

const { SDK_ENVIRONMENT_DEVELOPMENT, SDK_ENVIRONMENT_PRODUCTION } = SDKEnvironment;

describe('initialize() connection defaults', () => {
  it('no key and no URL means keyless development, and the core picks the URL', () => {
    const keyless = { apiKey: '', baseURL: '', environment: SDK_ENVIRONMENT_DEVELOPMENT };
    expect(resolveConnection({})).toEqual(keyless);
    expect(resolveConnection({ apiKey: ' ', baseUrl: ' ' })).toEqual(keyless);
    expect(resolveConnection({ environment: 'production' })).toEqual(keyless);
  });

  it('a key alone means production on the default backend', () => {
    expect(resolveConnection({ apiKey: ' key ' })).toEqual({
      apiKey: 'key',
      baseURL: environmentDefaults.productionBaseUrl,
      environment: SDK_ENVIRONMENT_PRODUCTION,
    });
  });

  it('keeps what the caller gave', () => {
    expect(resolveConnection({
      apiKey: 'key',
      baseUrl: 'https://backend.test',
      environment: 'development',
    })).toEqual({
      apiKey: 'key',
      baseURL: 'https://backend.test',
      environment: SDK_ENVIRONMENT_DEVELOPMENT,
    });
    expect(resolveConnection({ apiKey: 'key', environment: 'development' }).baseURL).toBe('');
  });
});

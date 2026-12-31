import { describe, expect, it } from 'vitest';

import { resolveControlPlaneURL } from '../../../src/Adapters/ControlPlaneRequest';

const ENDPOINT = '/api/v1/devices/register';

describe('resolveControlPlaneURL', () => {
  it('joins the base and the endpoint with one slash', () => {
    expect(resolveControlPlaneURL('https://backend.test', ENDPOINT))
      .toBe('https://backend.test/api/v1/devices/register');
    expect(resolveControlPlaneURL(' https://backend.test/sdk/ ', ENDPOINT))
      .toBe('https://backend.test/sdk/api/v1/devices/register');
  });

  it.each([
    ['no value', ''],
    ['another protocol', 'ftp://backend.test'],
    ['credentials', 'https://user:password@backend.test'],
    ['a query', 'https://backend.test?tenant=1'],
    ['an empty query', 'https://backend.test?'],
    ['a fragment', 'https://backend.test#top'],
    ['an empty fragment', 'https://backend.test#'],
  ])('refuses a base URL with %s', (_name, baseURL) => {
    expect(resolveControlPlaneURL(baseURL, ENDPOINT)).toBeNull();
  });
});

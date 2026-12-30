/**
 * The requests this SDK sends to the RunAnywhere backend. Sign-in, token
 * refresh, model assignments, every path and every body come from the C++ core
 * and are covered by `core/tests/test_backend_contract.cpp`. The bridge posts
 * device registration and telemetry; that code is C++ too, so its part of the
 * contract is pinned at the source level, like `AuthHeaderSplitContract.test.ts`.
 */

import { readFileSync } from 'node:fs';
import { resolve } from 'node:path';

import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

const cppRoot = resolve(__dirname, '../../cpp');

function readSource(file: string): string {
  return readFileSync(resolve(cppRoot, file), 'utf8');
}

function section(source: string, start: string, end: string): string {
  const from = source.indexOf(start);
  const to = source.indexOf(end, from + start.length);
  expect(from).toBeGreaterThanOrEqual(0);
  expect(to).toBeGreaterThan(from);
  return source.slice(from, to);
}

describe('RN backend contract', () => {
  const init = readSource('bridges/InitBridge.cpp');
  const telemetry = readSource('bridges/TelemetryBridge.cpp');
  const deviceCallback = section(
    init,
    'callbacks.httpPost = [](',
    'DeviceBridge::shared().setPlatformCallbacks(callbacks);'
  );
  const telemetryCallback = section(
    telemetry,
    // The definition; the forward declaration is formatted differently.
    'static void telemetryHttpCallback(void *userData,',
    '\n} // namespace bridges'
  );

  test('every POST carries the SDK identity headers from commons', () => {
    const post = section(
      init,
      'static std::tuple<bool, int, std::string, std::string> postJsonViaRacHttpClient(',
      '\nstd::string InitBridge::'
    );
    expect(post).toContain('rac_http_default_headers(&defaults, &defaultCount)');
    expect(post).toContain('{"X-Platform", sdkConfig->platform}');
    expect(post).toContain('req.method = "POST";');
    expect(post).toContain('req.follow_redirects = RAC_FALSE;');
  });

  test('commons is told the environment in proto values, not C values', () => {
    const [, development, production] =
      init.match(
        /return environment == RAC_ENV_DEVELOPMENT \? (\d+)U : (\d+)U;/
      ) ?? [];
    expect(Number(development)).toBe(
      SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT
    );
    expect(Number(production)).toBe(SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION);
    expect(init).toContain(
      'appendVarint(bytes, toProtoEnvironment(environment));'
    );
  });

  test('a device is registered only with an access token', () => {
    expect(deviceCallback).toContain('(requiresAuth && accessToken.empty())');
  });

  test('a batch goes out only with the URL, key and token of its own account', () => {
    const at = (call: string) => {
      expect(telemetryCallback).toContain(call);
      return telemetryCallback.lastIndexOf(call);
    };
    const comparison = at(
      'if (rac_telemetry_current_batch_run() != rac_telemetry_current_run()) {'
    );
    expect(comparison).toBeGreaterThan(at('rac_state_get_base_url()'));
    expect(comparison).toBeGreaterThan(at('rac_state_get_api_key()'));
    expect(comparison).toBeGreaterThan(at('getAccessToken()'));
    expect(comparison).toBeLessThan(at('httpPostSync('));
  });

  test('registration and telemetry use the backend URL commons resolved', () => {
    for (const callback of [deviceCallback, telemetryCallback]) {
      expect(callback).toContain('rac_state_get_base_url()');
      expect(callback).toContain('rac_state_get_api_key()');
      expect(callback).toContain('config::appendEndpointPath(baseURL, ');
      // Paths belong to commons.
      expect(callback).not.toContain('/api/v');
    }
  });

  test('an access token that ran out is renewed before it is sent', () => {
    const getter = section(
      readSource('bridges/AuthBridge.cpp'),
      'std::string AuthBridge::getAccessToken() const {',
      '\n}\n'
    );
    expect(getter).toContain('copyNullable(rac_sdk_get_fresh_access_token())');
    expect(telemetryCallback).toMatch(
      /accessToken = AuthBridge::shared\(\)\.getAccessToken\(\);[\s\S]*httpPostSync\(fullURL, json, apiKey, accessToken,/
    );
  });

  test('a registration that was not sent is not reported as registered', () => {
    expect(deviceCallback).not.toContain('return {true,');
  });

  test('every telemetry outcome is reported to commons', () => {
    expect(
      telemetryCallback.match(/rac_telemetry_manager_http_complete\(/g)
    ).toHaveLength(5);
  });

  test('telemetry that needs an account is not sent without an access token', () => {
    const guard = section(
      telemetryCallback,
      'if (requiresAuthBool && accessToken.empty()) {',
      '\n    }\n'
    );
    expect(guard).toContain(
      'rac_telemetry_manager_http_complete(manager, RAC_FALSE,'
    );
    expect(guard).toContain('return;');
    expect(telemetryCallback.indexOf(guard)).toBeLessThan(
      telemetryCallback.indexOf('httpPostSync(')
    );
  });

  test('commons fetches model assignments itself, with the access token', () => {
    const core = readSource('HybridRunAnywhereCore.cpp');
    expect(core).not.toContain('rac_model_assignment_set_callbacks');
  });
});

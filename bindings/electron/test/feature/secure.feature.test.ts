// The secure store against the real addon: a missing key is null, and a key that
// exists but cannot be read rejects instead of looking like a missing one.
//
// Needs RUNANYWHERE_NATIVE_PATH only, no model.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import * as fs from 'node:fs';
import * as os from 'node:os';
import * as path from 'node:path';

import { createRunAnywhere, NativeBackend } from '../../dist';
import { exists, nativeAddon } from './support';

const SKIP: { skip?: string } = !exists(process.env.RUNANYWHERE_NATIVE_PATH)
  ? { skip: 'RUNANYWHERE_NATIVE_PATH unset or file missing' }
  : process.platform === 'win32'
    ? { skip: 'the unreadable key is a symlink loop, which needs POSIX' }
    : {};

test('secure.get: null for a missing key, a rejection for an unreadable one', SKIP, async () => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ra-secure-'));
  const secureDir = path.join(root, 'secure');
  fs.mkdirSync(secureDir);
  // A link to itself exists but never opens, whichever user runs the test.
  const unreadable = (key: string) => fs.symlinkSync(key, path.join(secureDir, key));
  unreadable('locked-key');
  unreadable('runanywhere.hfToken');

  const sdk = createRunAnywhere(new NativeBackend(nativeAddon()));
  try {
    // initialize() reads the stored HuggingFace token, so it meets the failure first.
    await sdk.initialize({ environment: 'development', baseDir: root, secureDir });
    assert.equal(sdk.isReady, true);

    assert.equal(await sdk.secure.get('no-such-key'), null);
    await sdk.secure.set('stored-key', 'stored-value');
    assert.equal(await sdk.secure.get('stored-key'), 'stored-value');
    await sdk.secure.set('empty-key', '');
    assert.equal(await sdk.secure.get('empty-key'), '');

    await assert.rejects(sdk.secure.get('locked-key'), { cAbiCode: -333 });
  } finally {
    await sdk.reset();
    fs.rmSync(root, { recursive: true, force: true });
  }
});

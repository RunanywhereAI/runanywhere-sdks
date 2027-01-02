// Registering a model that is already on disk.
//
// The stub keeps the rows the way commons does: import records the local path and
// marks the row downloaded, registering a URL only records the address, and a load
// of a row with no local path goes to the downloader, which takes http(s) only.
import assert from 'node:assert/strict';
import { test } from 'node:test';

import { ErrorCode as ProtoErrorCode, SDKError } from '@runanywhere/proto-ts/errors';
import {
  CurrentModelResult,
  ModelCompatibilityResult,
  ModelGetRequest,
  ModelGetResult,
  ModelImportRequest,
  ModelImportResult,
  ModelInfo,
  ModelLoadRequest,
  ModelLoadResult,
  ModelRegistryStatus,
  ModelSource,
  ModelUnloadResult,
  RegisterModelFromUrlRequest,
} from '@runanywhere/proto-ts/model_types';

import { createModelsNamespace, type ModelsNamespace } from '../../dist/api/assets';
import type { RaBackend } from '../../dist/api/backend';
import { SdkEventHub } from '../../dist/api/hub';
import { InferenceFramework, ModelCategory } from '../../dist/api/types';
import { ErrorCodes, isSDKException } from '../../dist/errors';

const PATH = '/models/mine.gguf';

function commons(): {
  models: ModelsNamespace;
  rows: Map<string, ModelInfo>;
  deleted: string[];
  unloaded: string[];
  ensured: Array<{ slot: string; source: string }>;
} {
  const rows = new Map<string, ModelInfo>();
  const deleted: string[] = [];
  const unloaded: string[] = [];
  const ensured: Array<{ slot: string; source: string }> = [];
  let residentId: string | undefined;
  const stub: Partial<RaBackend> = {
    async modelRegisterFromUrl(bytes) {
      const { id = '', name, category, framework, url, source } =
        RegisterModelFromUrlRequest.decode(bytes);
      const row = ModelInfo.fromPartial({ id, name, category, framework, downloadUrl: url, source });
      rows.set(id, row);
      return ModelInfo.encode(row).finish();
    },
    async modelRegistryImport(bytes) {
      const { model, sourcePath, overwriteExisting } = ModelImportRequest.decode(bytes);
      assert.ok(model);
      if (rows.has(model.id) && !overwriteExisting) {
        const error = SDKError.fromPartial({
          code: ProtoErrorCode.ERROR_CODE_INVALID_STATE,
          message: 'model already exists',
        });
        return ModelImportResult.encode(ModelImportResult.fromPartial({ error })).finish();
      }
      const row = ModelInfo.fromPartial({
        ...model,
        localPath: sourcePath,
        registryStatus: ModelRegistryStatus.MODEL_REGISTRY_STATUS_DOWNLOADED,
      });
      rows.set(row.id, row);
      return ModelImportResult.encode(
        ModelImportResult.fromPartial({ model: row, localPath: sourcePath, registered: true })
      ).finish();
    },
    async modelRegistryGet(bytes) {
      const model = rows.get(ModelGetRequest.decode(bytes).modelId);
      return ModelGetResult.encode(ModelGetResult.fromPartial({ found: !!model, model })).finish();
    },
    async modelLoad(bytes) {
      const { modelId } = ModelLoadRequest.decode(bytes);
      const row = rows.get(modelId);
      const error =
        row?.localPath || /^https?:/.test(row?.downloadUrl ?? '')
          ? undefined
          : SDKError.fromPartial({
              code: ProtoErrorCode.ERROR_CODE_INVALID_ARGUMENT,
              message: 'model.download_url must be an http(s) URL',
            });
      if (!error) residentId = modelId;
      return ModelLoadResult.encode(
        ModelLoadResult.fromPartial({ modelId, resolvedPath: row?.localPath ?? '', error })
      ).finish();
    },
    async modelCurrent() {
      return CurrentModelResult.encode(
        CurrentModelResult.fromPartial({ found: !!residentId, modelId: residentId ?? '' })
      ).finish();
    },
    async modelUnload() {
      if (residentId) unloaded.push(residentId);
      residentId = undefined;
      return ModelUnloadResult.encode(ModelUnloadResult.fromPartial({})).finish();
    },
    async modelCompatibility() {
      return ModelCompatibilityResult.encode(
        ModelCompatibilityResult.fromPartial({ isCompatible: true, canRun: true, canFit: true })
      ).finish();
    },
    memoryInfo: async () => ({ usedBytes: 4e9, totalBytes: 8e9, availableBytes: 4e9 }),
    storage: async () => ({ usedBytes: 0, freeBytes: 1e9 }),
    loaded: async () => null,
    async ensure(slot, source) {
      ensured.push({ slot, source });
      return { id: source, path: source };
    },
    async modelRegistryUpdate(bytes) {
      const row = ModelInfo.decode(bytes);
      rows.set(row.id, row);
      return ModelInfo.encode(row).finish();
    },
    async deleteModel(id) {
      deleted.push(id);
      const row = rows.get(id);
      if (row) rows.set(id, { ...row, localPath: '' });
    },
    pathExists: async (path) => [...rows.values()].some((row) => row.localPath === path),
  };
  const models = createModelsNamespace({
    backend: stub as RaBackend,
    hub: new SdkEventHub(),
    requireReady() {},
    baseDir: () => '/nonexistent-runanywhere-test',
  });
  return { models, rows, deleted, unloaded, ensured };
}

const registration = {
  category: ModelCategory.LANGUAGE,
  framework: InferenceFramework.LLAMA_CPP,
  path: PATH,
};

test('a model registered with a path loads by its id', async () => {
  const { models, rows } = commons();

  const info = await models.register({ ...registration, id: 'mine' });

  assert.equal(info.id, 'mine');
  assert.equal(info.localPath, PATH);
  assert.equal(info.downloaded, true);
  assert.equal(rows.get('mine')?.source, ModelSource.MODEL_SOURCE_LOCAL);
  assert.equal(rows.get('mine')?.downloadUrl ?? '', '');
  assert.equal((await models.load('mine')).id, 'mine');
});

test('a model registered with a path and no id loads by its path', async () => {
  const { models } = commons();

  await models.register(registration);

  assert.equal((await models.load(PATH)).id, PATH);
});

test('a slot-backed category registered with a path loads from its local path', async () => {
  const { models, ensured } = commons();

  await models.register({
    id: 'reranker',
    category: ModelCategory.RERANK,
    framework: InferenceFramework.LLAMA_CPP,
    path: PATH,
  });

  await models.load('reranker');

  assert.deepEqual(ensured, [{ slot: 'rerank', source: PATH }]);
});

test('an empty path is rejected instead of registered as a download url', async () => {
  const { models, rows } = commons();

  for (const path of ['', '   ']) {
    await assert.rejects(
      models.register({ id: 'mine', category: ModelCategory.LANGUAGE, path }),
      (error: unknown) => {
        assert.ok(isSDKException(error));
        assert.equal(error.code, ErrorCodes.INVALID_ARGUMENT);
        assert.equal(error.fieldPath, 'model');
        return true;
      }
    );
  }

  assert.equal(rows.size, 0);
});

test('registering an id again moves it to the new path', async () => {
  const { models } = commons();
  await models.register({ ...registration, id: 'mine' });

  const info = await models.register({ ...registration, id: 'mine', path: '/models/new.gguf' });

  assert.equal(info.localPath, '/models/new.gguf');
});

test('a model registered with a url is still one to download', async () => {
  const { models, rows } = commons();
  const url = 'https://example.com/mine.gguf';

  const info = await models.register({ id: 'mine', category: ModelCategory.LANGUAGE, url });

  assert.equal(info.downloaded, false);
  assert.equal(info.localPath, undefined);
  assert.equal(rows.get('mine')?.downloadUrl, url);
  assert.equal(rows.get('mine')?.source, ModelSource.MODEL_SOURCE_REMOTE);
});

for (const id of ['mine', undefined]) {
  test(`delete leaves a registered path alone (${id ? 'with' : 'without'} an id)`, async () => {
    const { models, deleted, unloaded } = commons();
    const info = await models.register({ ...registration, id });
    await models.load(info.id);

    await assert.rejects(models.delete(info.id), (error: unknown) => {
      assert.ok(isSDKException(error));
      assert.equal(error.code, ErrorCodes.INVALID_STATE);
      assert.match(error.message, /your own files at \/models\/mine\.gguf/);
      return true;
    });

    assert.deepEqual(deleted, []);
    assert.deepEqual(unloaded, []);
    assert.equal((await models.get(info.id))?.localPath, PATH);
  });
}

test('delete still removes a local model that is in the model store', async () => {
  for (const path of [
    '/data/RunAnywhere/Models/LlamaCpp/mine/mine.gguf',
    '/home/user/.local/share/runanywhere/Models/LlamaCpp/mine/mine.gguf',
    'C:\\data\\RunAnywhere\\Models\\LlamaCpp\\mine\\mine.gguf',
  ]) {
    const { models, deleted } = commons();
    await models.register({ ...registration, id: 'mine', path });

    await models.delete('mine');

    assert.deepEqual(deleted, ['mine']);
  }
});

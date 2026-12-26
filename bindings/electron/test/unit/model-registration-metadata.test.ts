import { test } from 'node:test';
import assert from 'node:assert/strict';
import {
  ModelCategory as ProtoModelCategory,
  ModelGetRequest,
  ModelGetResult,
  ModelInfo as ProtoModelInfo,
  ModelSource as ProtoModelSource,
  RegisterModelFromUrlRequest,
  RegisterMultiFileModelRequest,
} from '@runanywhere/proto-ts/model_types';
import { ModelSource, type ModelRegistration } from '../../dist';
import { createModelsNamespace } from '../../dist/api/assets';
import type { RaBackend } from '../../dist/api/backend';
import { SdkEventHub } from '../../dist/api/hub';

const metadata = {
  downloadSizeBytes: 1234,
  contextLength: 4096,
  source: ModelSource.MODEL_SOURCE_LOCAL,
  description: 'Electron metadata fixture',
};

function createFakeNamespace() {
  const rows = new Map<string, ProtoModelInfo>();
  const urlRequests: RegisterModelFromUrlRequest[] = [];
  const multiRequests: RegisterMultiFileModelRequest[] = [];
  const backend = {
    async modelRegisterFromUrl(bytes: Uint8Array): Promise<Uint8Array> {
      const request = RegisterModelFromUrlRequest.decode(bytes);
      urlRequests.push(request);
      const saved = ProtoModelInfo.fromPartial({
        id: request.id ?? 'derived-id',
        name: request.name,
        category: request.category,
        framework: request.framework,
        downloadUrl: request.url,
        downloadSizeBytes: request.downloadSizeBytes ?? 0,
        contextLength: request.contextLength ?? 0,
        source: request.source ?? ProtoModelSource.MODEL_SOURCE_UNSPECIFIED,
        ...(request.description !== undefined
          ? { metadata: { description: request.description } }
          : {}),
      });
      rows.set(saved.id, saved);
      return ProtoModelInfo.encode(saved).finish();
    },
    async modelRegisterMultiFile(bytes: Uint8Array): Promise<Uint8Array> {
      const request = RegisterMultiFileModelRequest.decode(bytes);
      multiRequests.push(request);
      const saved = ProtoModelInfo.fromPartial({
        id: request.id,
        name: request.name,
        category: request.category,
        framework: request.framework,
        downloadSizeBytes: request.downloadSizeBytes ?? 0,
        contextLength: request.contextLength ?? 0,
        source: request.source ?? ProtoModelSource.MODEL_SOURCE_UNSPECIFIED,
        ...(request.description !== undefined
          ? { metadata: { description: request.description } }
          : {}),
        multiFile: { files: request.files },
      });
      rows.set(saved.id, saved);
      return ProtoModelInfo.encode(saved).finish();
    },
    async modelRegistryGet(bytes: Uint8Array): Promise<Uint8Array> {
      const request = ModelGetRequest.decode(bytes);
      const model = rows.get(request.modelId);
      return ModelGetResult.encode(
        ModelGetResult.fromPartial(model ? { found: true, model } : { found: false }),
      ).finish();
    },
  } as unknown as RaBackend;
  const hub = new SdkEventHub();
  const namespace = createModelsNamespace({
    backend,
    hub,
    requireReady: () => undefined,
  });
  return { namespace, urlRequests, multiRequests };
}

test('models.register forwards and reads back metadata on every registration shape', async () => {
  const { namespace, urlRequests, multiRequests } = createFakeNamespace();

  const shapes: Array<{ id: string; registration: ModelRegistration }> = [
    {
      id: 'electron-url',
      registration: {
        id: 'electron-url',
        category: 'LANGUAGE',
        name: 'Electron URL',
        url: 'https://example.invalid/electron-url.gguf',
        ...metadata,
      },
    },
    {
      id: 'electron-path',
      registration: {
        id: 'electron-path',
        category: 'LANGUAGE',
        name: 'Electron Path',
        path: '/tmp/electron-path.gguf',
        ...metadata,
      },
    },
    {
      id: 'electron-archive',
      registration: {
        id: 'electron-archive',
        category: 'LANGUAGE',
        name: 'Electron Archive',
        url: 'https://example.invalid/electron-archive.tar.bz2',
        archive: true,
        ...metadata,
      },
    },
    {
      id: 'electron-multi',
      registration: {
        id: 'electron-multi',
        category: 'LANGUAGE',
        name: 'Electron Multi',
        files: [{ url: 'https://example.invalid/model.gguf', as: 'model.gguf' }],
        ...metadata,
      },
    },
  ];

  for (const { id, registration } of shapes) {
    const registered = await namespace.register(registration);
    assert.equal(registered.id, id);
    assert.equal(registered.downloadSizeBytes, metadata.downloadSizeBytes);
    assert.equal(registered.contextLength, metadata.contextLength);
    assert.equal(registered.source, metadata.source);
    assert.equal(registered.description, metadata.description);
    const readBack = await namespace.get(id);
    assert.equal(readBack?.downloadSizeBytes, metadata.downloadSizeBytes);
    assert.equal(readBack?.contextLength, metadata.contextLength);
    assert.equal(readBack?.source, metadata.source);
    assert.equal(readBack?.description, metadata.description);
  }

  assert.equal(urlRequests.length, 3);
  for (const request of urlRequests) {
    assert.equal(request.downloadSizeBytes, metadata.downloadSizeBytes);
    assert.equal(request.contextLength, metadata.contextLength);
    assert.equal(request.source, ProtoModelSource.MODEL_SOURCE_LOCAL);
    assert.equal(request.description, metadata.description);
  }
  assert.equal(urlRequests[1]?.source, ProtoModelSource.MODEL_SOURCE_LOCAL);
  assert.equal(multiRequests.length, 1);
  assert.equal(multiRequests[0]?.downloadSizeBytes, metadata.downloadSizeBytes);
  assert.equal(multiRequests[0]?.contextLength, metadata.contextLength);
  assert.equal(multiRequests[0]?.source, ProtoModelSource.MODEL_SOURCE_LOCAL);
  assert.equal(multiRequests[0]?.description, metadata.description);
});

test('models.register preserves omission and existing source defaults', async () => {
  const { namespace, urlRequests, multiRequests } = createFakeNamespace();

  await namespace.register({
    id: 'electron-url-defaults',
    category: 'LANGUAGE',
    name: 'URL defaults',
    url: 'https://example.invalid/defaults.gguf',
  });
  const urlRequest = urlRequests[0];
  assert.equal(urlRequest?.downloadSizeBytes, undefined);
  assert.equal(urlRequest?.contextLength, undefined);
  assert.equal(urlRequest?.description, undefined);
  assert.equal(urlRequest?.source, ProtoModelSource.MODEL_SOURCE_REMOTE);
  assert.equal((await namespace.get('electron-url-defaults'))?.source, ModelSource.MODEL_SOURCE_REMOTE);

  await namespace.register({
    id: 'electron-path-defaults',
    category: 'LANGUAGE',
    name: 'Path defaults',
    path: '/tmp/defaults.gguf',
  });
  assert.equal(urlRequests[1]?.source, ProtoModelSource.MODEL_SOURCE_LOCAL);

  await namespace.register({
    id: 'electron-multi-defaults',
    category: 'LANGUAGE',
    name: 'Multi defaults',
    files: [{ url: 'https://example.invalid/defaults.gguf', as: 'defaults.gguf' }],
  });
  assert.equal(multiRequests[0]?.downloadSizeBytes, undefined);
  assert.equal(multiRequests[0]?.contextLength, undefined);
  assert.equal(multiRequests[0]?.source, undefined);
  assert.equal(multiRequests[0]?.description, undefined);
  const readBack = await namespace.get('electron-multi-defaults');
  assert.equal(readBack?.downloadSizeBytes, 0);
  assert.equal(readBack?.contextLength, 0);
  assert.equal(readBack?.source, undefined);
  assert.equal(readBack?.description, undefined);
});

test('register multi-file uses default proto category when caller omits metadata', async () => {
  const { namespace, multiRequests } = createFakeNamespace();
  await namespace.register({
    id: 'electron-multi-category',
    category: 'VISION',
    name: 'Vision multi',
    files: [{ url: 'https://example.invalid/model.gguf', as: 'model.gguf' }],
  });
  assert.equal(multiRequests[0]?.category, ProtoModelCategory.MODEL_CATEGORY_VISION);
});

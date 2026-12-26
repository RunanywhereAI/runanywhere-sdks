import { afterEach, beforeEach, describe, expect, it } from 'vitest';
import {
  InferenceFramework,
  ModelCategory,
  ModelInfo as ModelInfoCodec,
  ModelSource,
} from '@runanywhere/proto-ts/model_types';
import {
  ModelRegistryAdapter,
  type ModelRegistryModule,
} from '../../../../../src/Adapters/ModelRegistryAdapter.js';
import { RAC_ERROR_NOT_FOUND } from '../../../../../src/Foundation/RACErrors.js';
import { SDKException } from '../../../../../src/Foundation/SDKException.js';
import { models } from '../../../../../src/Public/API/Namespaces/models.js';

function createRegistryModule(): ModelRegistryModule {
  const memory = new ArrayBuffer(16 * 1024);
  const heapU8 = new Uint8Array(memory);
  const heapU32 = new Uint32Array(memory);
  const encoder = new TextEncoder();
  const decoder = new TextDecoder();
  const rows = new Map<string, ReturnType<typeof ModelInfoCodec.decode>>();
  const liveAllocations = new Set<number>();
  let nextPtr = 256;

  const malloc = (size: number): number => {
    const ptr = nextPtr;
    nextPtr += Math.max(8, (size + 7) & ~7);
    liveAllocations.add(ptr);
    return ptr;
  };
  const readString = (ptr: number): string => {
    let end = ptr;
    while (end < heapU8.length && heapU8[end] !== 0) end += 1;
    return decoder.decode(heapU8.subarray(ptr, end));
  };
  const writeBytes = (bytes: Uint8Array, outBytesPtr: number, outSizePtr: number): void => {
    const resultPtr = malloc(bytes.byteLength);
    heapU8.set(bytes, resultPtr);
    heapU32[outBytesPtr >>> 2] = resultPtr;
    heapU32[outSizePtr >>> 2] = bytes.byteLength;
  };

  const module: ModelRegistryModule = {
    HEAPU8: heapU8,
    HEAPU32: heapU32,
    _malloc: malloc,
    _free: (ptr) => {
      if (!liveAllocations.delete(ptr)) throw new Error(`Double or foreign free at ${ptr}`);
    },
    lengthBytesUTF8: (value) => encoder.encode(value).length,
    stringToUTF8: (value, ptr, maxBytes) => {
      const bytes = encoder.encode(value).subarray(0, Math.max(0, maxBytes - 1));
      heapU8.set(bytes, ptr);
      heapU8[ptr + bytes.length] = 0;
    },
    _rac_get_model_registry: () => 1,
    _rac_model_registry_refresh_proto: () => 0,
    _rac_model_registry_register_proto: (_registry, protoPtr, protoSize) => {
      const model = ModelInfoCodec.decode(heapU8.slice(protoPtr, protoPtr + protoSize));
      rows.set(model.id, model);
      return 0;
    },
    _rac_model_registry_update_proto: () => 0,
    _rac_model_registry_update_download_status: () => 0,
    _rac_model_registry_get_proto: (_registry, modelIdPtr, outBytesPtr, outSizePtr) => {
      const model = rows.get(readString(modelIdPtr));
      if (!model) return RAC_ERROR_NOT_FOUND;
      writeBytes(ModelInfoCodec.encode(model).finish(), outBytesPtr, outSizePtr);
      return 0;
    },
    _rac_model_registry_list_proto: () => 0,
    _rac_model_registry_query_proto: () => 0,
    _rac_model_registry_list_downloaded_proto: () => 0,
    _rac_model_registry_remove_proto: () => 0,
    _rac_model_registry_import_proto: () => 0,
    _rac_model_registry_proto_free: (ptr) => {
      if (ptr) module._free?.(ptr);
    },
  };
  return module;
}

const base = {
  name: 'Web metadata fixture',
  framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
  category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
  sizeBytes: 1234,
  contextLength: 4096,
  source: ModelSource.MODEL_SOURCE_LOCAL,
  description: 'Web metadata fixture',
} as const;
const expectedMetadata = {
  downloadSizeBytes: 1234,
  contextLength: 4096,
  source: ModelSource.MODEL_SOURCE_LOCAL,
  metadata: { description: 'Web metadata fixture' },
};

describe('models.register metadata', () => {
  beforeEach(() => {
    ModelRegistryAdapter.clearDefaultModule();
  });
  afterEach(() => {
    ModelRegistryAdapter.clearDefaultModule();
  });

  it('round-trips metadata for url, archive, and multi-file registrations', () => {
    ModelRegistryAdapter.setDefaultModule(createRegistryModule());
    const cases = [
      {
        id: 'web-url',
        registration: { ...base, id: 'web-url', url: 'https://example.invalid/web-url.gguf' },
      },
      {
        id: 'web-archive',
        registration: {
          ...base,
          id: 'web-archive',
          url: 'https://example.invalid/web-archive.tar.gz',
          archive: 'tarGz' as const,
        },
      },
      {
        id: 'web-multi',
        registration: {
          ...base,
          id: 'web-multi',
          files: [
            {
              url: 'https://example.invalid/model.gguf',
              filename: 'model.gguf',
              role: 'primary' as const,
            },
            {
              url: 'https://example.invalid/mmproj.gguf',
              filename: 'mmproj.gguf',
              role: 'companion' as const,
            },
          ],
        },
      },
    ];

    for (const { id, registration } of cases) {
      const registered = models.register(registration);
      expect(registered).toMatchObject({ id, ...expectedMetadata });
      expect(models.get(id)).toMatchObject({ id, ...expectedMetadata });
    }
  });

  it('keeps defaults when metadata is omitted', () => {
    ModelRegistryAdapter.setDefaultModule(createRegistryModule());
    const registered = models.register({
      id: 'web-defaults',
      name: 'Web defaults',
      framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
      category: ModelCategory.MODEL_CATEGORY_LANGUAGE,
      url: 'https://example.invalid/web-defaults.gguf',
      // Keep context length explicit so the builder does not probe commons WASM.
      contextLength: 0,
    });
    expect(registered.source).toBe(ModelSource.MODEL_SOURCE_REMOTE);
    expect(registered.downloadSizeBytes).toBe(0);
    expect(registered.metadata?.description ?? '').toBe('');
    expect(models.get('web-defaults')).toMatchObject({
      source: ModelSource.MODEL_SOURCE_REMOTE,
      downloadSizeBytes: 0,
    });
  });

  it('rejects an invalid source before touching the registry', () => {
    ModelRegistryAdapter.setDefaultModule(createRegistryModule());
    expect(() =>
      models.register({
        ...base,
        id: 'web-invalid-source',
        url: 'https://example.invalid/web-invalid-source.gguf',
        source: 999 as ModelSource,
      }),
    ).toThrow(SDKException);
    expect(models.get('web-invalid-source')).toBeNull();
  });
});

/** Registration metadata must survive encoding and registry read-back. */
import {
  ArchiveStructure,
  InferenceFramework,
  ModelCategory,
  ModelFileRole,
  ModelInfo,
  ModelSource,
  RegisterModelFromUrlRequest,
  RegisterMultiFileModelRequest,
} from '@runanywhere/proto-ts/model_types';
import { requireNativeModule } from '../../src/native';
import { bytesToArrayBuffer } from '../../src/services/ProtoBytes';
import { models } from '../../src/Public/Api/Models';
import {
  registerArchiveModel,
  registerMultiFileModel,
} from '../../src/Public/Extensions/Models/RunAnywhere+ModelRegistry';

jest.mock('../../src/native', () => {
  const native = {
    registerModelFromUrlProto: jest.fn(),
    registerMultiFileModelProto: jest.fn(),
    registerModelProto: jest.fn(),
    getModelInfoProto: jest.fn(),
    inferModelFileRole: jest.fn(),
  };
  return {
    requireNativeModule: () => native,
    isNativeModuleAvailable: () => true,
  };
});
jest.mock('../../src/Foundation/Initialization/InitializedGuard', () => ({
  requireInitialized: jest.fn(),
  isSDKInitialized: () => true,
}));
jest.mock('../../src/Foundation/Initialization/ServicesReadyGuard', () => ({
  ensureServicesReady: jest.fn(),
  ensureServicesReadyOrIgnore: jest.fn(),
}));

const native = jest.mocked(requireNativeModule());
const identity = {
  id: 'metadata-regression',
  name: 'Metadata regression',
  framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
  modality: ModelCategory.MODEL_CATEGORY_LANGUAGE,
};
const metadata = {
  memoryRequirement: 2_000_000,
  downloadSize: 1_000_000,
  contextLength: 4096,
  source: ModelSource.MODEL_SOURCE_LOCAL,
  description: 'Caller supplied model metadata',
  supportsThinking: true,
  supportsLora: true,
};
const files = [
  {
    url: 'https://example.com/model.gguf',
    filename: 'model.gguf',
    isRequired: true,
    role: ModelFileRole.MODEL_FILE_ROLE_PRIMARY_MODEL,
  },
];
const savedModels = new Map<string, ModelInfo>();

function encodeModel(model: ModelInfo): ArrayBuffer {
  return bytesToArrayBuffer(ModelInfo.encode(model).finish());
}

function saveModel(model: ModelInfo): ArrayBuffer {
  savedModels.set(model.id, model);
  return encodeModel(model);
}

beforeEach(() => {
  jest.clearAllMocks();
  savedModels.clear();
  native.registerModelFromUrlProto.mockImplementation(async (buffer: ArrayBuffer) => {
    const request = RegisterModelFromUrlRequest.decode(new Uint8Array(buffer));
    return saveModel(
      ModelInfo.fromPartial({
        id: request.id ?? 'derived-id',
        name: request.name,
        framework: request.framework,
        category: request.category,
        downloadUrl: request.url,
        downloadSizeBytes: request.downloadSizeBytes,
        contextLength: request.contextLength,
        source: request.source,
        ...(request.description !== undefined
          ? { metadata: { description: request.description } }
          : {}),
      })
    );
  });
  native.registerMultiFileModelProto.mockImplementation(async (buffer: ArrayBuffer) => {
    const request = RegisterMultiFileModelRequest.decode(new Uint8Array(buffer));
    return saveModel(
      ModelInfo.fromPartial({
        id: request.id,
        name: request.name,
        framework: request.framework,
        category: request.category,
        downloadSizeBytes: request.downloadSizeBytes,
        contextLength: request.contextLength,
        source: request.source,
        ...(request.description !== undefined
          ? { metadata: { description: request.description } }
          : {}),
      })
    );
  });
  native.registerModelProto.mockImplementation(async (buffer: ArrayBuffer) => {
    saveModel(ModelInfo.decode(new Uint8Array(buffer)));
    return true;
  });
  native.getModelInfoProto.mockImplementation(async (id: string) => {
    const model = savedModels.get(id);
    return model ? encodeModel(model) : new ArrayBuffer(0);
  });
});

describe('registration metadata', () => {
  it('encodes all multi-file metadata into the actual proto request', async () => {
    await registerMultiFileModel({ ...identity, ...metadata, files });
    const [buffer] = native.registerMultiFileModelProto.mock.calls[0]!;
    const request = RegisterMultiFileModelRequest.decode(
      new Uint8Array(buffer)
    );
    expect(request).toMatchObject({
      memoryRequiredBytes: metadata.memoryRequirement,
      downloadSizeBytes: metadata.downloadSize,
      contextLength: metadata.contextLength,
      source: metadata.source,
      description: metadata.description,
      supportsThinking: true,
      supportsLora: true,
      files: [{ role: files[0]!.role, isOptional: false }],
    });
  });

  it('preserves explicitly false multi-file capability flags', async () => {
    await registerMultiFileModel({
      ...identity,
      files,
      supportsThinking: false,
      supportsLora: false,
    });
    const [buffer] = native.registerMultiFileModelProto.mock.calls[0]!;
    const request = RegisterMultiFileModelRequest.decode(
      new Uint8Array(buffer)
    );
    expect(request.supportsThinking).toBe(false);
    expect(request.supportsLora).toBe(false);
  });

  it('leaves omitted multi-file metadata unset', async () => {
    await registerMultiFileModel({ ...identity, files });
    const [buffer] = native.registerMultiFileModelProto.mock.calls[0]!;
    const request = RegisterMultiFileModelRequest.decode(
      new Uint8Array(buffer)
    );
    expect(request.contextLength).toBeUndefined();
    expect(request.source).toBeUndefined();
    expect(request.description).toBeUndefined();
    expect(request.supportsThinking).toBeUndefined();
    expect(request.supportsLora).toBeUndefined();
  });

  it('encodes metadata on an explicitly laid out archive', async () => {
    const registered = await registerArchiveModel({
      ...identity,
      ...metadata,
      url: 'https://example.com/model.zip',
      structure: ArchiveStructure.ARCHIVE_STRUCTURE_DIRECTORY_BASED,
    });
    const [buffer] = native.registerModelProto.mock.calls[0]!;
    const model = ModelInfo.decode(new Uint8Array(buffer));
    expect(model).toMatchObject({
      memoryRequiredBytes: metadata.memoryRequirement,
      downloadSizeBytes: metadata.downloadSize,
      contextLength: metadata.contextLength,
      source: metadata.source,
      metadata: { description: metadata.description },
      supportsThinking: true,
      supportsLora: true,
    });
    expect(registered).toEqual(model);
  });

  it('keeps remote as the archive source when none is supplied', async () => {
    const model = await registerArchiveModel({
      ...identity,
      url: 'https://example.com/model.zip',
      structure: ArchiveStructure.ARCHIVE_STRUCTURE_DIRECTORY_BASED,
    });
    expect(model.source).toBe(ModelSource.MODEL_SOURCE_REMOTE);
  });

  it('leaves omitted single-file metadata unset', async () => {
    await models.register({
      ...identity,
      category: identity.modality,
      url: 'https://example.com/omitted.gguf',
    });
    const [buffer] = native.registerModelFromUrlProto.mock.calls[0]!;
    const request = RegisterModelFromUrlRequest.decode(new Uint8Array(buffer));
    expect(request.downloadSizeBytes).toBeUndefined();
    expect(request.contextLength).toBeUndefined();
    expect(request.source).toBeUndefined();
    expect(request.description).toBeUndefined();
  });

  it('round-trips explicit metadata for url, archive, and multi-file registrations', async () => {
    const expected = {
      downloadSizeBytes: metadata.downloadSize,
      contextLength: metadata.contextLength,
      source: metadata.source,
      metadata: { description: metadata.description },
    };
    const fields = {
      downloadSizeBytes: metadata.downloadSize,
      contextLength: metadata.contextLength,
      source: metadata.source,
      description: metadata.description,
      supportsThinking: metadata.supportsThinking,
      supportsLora: metadata.supportsLora,
    };
    const shapes = [
      {
        id: 'roundtrip-url',
        registration: {
          ...identity,
          id: 'roundtrip-url',
          category: identity.modality,
          url: 'https://example.com/roundtrip.gguf',
          ...fields,
        },
      },
      {
        id: 'roundtrip-archive',
        registration: {
          ...identity,
          id: 'roundtrip-archive',
          category: identity.modality,
          archiveUrl: 'https://example.com/roundtrip.zip',
          archiveLayout: 'directory' as const,
          ...fields,
        },
      },
      {
        id: 'roundtrip-multi',
        registration: {
          ...identity,
          id: 'roundtrip-multi',
          category: identity.modality,
          files,
          ...fields,
        },
      },
    ];

    for (const shape of shapes) {
      const registered = await models.register(shape.registration);
      expect(registered).toMatchObject({ id: shape.id, ...expected });
      expect(await models.get(shape.id)).toMatchObject({ id: shape.id, ...expected });
    }
  });
});

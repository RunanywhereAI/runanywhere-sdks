/**
 * The native RAG cancel stops whichever query is running, so closing a stream
 * may only call it while that stream's own query is in flight.
 */

const mockNative = {
  ragQueryStreamProto: jest.fn<
    Promise<void>,
    [ArrayBuffer, (eventBytes: ArrayBuffer) => void]
  >(),
  ragCancelProto: jest.fn<Promise<ArrayBuffer>, []>(),
};

jest.mock('../../../../src/Public/Api/Bridge', () => ({
  ...jest.requireActual('../../../../src/Public/Api/Bridge'),
  preflight: jest.fn(() => Promise.resolve(mockNative)),
}));

jest.mock('../../../../src/Public/Api/Models', () => ({
  ensureModelLoaded: jest.fn(() => Promise.resolve()),
}));

jest.mock('../../../../src/Public/Extensions/RAG/RunAnywhere+RAG', () => ({
  ragCreatePipeline: jest.fn(() => Promise.resolve()),
  ragDestroyPipeline: jest.fn(() => Promise.resolve()),
}));

jest.mock('react-native', () => ({
  Platform: { OS: 'ios' },
  PermissionsAndroid: { PERMISSIONS: {}, RESULTS: {} },
}));

jest.mock('../../../../src/native', () => ({
  isNativeModuleAvailable: jest.fn(() => true),
  requireNativeModule: jest.fn(() => mockNative),
}));

import { rag } from '../../../../src/Public/Api/Rag';
import type { RagQueryOptions, RagSession } from '../../../../src/Public/Api/Types';

describe('rag session queryStream cancel', () => {
  let session: RagSession;

  beforeEach(async () => {
    mockNative.ragQueryStreamProto.mockReset();
    mockNative.ragCancelProto.mockReset().mockResolvedValue(new ArrayBuffer(0));
    session = await rag.open({ embeddingModel: { id: 'minilm' } });
  });

  afterEach(async () => {
    await session.close();
  });

  it('does not cancel when the options were refused', async () => {
    const options = {
      retrieval: { vectorStore: 'pgvector' },
    } as unknown as RagQueryOptions;
    const readAndClose = async (): Promise<void> => {
      const iterator = session.queryStream('q', options)[Symbol.asyncIterator]();
      try {
        await iterator.next();
      } finally {
        await iterator.return?.();
      }
    };

    await expect(readAndClose()).rejects.toThrow(/vectorStore/);

    expect(mockNative.ragQueryStreamProto).not.toHaveBeenCalled();
    expect(mockNative.ragCancelProto).not.toHaveBeenCalled();
  });

  it('does not cancel once its own query has ended', async () => {
    mockNative.ragQueryStreamProto.mockResolvedValue(undefined);
    const iterator = session.queryStream('q')[Symbol.asyncIterator]();

    expect((await iterator.next()).done).toBe(true);
    await iterator.return?.();

    expect(mockNative.ragCancelProto).not.toHaveBeenCalled();
  });

  it('cancels a query that is still running', async () => {
    let started!: () => void;
    const running = new Promise<void>((resolve) => {
      started = resolve;
    });
    mockNative.ragQueryStreamProto.mockImplementation(() => {
      started();
      return new Promise<void>(() => undefined);
    });
    const iterator = session.queryStream('q')[Symbol.asyncIterator]();

    const pending = iterator.next();
    await running;
    await iterator.return?.();

    expect(mockNative.ragCancelProto).toHaveBeenCalledTimes(1);
    expect((await pending).done).toBe(true);
  });
});

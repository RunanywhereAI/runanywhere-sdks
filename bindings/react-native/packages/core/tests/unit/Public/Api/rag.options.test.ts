jest.mock('../../../../src/Public/Api/Models', () => ({
  ensureModelLoaded: jest.fn(),
}));

jest.mock('../../../../src/Public/Api/Bridge', () => ({
  encode: jest.requireActual('../../../../src/services/ProtoWire').encodeProtoMessage,
  preflight: jest.fn(),
}));

jest.mock('../../../../src/Public/Extensions/RAG/RunAnywhere+RAG', () => ({
  ragCreatePipeline: jest.fn(),
  ragDestroyPipeline: jest.fn(),
  ragQuery: jest.fn(),
}));

import { RAGQueryOptions, VectorStore } from '@runanywhere/proto-ts/rag';
import { SDKException } from '../../../../src/Foundation/Errors/SDKException';
import { preflight } from '../../../../src/Public/Api/Bridge';
import { rag } from '../../../../src/Public/Api/Rag';
import type { RagSession, RagVectorStore } from '../../../../src/Public/Api/Types';
import { ragQuery } from '../../../../src/Public/Extensions/RAG/RunAnywhere+RAG';

describe('RAG vectorStore validation', () => {
  let session: RagSession;
  const options = { retrieval: { vectorStore: 'unknown' as RagVectorStore } };
  const invalidConfiguration = expect.objectContaining({
    constructor: SDKException,
    code: SDKException.invalidConfiguration('vectorStore').code,
  });

  beforeAll(async () => {
    session = await rag.open({ embeddingModel: { id: 'all-minilm' } });
  });

  afterAll(async () => {
    await session.close();
  });

  it('throws synchronously for an unknown vectorStore in queryStream', () => {
    expect(() => session.queryStream('question', options)).toThrow(
      invalidConfiguration
    );
    expect(preflight).not.toHaveBeenCalled();
  });

  it('rejects an unknown vectorStore in query', async () => {
    await expect(session.query('question', options)).rejects.toEqual(
      invalidConfiguration
    );
    expect(ragQuery).not.toHaveBeenCalled();
  });

  it('starts a valid queryStream on the first iteration', async () => {
    const ragQueryStreamProto = jest.fn().mockResolvedValue(undefined);
    (preflight as jest.Mock).mockResolvedValueOnce({ ragQueryStreamProto });

    const stream = session.queryStream('question', {
      retrieval: { vectorStore: 'usearch' },
    });
    const iterator = stream[Symbol.asyncIterator]();
    expect(preflight).not.toHaveBeenCalled();
    expect(ragQueryStreamProto).not.toHaveBeenCalled();

    await expect(iterator.next()).resolves.toMatchObject({ done: true });
    expect(preflight).toHaveBeenCalledTimes(1);
    expect(ragQueryStreamProto).toHaveBeenCalledTimes(1);
    const [bytes, onEvent] = ragQueryStreamProto.mock.calls[0];
    expect(onEvent).toEqual(expect.any(Function));
    expect(RAGQueryOptions.decode(new Uint8Array(bytes))).toMatchObject({
      query: 'question',
      retrieval: { vectorStore: VectorStore.VECTOR_STORE_USEARCH },
    });
  });
});

jest.mock('../../../../src/Public/Api/Models', () => ({
  ensureModelLoaded: jest.fn(),
}));

jest.mock('../../../../src/Public/Api/Bridge', () => ({
  preflight: jest.fn(),
}));

jest.mock('../../../../src/Public/Extensions/RAG/RunAnywhere+RAG', () => ({
  ragCreatePipeline: jest.fn(),
  ragDestroyPipeline: jest.fn(),
  ragQuery: jest.fn(),
}));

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

  it('keeps a valid queryStream lazy until iteration', () => {
    session.queryStream('question', { retrieval: { vectorStore: 'usearch' } });
    expect(preflight).not.toHaveBeenCalled();
  });
});

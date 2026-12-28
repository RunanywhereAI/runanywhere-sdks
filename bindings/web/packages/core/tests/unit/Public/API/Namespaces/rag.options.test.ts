import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { VectorStore } from '@runanywhere/proto-ts/rag';

const ragCreatePipeline = vi.fn();
const ragQuery = vi.fn();
const ragQueryStream = vi.fn();
const ragSearch = vi.fn();

vi.mock('../../../../../src/Public/API/Runtime/Prerequisites', () => ({
  ensureReady: vi.fn(async () => undefined),
}));
vi.mock('../../../../../src/Public/Extensions/RunAnywhere+RAG', () => ({
  ragClearDocuments: vi.fn(async () => undefined),
  ragCreatePipeline: (...args: unknown[]) => ragCreatePipeline(...args),
  ragDestroyPipeline: vi.fn(async () => undefined),
  ragGetStatistics: vi.fn(async () => ({})),
  ragIngestDocument: vi.fn(async () => undefined),
  ragQuery: (...args: unknown[]) => ragQuery(...args),
  ragQueryStream: (...args: unknown[]) => ragQueryStream(...args),
  ragSearch: (...args: unknown[]) => ragSearch(...args),
}));

import { rag, type RagSession } from '../../../../../src/Public/API/Namespaces/rag';

// Plain-JS callers are not held to the `'usearch'` literal type, so an unknown
// store must be rejected by name instead of being dropped before the provider's
// own guard can see it (#1094).
describe('rag session option validation', () => {
  let session: RagSession;

  beforeEach(async () => {
    ragCreatePipeline.mockReset();
    ragCreatePipeline.mockResolvedValue(undefined);
    ragQuery.mockReset();
    ragQueryStream.mockReset();
    ragSearch.mockReset();
    ragSearch.mockResolvedValue([]);
    ragQuery.mockResolvedValue({ answer: 'ok', retrievedChunks: [], contextUsed: '' });
    session = await rag.open({ id: 'all-minilm-l6-v2' } as never, { id: 'lfm2-350m' } as never);
  });

  afterEach(async () => {
    await session.close();
  });

  it('rejects an unknown vectorStore on query before anything is sent', async () => {
    await expect(
      session.query('q', { retrieval: { vectorStore: 'pgvector' as never } }),
    ).rejects.toThrow(/vectorStore.*pgvector/);
    expect(ragQuery).not.toHaveBeenCalled();
  });

  it('rejects an unknown vectorStore from the queryStream call itself', () => {
    expect(() => session.queryStream('q', { retrieval: { vectorStore: 'pgvector' as never } }))
      .toThrow(/vectorStore.*pgvector/);
    expect(ragQueryStream).not.toHaveBeenCalled();
  });

  it("forwards 'usearch' as VECTOR_STORE_USEARCH", async () => {
    await session.query('q', { retrieval: { vectorStore: 'usearch' } });
    expect(ragQuery.mock.calls[0]![1].retrieval.vectorStore).toBe(VectorStore.VECTOR_STORE_USEARCH);
  });

  it.each([-1, 1.5, Number.NaN, Number.POSITIVE_INFINITY, 2 ** 31])(
    'rejects invalid topK (%s) on query, queryStream, and search (#1647)',
    async (badTopK) => {
      await expect(
        session.query('q', { retrieval: { topK: badTopK } }),
      ).rejects.toThrow(/topK/);
      expect(ragQuery).not.toHaveBeenCalled();

      expect(() => session.queryStream('q', { retrieval: { topK: badTopK } }))
        .toThrow(/topK/);
      expect(ragQueryStream).not.toHaveBeenCalled();

      await expect(session.search('q', badTopK)).rejects.toThrow(/topK/);
      expect(ragSearch).not.toHaveBeenCalled();
    },
  );

  it('allows topK: 0 on query, queryStream, and search as the session-default sentinel (#1647)', async () => {
    await session.query('q', { retrieval: { topK: 0 } });
    expect(ragQuery.mock.calls[0]![1].retrieval.topK).toBe(0);

    expect(() => session.queryStream('q', { retrieval: { topK: 0 } })).not.toThrow();

    await session.search('q', 0);
    expect(ragSearch).toHaveBeenCalledWith('q', 0);
  });

  it.each([Number.NaN, -0.1, 1.1, Number.POSITIVE_INFINITY, Number.NEGATIVE_INFINITY])(
    'rejects invalid similarityThreshold (%s) on query and queryStream (#1647)',
    async (badThreshold) => {
      await expect(
        session.query('q', { retrieval: { similarityThreshold: badThreshold } }),
      ).rejects.toThrow(/similarityThreshold/);
      expect(ragQuery).not.toHaveBeenCalled();

      expect(() => session.queryStream('q', { retrieval: { similarityThreshold: badThreshold } }))
        .toThrow(/similarityThreshold/);
      expect(ragQueryStream).not.toHaveBeenCalled();
    },
  );

  it('rejects invalid RagConfig topK and similarityThreshold on rag.open (#1647)', async () => {
    await session.close();
    ragCreatePipeline.mockClear();

    await expect(
      rag.open({ id: 'all-minilm-l6-v2' } as never, { id: 'lfm2-350m' } as never, { topK: 0 }),
    ).rejects.toThrow(/topK/);
    await expect(
      rag.open({ id: 'all-minilm-l6-v2' } as never, { id: 'lfm2-350m' } as never, { topK: -1 }),
    ).rejects.toThrow(/topK/);
    await expect(
      rag.open({ id: 'all-minilm-l6-v2' } as never, { id: 'lfm2-350m' } as never, { topK: 1.5 }),
    ).rejects.toThrow(/topK/);
    await expect(
      rag.open({ id: 'all-minilm-l6-v2' } as never, { id: 'lfm2-350m' } as never, { similarityThreshold: Number.NaN }),
    ).rejects.toThrow(/similarityThreshold/);
    await expect(
      rag.open({ id: 'all-minilm-l6-v2' } as never, { id: 'lfm2-350m' } as never, { similarityThreshold: 1.5 }),
    ).rejects.toThrow(/similarityThreshold/);
    expect(ragCreatePipeline).not.toHaveBeenCalled();
  });
});

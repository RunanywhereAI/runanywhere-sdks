/**
 * `RunAnywhere.rag` — retrieval-augmented sessions over an ingested corpus.
 */

import { RAGStreamEventKind, VectorStore } from '@runanywhere/proto-ts/rag';
import type { RAGQueryOverrides } from '../../Extensions/RunAnywhere+RAG.js';
import { SDKException } from '../../../Foundation/SDKException.js';
import {
  ragClearDocuments,
  ragCreatePipeline,
  ragDestroyPipeline,
  ragGetStatistics,
  ragIngestDocument,
  ragQuery,
  ragQueryStream,
  ragSearch,
} from '../../Extensions/RunAnywhere+RAG.js';
import type { ModelRef, RagDocument } from '../Inputs.js';
import type { LlmOptions, RagConfig, RagQueryOptions } from '../Options.js';
import type { RagEvent } from '../Events.js';
import type { Match, RagResult, RagStats } from '../Results.js';
import { optionDefaults } from '../Options.js';
import { toMatch, toProtoLlmOptions, toRagResult, toRagStats } from '../Mapping.js';
import { ensureReady } from '../Runtime/Prerequisites.js';

/** A live corpus with its own retrieval index and optional answer model. */
export interface RagSession {
  /** Index one document or a batch of documents. */
  ingest(document: RagDocument): Promise<void>;
  ingest(documents: readonly RagDocument[]): Promise<void>;
  /** Retrieve matching chunks without generating an answer. */
  search(query: string, topK?: number): Promise<Match[]>;
  /** Answer a question grounded in the corpus. */
  query(question: string, options?: RagQueryOptions): Promise<RagResult>;
  /** Answer a question, emitting `retrieved`, `textDelta`, and `completed`/`failed`. */
  queryStream(question: string, options?: RagQueryOptions): AsyncIterable<RagEvent>;
  /** Document, chunk, and index-size counters. */
  stats(): Promise<RagStats>;
  /** Drop every indexed document, keeping the session open. */
  clear(): Promise<void>;
  /** Tear the session down and release its index. */
  close(): Promise<void>;
}

// The Web RAG pipeline is a process-wide singleton in commons and in the
// TypeScript vector index, so only one session can be open at a time.
let openSession: RagSession | null = null;

function requireOpen(session: RagSession, verb: string): void {
  if (openSession !== session) {
    throw SDKException.invalidState(`This RAG session is closed; ${verb} is unavailable.`);
  }
}

function isRagQueryOptions(
  options: RagQueryOptions | LlmOptions,
): options is RagQueryOptions {
  return 'retrieval' in options || 'generation' in options;
}

const INT32_MAX = 2 ** 31 - 1;
const INT32_MIN = -(2 ** 31);

function assertValidTopK(
  topK: number | undefined,
  field: string,
  minTopK: 0 | 1 = 0,
): void {
  if (topK !== undefined && (!Number.isInteger(topK) || topK < minTopK || topK > INT32_MAX)) {
    throw SDKException.invalidConfiguration(
      `${field} must be an int32 integer >= ${minTopK}; got ${String(topK)}`,
    );
  }
}

function assertValidSimilarityThreshold(
  threshold: number | undefined,
  field: string,
): void {
  if (threshold !== undefined && (!Number.isFinite(threshold) || threshold < 0 || threshold > 1)) {
    throw SDKException.invalidConfiguration(
      `${field} must be a finite number within 0..1; got ${String(threshold)}`,
    );
  }
}

/**
 * Normalize a `query`/`queryStream` call's options into the provider's
 * override shape. `LlmOptions` is accepted directly as a deprecated v3
 * adapter — equivalent to `RagQueryOptions({ generation: options })`.
 */
function normalizeQueryOptions(options?: RagQueryOptions | LlmOptions): RAGQueryOverrides {
  if (!options) return {};
  if (isRagQueryOptions(options)) {
    const vectorStore: unknown = options.retrieval?.vectorStore;
    if (vectorStore !== undefined && vectorStore !== 'usearch') {
      throw SDKException.invalidConfiguration(
        `RagRetrievalOptions.vectorStore must be 'usearch' (the only on-device store); got ${String(vectorStore)}`,
      );
    }
    assertValidTopK(options.retrieval?.topK, 'RagRetrievalOptions.topK');
    assertValidSimilarityThreshold(
      options.retrieval?.similarityThreshold,
      'RagRetrievalOptions.similarityThreshold',
    );
    const rrfK = options.retrieval?.rrfK;
    if (rrfK !== undefined && (!Number.isInteger(rrfK) || rrfK < INT32_MIN || rrfK > INT32_MAX)) {
      throw SDKException.invalidConfiguration(
        `RagRetrievalOptions.rrfK must be an int32 integer; got ${String(rrfK)}`,
      );
    }
    return {
      retrieval: {
        topK: options.retrieval?.topK,
        scoreThreshold: options.retrieval?.similarityThreshold,
        enableMultiQuery: false,
        bm25K1: options.retrieval?.bm25K1,
        bm25B: options.retrieval?.bm25B,
        rrfK: options.retrieval?.rrfK,
        vectorStore: vectorStore === 'usearch' ? VectorStore.VECTOR_STORE_USEARCH : undefined,
      },
      generation: options.generation ? toProtoLlmOptions(options.generation) : undefined,
    };
  }
  return { generation: toProtoLlmOptions(options) };
}

function toProtoConfig(
  embeddingModel: ModelRef,
  llmModel: ModelRef | undefined,
  config: RagConfig | undefined,
) {
  assertValidTopK(config?.topK, 'RagConfig.topK', 1);
  assertValidSimilarityThreshold(config?.similarityThreshold, 'RagConfig.similarityThreshold');
  const defaults = optionDefaults.rag();
  // `RAGConfiguration.indexPath`/`.persistIndex` were deleted outright
  // (idl/rag.proto) with no replacement -- the RAG index is in-memory only
  // now. `RagConfig.persistPath` is kept on the public option bag for API
  // stability (Swift parity: Options.swift's RagConfig.persistPath doc
  // comment) but has no effect on the built proto.
  return {
    embeddingModelId: embeddingModel.id,
    llmModelId: llmModel?.id ?? '',
    topK: config?.topK ?? defaults.topK,
    chunkSize: config?.chunkSize ?? defaults.chunkSize,
    chunkOverlap: config?.chunkOverlap ?? defaults.chunkOverlap,
    scoreThreshold: config?.similarityThreshold ?? defaults.scoreThreshold,
    rerankResults: defaults.rerankResults,
  };
}

function createSession(): RagSession {
  const session: RagSession = {
    async ingest(input: RagDocument | readonly RagDocument[]): Promise<void> {
      requireOpen(session, 'ingest');
      const documents = Array.isArray(input) ? input : [input as RagDocument];
      for (const document of documents) {
        await ragIngestDocument({
          id: document.name ?? '',
          text: document.text,
          metadata: document.metadata ?? {},
        });
      }
    },

    async search(query: string, topK?: number): Promise<Match[]> {
      requireOpen(session, 'search');
      assertValidTopK(topK, 'topK');
      return (await ragSearch(query, topK)).map(toMatch);
    },

    /**
     * @param options `RagQueryOptions`, or (deprecated) `LlmOptions` used
     *   directly as the generation config.
     */
    async query(question: string, options?: RagQueryOptions | LlmOptions): Promise<RagResult> {
      requireOpen(session, 'query');
      const result = await ragQuery(question, normalizeQueryOptions(options));
      if (result.error) throw new SDKException(result.error);
      return toRagResult(result);
    },

    /**
     * @param options `RagQueryOptions`, or (deprecated) `LlmOptions` used
     *   directly as the generation config.
     */
    queryStream(question: string, options?: RagQueryOptions | LlmOptions): AsyncIterable<RagEvent> {
      requireOpen(session, 'queryStream');
      // Validate the options here, like the closed-session check above, so an invalid
      // option throws from this call (as `query` rejects) instead of surfacing from
      // inside the stream after the caller has started iterating.
      const overrides = normalizeQueryOptions(options);
      return (async function* answer(): AsyncGenerator<RagEvent> {
        const events = ragQueryStream(question, overrides);
        let announcedSources = false;
        try {
          for await (const event of events) {
            if (event.error) {
              yield { type: 'failed', error: event.error };
              return;
            }
            if (!announcedSources && event.result?.retrievedChunks.length) {
              announcedSources = true;
              yield { type: 'retrieved', matches: event.result.retrievedChunks.map(toMatch) };
            }
            if (event.token) yield { type: 'textDelta', text: event.token, kind: 'text' };
            if (event.kind === RAGStreamEventKind.RAG_STREAM_EVENT_KIND_COMPLETED && event.result) {
              if (!announcedSources) {
                yield { type: 'retrieved', matches: event.result.retrievedChunks.map(toMatch) };
              }
              yield { type: 'completed', result: toRagResult(event.result) };
            }
          }
        } catch (error) {
          yield { type: 'failed', error: SDKException.fromUnknown(error).proto };
        }
      })();
    },

    async stats(): Promise<RagStats> {
      requireOpen(session, 'stats');
      return toRagStats(await ragGetStatistics());
    },

    async clear(): Promise<void> {
      requireOpen(session, 'clear');
      await ragClearDocuments();
    },

    async close(): Promise<void> {
      if (openSession !== session) return;
      openSession = null;
      await ragDestroyPipeline();
    },
  };
  return session;
}

/** Retrieval-augmented generation over a corpus you ingest. */
export const rag = {
  /**
   * Open a session, loading the embedding model and, when given, the answer model.
   *
   * The Web RAG index is process-wide, so a second session cannot be opened
   * until the first one is closed.
   *
   * @param llmModel Omit for retrieval-only sessions.
   * @throws SDKException when a session is already open or the models cannot be loaded.
   *
   * @example
   * const session = await RunAnywhere.rag.open({ id: 'all-minilm-l6' }, { id: 'qwen3-0.6b' });
   * await session.ingest({ text: 'RunAnywhere runs models on device.' });
   */
  async open(
    embeddingModel: ModelRef,
    llmModel?: ModelRef,
    config?: RagConfig,
  ): Promise<RagSession> {
    if (openSession) {
      throw SDKException.invalidState(
        'A RAG session is already open. Close it before opening another; the Web index is process-wide.',
      );
    }
    const protoConfig = toProtoConfig(embeddingModel, llmModel, config);
    await ensureReady();
    await ragCreatePipeline(protoConfig);
    const session = createSession();
    openSession = session;
    return session;
  },
};

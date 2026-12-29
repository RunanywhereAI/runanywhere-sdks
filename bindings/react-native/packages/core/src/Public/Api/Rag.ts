/**
 * `RunAnywhere.rag` — retrieval sessions with optional grounded generation.
 */

import { ModelCategory } from '@runanywhere/proto-ts/model_types';
import {
  RAGDocument,
  RAGQueryOptions,
  RAGResult,
  RAGSearchRequest,
  RAGStreamEvent,
  RAGStreamEventKind,
  VectorStore,
} from '@runanywhere/proto-ts/rag';

import { SDKException } from '../../Foundation/Errors/SDKException';
import {
  ragClearDocuments,
  ragCreatePipeline,
  ragDestroyPipeline,
  ragGetStatistics,
  ragIngest,
  ragQuery,
  ragSearch,
} from '../Extensions/RAG/RunAnywhere+RAG';
import { decodeEvent, encode, preflight } from './Bridge';
import { ensureModelLoaded } from './Models';
import { toLlmOptions, toRagConfiguration } from './Options';
import { toMatch, toRagResult, toRagStats } from './Results';
import { pushStream, type StreamController } from './Stream';
import type {
  Match,
  ModelRef,
  RagConfig,
  RagDocument,
  RagEvent,
  RagQueryOptions,
  RagResult,
  RagSession,
  RagStats,
} from './Types';

/** Arguments for {@link rag.open}. */
export interface RagOpenOptions {
  embeddingModel: ModelRef;
  /** Omit for a retrieval-only session. */
  llmModel?: ModelRef;
  config?: RagConfig;
}

let activeSession: RagSession | null = null;

/**
 * Read a document file into text.
 *
 * @throws SDKException when `react-native-fs` is not installed, since the SDK
 * core has no filesystem of its own.
 */
async function readDocumentFile(path: string): Promise<string> {
  let fs: { readFile(path: string, encoding: string): Promise<string> };
  try {
    fs = require('react-native-fs');
  } catch {
    throw SDKException.notImplemented(
      'RagDocument.filePath needs the optional react-native-fs dependency; pass document text instead'
    );
  }
  return fs.readFile(path, 'utf8');
}

async function toRagDocument(document: RagDocument): Promise<RAGDocument> {
  const text =
    document.text ??
    (document.filePath ? await readDocumentFile(document.filePath) : '');
  if (text.length === 0) {
    throw SDKException.invalidInput('RagDocument carries no text');
  }
  return RAGDocument.fromPartial({
    text,
    ...(document.id ? { id: document.id } : {}),
    ...(document.metadata ? { metadata: document.metadata } : {}),
    ...(document.filePath ? { sourceUri: document.filePath } : {}),
  });
}

/**
 * Build a `RAGQueryOptions`.
 *
 * `question`/flat `retrievalTopK`/`similarityThreshold` are deleted from
 * `RAGQueryOptions` outright: the message now carries `query` plus a nested
 * `retrieval: RAGRetrievalOptions` (`topK`/`scoreThreshold`) and
 * `generation: LLMGenerationOptions`.
 */
function buildQueryOptions(
  question: string,
  options: RagQueryOptions | undefined,
  config: RagConfig | undefined
): RAGQueryOptions {
  const retrievalOverrides = options?.retrieval;
  const vectorStore: unknown = retrievalOverrides?.vectorStore;
  if (vectorStore !== undefined && vectorStore !== 'usearch') {
    // A plain-JS caller can pass any string; dropping it would silently run the default.
    throw SDKException.invalidConfiguration(
      `RagRetrievalOptions.vectorStore must be 'usearch' (the only on-device store); got ${String(vectorStore)}`
    );
  }
  const topK = options?.retrieval?.topK ?? config?.topK;
  const scoreThreshold =
    options?.retrieval?.similarityThreshold ?? config?.similarityThreshold;
  return RAGQueryOptions.fromPartial({
    query: question,
    generation: toLlmOptions(options?.generation),
    retrieval: {
      ...(topK !== undefined ? { topK } : {}),
      ...(scoreThreshold !== undefined ? { scoreThreshold } : {}),
      ...(retrievalOverrides?.bm25K1 !== undefined ? { bm25K1: retrievalOverrides.bm25K1 } : {}),
      ...(retrievalOverrides?.bm25B !== undefined ? { bm25B: retrievalOverrides.bm25B } : {}),
      ...(retrievalOverrides?.rrfK !== undefined ? { rrfK: retrievalOverrides.rrfK } : {}),
      ...(vectorStore === 'usearch' ? { vectorStore: VectorStore.VECTOR_STORE_USEARCH } : {}),
    },
  });
}

/** Settles when every call to the native session so far has ended. */
let lastTurn: Promise<unknown> = Promise.resolve();

/**
 * Runs `call` after the ones before it have ended. The native layer has one
 * session per process and can only cancel whichever query is running, so a
 * call must not overlap another query or a change of session. A turn must not
 * wait for another turn.
 */
function inTurn<T>(call: () => Promise<T>): Promise<T> {
  const turn = lastTurn.then(call);
  lastTurn = turn.catch(() => undefined);
  return turn;
}

function createSession(config: RagConfig | undefined): RagSession {
  let closed = false;

  const requireOpen = (): void => {
    if (closed) {
      throw SDKException.invalidState('This RAG session is closed');
    }
  };

  /** Takes a turn on this session, which may have been closed in the meantime. */
  const onSession = <T>(call: () => Promise<T>): Promise<T> =>
    inTurn(async () => {
      requireOpen();
      return call();
    });

  const session: RagSession = {
    async ingest(document: RagDocument | RagDocument[]): Promise<void> {
      requireOpen();
      const batch = Array.isArray(document) ? document : [document];
      for (const item of batch) {
        const ragDocument = await toRagDocument(item);
        await onSession(() => ragIngest(ragDocument));
      }
    },

    async ingestAll(documents: RagDocument[]): Promise<void> {
      return session.ingest(documents);
    },

    async search(query: string, topK?: number): Promise<Match[]> {
      requireOpen();
      const request = RAGSearchRequest.fromPartial({
        query,
        retrieval: {
          topK: topK ?? config?.topK ?? 0,
        },
      });
      const response = await onSession(() => ragSearch(request));
      if (response.error) {
        throw new SDKException(response.error);
      }
      return response.chunks.map(toMatch);
    },

    async query(question: string, options?: RagQueryOptions): Promise<RagResult> {
      requireOpen();
      const queryOptions = buildQueryOptions(question, options, config);
      return toRagResult(await onSession(() => ragQuery(queryOptions)));
    },

    queryStream(question: string, options?: RagQueryOptions): AsyncIterable<RagEvent> {
      requireOpen();
      let cancel: (() => Promise<unknown>) | null = null;

      const run = async (controller: StreamController<RagEvent>): Promise<void> => {
        if (controller.closed) return;
        const native = await preflight();
        if (controller.closed) return;
        requireOpen();
        const requestBytes = encode(
          buildQueryOptions(question, options, config),
          RAGQueryOptions
        );
        let cancelled: Promise<unknown> | undefined;
        cancel = () => (cancelled ??= native.ragCancelProto().catch(() => undefined));
        try {
          await native.ragQueryStreamProto(requestBytes, (eventBytes: ArrayBuffer) => {
            const event = decodeEvent(eventBytes, RAGStreamEvent);
            switch (event.kind) {
              case RAGStreamEventKind.RAG_STREAM_EVENT_KIND_TOKEN:
                if (event.token.length > 0) {
                  controller.push({
                    type: 'textDelta',
                    text: event.token,
                    kind: 'text',
                  });
                }
                break;
              case RAGStreamEventKind.RAG_STREAM_EVENT_KIND_COMPLETED:
                controller.push({
                  type: 'completed',
                  result: toRagResult(event.result ?? RAGResult.fromPartial({})),
                });
                controller.finish();
                break;
              case RAGStreamEventKind.RAG_STREAM_EVENT_KIND_ERROR:
                controller.fail(
                  event.error
                    ? new SDKException(event.error)
                    : SDKException.generationFailedWith('RAG query failed')
                );
                break;
              default:
                break;
            }
          });
          controller.finish();
        } finally {
          cancel = null;
          await cancelled;
        }
      };

      return pushStream<RagEvent>(
        (controller) => onSession(() => run(controller)),
        async () => {
          await cancel?.();
        }
      );
    },

    async stats(): Promise<RagStats> {
      requireOpen();
      return toRagStats(await onSession(ragGetStatistics));
    },

    async clear(): Promise<void> {
      requireOpen();
      await onSession(ragClearDocuments);
    },

    async close(): Promise<void> {
      if (closed) return;
      closed = true;
      // Does not wait for its turn: closing stops the query that is running. The session
      // stays the active one until then, so an open() that is already waiting is refused.
      const destroyed = ragDestroyPipeline().finally(() => {
        activeSession = null;
      });
      lastTurn = Promise.allSettled([lastTurn, destroyed]);
      await destroyed;
    },
  };

  return session;
}

/** Retrieval-augmented generation sessions. */
export const rag = {
  /**
   * Open a session over an embedding model, optionally with an answer model.
   *
   * commons keeps one RAG pipeline per process today, so a second concurrent
   * session is rejected instead of silently replacing the first. Calls on a
   * session run one after another, so a second query waits for the first.
   *
   * @example
   * const session = await RunAnywhere.rag.open({ embeddingModel: { id: 'all-minilm' } });
   * await session.ingest({ text: 'RunAnywhere runs models on device.' });
   *
   * @throws SDKException when a session is already open or the models fail to load.
   */
  async open(options: RagOpenOptions): Promise<RagSession> {
    return inTurn(async () => {
      if (activeSession) {
        throw SDKException.invalidState(
          'A RAG session is already open; close it before opening another'
        );
      }
      await ensureModelLoaded(
        options.embeddingModel.id,
        ModelCategory.MODEL_CATEGORY_EMBEDDING
      );
      if (options.llmModel) {
        await ensureModelLoaded(
          options.llmModel.id,
          ModelCategory.MODEL_CATEGORY_LANGUAGE
        );
      }
      await ragCreatePipeline(
        toRagConfiguration(
          options.embeddingModel.id,
          options.llmModel?.id ?? '',
          options.config
        )
      );
      const session = createSession(options.config);
      activeSession = session;
      return session;
    });
  },
};

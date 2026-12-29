/**
 * The native layer has one RAG session and its cancel stops whichever query is
 * running, so calls take turns, and closing a stream may only cancel its own.
 */

/** Runs one call at a time like the native layer, and records what reached it. */
const mockNative = {
  log: [] as string[],
  running: null as { name: string; end: () => void } | null,

  start(name: string): Promise<void> {
    if (this.running) throw new Error(`${name} started during ${this.running.name}`);
    this.log.push(name);
    return new Promise((resolve) => {
      this.running = {
        name,
        end: () => {
          this.running = null;
          resolve();
        },
      };
    });
  },

  /** Sends events to the running stream. */
  emit: (_eventBytes: ArrayBuffer): void => undefined,

  ragQueryStreamProto(
    requestBytes: ArrayBuffer,
    onEvent: (eventBytes: ArrayBuffer) => void
  ): Promise<void> {
    this.emit = onEvent;
    return this.start(mockQuestion(requestBytes));
  },

  ragCancelProto(): Promise<ArrayBuffer> {
    this.log.push(`cancel ${this.running?.name ?? 'nothing'}`);
    this.running?.end();
    return Promise.resolve(new ArrayBuffer(0));
  },
};

jest.mock('../../../../src/Public/Api/Bridge', () => ({
  ...jest.requireActual('../../../../src/Public/Api/Bridge'),
  preflight: jest.fn(() => Promise.resolve(mockNative)),
}));

jest.mock('../../../../src/Public/Api/Models', () => ({
  ensureModelLoaded: jest.fn(() => Promise.resolve()),
}));

jest.mock('../../../../src/Public/Extensions/RAG/RunAnywhere+RAG', () => ({
  ragQuery: async (options: RAGQueryOptions) => {
    await mockNative.start(options.query);
    return RAGResult.fromPartial({ answer: options.query });
  },
  ragSearch: async (request: RAGSearchRequest) => {
    await mockNative.start(request.query);
    return RAGSearchResponse.fromPartial({});
  },
  ragIngest: (document: RAGDocument) => mockNative.start(`ingest ${document.text}`),
  ragGetStatistics: async () => {
    await mockNative.start('stats');
    return RAGStatistics.fromPartial({});
  },
  ragClearDocuments: () => mockNative.start('clear'),
  ragCreatePipeline: async () => {
    mockNative.log.push('open');
  },
  ragDestroyPipeline: jest.fn(async () => {
    mockNative.log.push('close');
    mockNative.running?.end();
  }),
}));

jest.mock('react-native', () => ({
  Platform: { OS: 'ios' },
  PermissionsAndroid: { PERMISSIONS: {}, RESULTS: {} },
}));

jest.mock('../../../../src/native', () => ({
  isNativeModuleAvailable: jest.fn(() => true),
  requireNativeModule: jest.fn(() => mockNative),
}));

import {
  type RAGDocument,
  RAGQueryOptions,
  RAGResult,
  RAGSearchRequest,
  RAGSearchResponse,
  RAGStatistics,
  RAGStreamEvent,
  RAGStreamEventKind,
} from '@runanywhere/proto-ts/rag';
import { preflight } from '../../../../src/Public/Api/Bridge';
import { rag } from '../../../../src/Public/Api/Rag';
import { ragDestroyPipeline } from '../../../../src/Public/Extensions/RAG/RunAnywhere+RAG';
import type { RagEvent, RagQueryOptions, RagSession } from '../../../../src/Public/Api/Types';

const mockQuestion = (requestBytes: ArrayBuffer): string =>
  RAGQueryOptions.decode(new Uint8Array(requestBytes)).query;

const eventBytes = (kind: RAGStreamEventKind): ArrayBuffer =>
  Uint8Array.from(RAGStreamEvent.encode(RAGStreamEvent.fromPartial({ kind })).finish()).buffer;

/** Lets the started promises run until each waits for the native layer. */
const settle = (): Promise<void> => new Promise((resolve) => setImmediate(resolve));

const openSession = (): Promise<RagSession> => rag.open({ embeddingModel: { id: 'minilm' } });

describe('rag session queryStream cancel', () => {
  let session: RagSession;

  const stream = (question: string, options?: RagQueryOptions): AsyncIterator<RagEvent> =>
    session.queryStream(question, options)[Symbol.asyncIterator]();

  beforeEach(async () => {
    session = await openSession();
    mockNative.log = [];
  });

  afterEach(async () => {
    await session.close();
    await settle();
  });

  it('cancels a query that is still running', async () => {
    const first = stream('first');
    const read = first.next();
    await settle();

    await first.return?.();

    expect(mockNative.log).toEqual(['first', 'cancel first']);
    expect((await read).done).toBe(true);
  });

  it('does not cancel when the options were refused', async () => {
    const refused = stream('first', {
      retrieval: { vectorStore: 'pgvector' },
    } as unknown as RagQueryOptions);

    await expect(refused.next()).rejects.toThrow(/vectorStore/);
    await refused.return?.();

    expect(mockNative.log).toEqual([]);
  });

  it('does not cancel once its own query has ended', async () => {
    const first = stream('first');
    const read = first.next();
    await settle();
    mockNative.running?.end();

    expect((await read).done).toBe(true);
    await first.return?.();

    expect(mockNative.log).toEqual(['first']);
  });

  it.each([
    { name: 'query', call: () => session.query('first') },
    { name: 'search', call: () => session.search('first') },
    { name: 'stream', call: () => stream('first').next() },
    { name: 'ingest', native: 'ingest first', call: () => session.ingest({ text: 'first' }) },
    { name: 'stats', native: 'stats', call: () => session.stats() },
    { name: 'clear', native: 'clear', call: () => session.clear() },
  ])('neither starts during a running $name nor cancels it', async ({ call, native = 'first' }) => {
    const running: Promise<unknown> = call();
    await settle();
    const second = stream('second');
    const read = second.next();
    await settle();

    await second.return?.();
    await settle();
    expect(mockNative.log).toEqual([native]);

    mockNative.running?.end();
    await running;
    await settle();
    expect(mockNative.log).toEqual([native]);
    expect((await read).done).toBe(true);
  });

  it.each([
    { name: 'completed', kind: RAGStreamEventKind.RAG_STREAM_EVENT_KIND_COMPLETED },
    { name: 'error', kind: RAGStreamEventKind.RAG_STREAM_EVENT_KIND_ERROR },
  ])('does not cancel the next query after its own $name event', async ({ kind }) => {
    const first = stream('first');
    const read = first.next().catch(() => undefined);
    await settle();
    mockNative.emit(eventBytes(kind));
    await read;
    const next = session.query('second');
    await settle();

    await first.return?.();
    mockNative.running?.end();
    await settle();
    expect(mockNative.log).not.toContain('cancel second');
    expect(mockNative.running?.name).toBe('second');

    mockNative.running?.end();
    expect((await next).answer).toBe('second');
  });

  it('starts the next query only after a cancel has ended', async () => {
    let endCancel!: () => void;
    const cancelProto = jest.spyOn(mockNative, 'ragCancelProto').mockImplementationOnce(() => {
      mockNative.running?.end();
      return new Promise((resolve) => {
        endCancel = () => resolve(new ArrayBuffer(0));
      });
    });
    const first = stream('first');
    const read = first.next();
    await settle();
    const closing = first.return?.();
    const next = session.query('second');
    await settle();
    expect(mockNative.log).toEqual(['first']);

    endCancel();
    await closing;
    await settle();
    expect(mockNative.log).toEqual(['first', 'second']);

    mockNative.running?.end();
    await Promise.all([read, next]);
    cancelProto.mockRestore();
  });

  it('keeps going after a query fails', async () => {
    jest.mocked(preflight).mockRejectedValueOnce(new Error('not ready'));
    await expect(stream('first').next()).rejects.toThrow('not ready');

    const next = session.query('second');
    await settle();
    mockNative.running?.end();

    expect((await next).answer).toBe('second');
  });

  it('does not start a query that was closed before the native layer was ready', async () => {
    let ready!: () => void;
    jest.mocked(preflight).mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          ready = () => resolve(mockNative as never);
        })
    );
    const first = stream('first');
    const read = first.next();
    await settle();

    await first.return?.();
    ready();
    await settle();

    expect(mockNative.log).toEqual([]);
    expect((await read).done).toBe(true);
  });

  it('does not hold up the next call when it was closed while it waited', async () => {
    const running = session.query('first');
    const waiting = stream('second');
    const read = waiting.next();
    await waiting.return?.();
    jest.mocked(preflight).mockClear();
    const next = session.query('third');
    await settle();

    mockNative.running?.end();
    await settle();
    expect(preflight).not.toHaveBeenCalled();
    expect(mockNative.log).toEqual(['first', 'third']);

    mockNative.running?.end();
    await Promise.all([running, next, read]);
  });

  it('does not run on the session that replaced its own', async () => {
    const stale = stream('first');
    await session.close();
    session = await openSession();

    await expect(stale.next()).rejects.toThrow(/closed/);

    expect(mockNative.log).toEqual(['close', 'open']);
  });

  it('opens the next session only after the queries of the last one have ended', async () => {
    const running = stream('first').next();
    const waiting = session.query('second');
    await settle();

    const closing = session.close();
    const opening = openSession();

    await expect(waiting).rejects.toThrow(/closed/);
    await closing;
    session = await opening;
    expect((await running).done).toBe(true);
    expect(mockNative.log).toEqual(['first', 'close', 'open']);
  });

  it('refuses a session that was asked for before the last one had closed', async () => {
    let destroyed!: () => void;
    jest.mocked(ragDestroyPipeline).mockImplementationOnce(() => {
      mockNative.log.push('close');
      mockNative.running?.end();
      return new Promise((resolve) => {
        destroyed = resolve;
      });
    });
    const running = session.query('first');
    const early = openSession();
    await settle();

    const closing = session.close();
    await expect(early).rejects.toThrow(/already open/);
    const opening = openSession();
    await settle();
    expect(mockNative.log).toEqual(['first', 'close']);

    destroyed();
    await Promise.all([running, closing]);
    session = await opening;
    expect(mockNative.log).toEqual(['first', 'close', 'open']);
  });

  it('does not write a document into the session that replaced its own', async () => {
    const running = session.query('first');
    const late = session.ingest([{ text: 'one' }, { text: 'two' }]);
    await settle();
    const closing = session.close();
    const opening = openSession();

    await expect(late).rejects.toThrow(/closed/);
    await Promise.all([running, closing]);
    session = await opening;
    expect(mockNative.log).toEqual(['first', 'close', 'open']);
  });

  it('refuses the second of two sessions opened at the same time', async () => {
    await session.close();
    const [first, second] = await Promise.allSettled([openSession(), openSession()]);

    expect(first.status).toBe('fulfilled');
    expect(second.status).toBe('rejected');
    expect(mockNative.log).toEqual(['close', 'open']);
    if (first.status === 'fulfilled') session = first.value;
  });
});

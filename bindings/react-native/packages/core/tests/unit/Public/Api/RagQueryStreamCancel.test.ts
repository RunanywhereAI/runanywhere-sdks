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

const mockRagQuery = jest.fn<Promise<unknown>, [unknown]>();
const mockRagSearch = jest.fn<Promise<unknown>, [unknown]>();

jest.mock('../../../../src/Public/Extensions/RAG/RunAnywhere+RAG', () => ({
  ragQuery: (options: unknown) => mockRagQuery(options),
  ragSearch: (request: unknown) => mockRagSearch(request),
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

import {
  RAGResult,
  RAGSearchResponse,
  RAGStreamEvent,
  RAGStreamEventKind,
} from '@runanywhere/proto-ts/rag';
import { preflight } from '../../../../src/Public/Api/Bridge';
import { rag } from '../../../../src/Public/Api/Rag';
import type { RagQueryOptions, RagSession } from '../../../../src/Public/Api/Types';

/** Lets the started promises run up to their next native call. */
const settle = (): Promise<void> => new Promise((resolve) => setImmediate(resolve));

const eventBytes = (kind: RAGStreamEventKind): ArrayBuffer =>
  Uint8Array.from(RAGStreamEvent.encode(RAGStreamEvent.fromPartial({ kind })).finish()).buffer;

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

  it('does not cancel another stream that is still running', async () => {
    let refuse!: (error: Error) => void;
    mockNative.ragQueryStreamProto
      .mockImplementationOnce(() => new Promise<void>(() => undefined))
      .mockImplementationOnce(
        () =>
          new Promise<void>((_, reject) => {
            refuse = reject;
          })
      );
    const first = session.queryStream('first')[Symbol.asyncIterator]();
    const second = session.queryStream('second')[Symbol.asyncIterator]();
    const firstRead = first.next();
    await settle();
    const secondRead = second.next();
    await settle();
    expect(mockNative.ragQueryStreamProto).toHaveBeenCalledTimes(2);

    await second.return?.();
    expect(mockNative.ragCancelProto).not.toHaveBeenCalled();
    refuse(new Error('a RAG query is already active'));
    await settle();

    await first.return?.();
    expect(mockNative.ragCancelProto).toHaveBeenCalledTimes(1);
    await Promise.all([firstRead, secondRead]);
  });

  it('cancels a query that started before the previous one had settled', async () => {
    let settleFirst!: () => void;
    mockNative.ragQueryStreamProto
      .mockImplementationOnce(
        () =>
          new Promise<void>((resolve) => {
            settleFirst = resolve;
          })
      )
      .mockImplementationOnce(() => new Promise<void>(() => undefined));
    const first = session.queryStream('first')[Symbol.asyncIterator]();
    const second = session.queryStream('second')[Symbol.asyncIterator]();
    const firstRead = first.next();
    await settle();
    const secondRead = second.next();
    await settle();
    settleFirst();
    expect((await firstRead).done).toBe(true);

    await second.return?.();

    expect(mockNative.ragCancelProto).toHaveBeenCalledTimes(1);
    await secondRead;
  });

  it.each([
    {
      name: 'query',
      native: mockRagQuery,
      result: RAGResult.fromPartial({ answer: 'ok' }),
      call: () => session.query('first'),
    },
    {
      name: 'search',
      native: mockRagSearch,
      result: RAGSearchResponse.fromPartial({}),
      call: () => session.search('first'),
    },
  ])('does not cancel a $name that is still running', async ({ native, result, call }) => {
    let answer!: (value: unknown) => void;
    native.mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          answer = resolve;
        })
    );
    mockNative.ragQueryStreamProto.mockImplementation(
      () => new Promise<void>(() => undefined)
    );
    const running: Promise<unknown> = call();
    const stream = session.queryStream('second')[Symbol.asyncIterator]();
    const read = stream.next();
    await settle();

    await stream.return?.();
    expect(mockNative.ragCancelProto).not.toHaveBeenCalled();

    answer(result);
    await running;
    await read;
  });

  it.each([
    { name: 'completed', kind: RAGStreamEventKind.RAG_STREAM_EVENT_KIND_COMPLETED },
    { name: 'error', kind: RAGStreamEventKind.RAG_STREAM_EVENT_KIND_ERROR },
  ])('does not cancel the next query after its own $name event', async ({ kind }) => {
    mockNative.ragQueryStreamProto
      .mockImplementationOnce((_, onEvent) => {
        onEvent(eventBytes(kind));
        return new Promise<void>(() => undefined);
      })
      .mockImplementationOnce(() => new Promise<void>(() => undefined));
    const first = session.queryStream('first')[Symbol.asyncIterator]();
    await first.next().catch(() => undefined);
    const second = session.queryStream('second')[Symbol.asyncIterator]();
    const secondRead = second.next();
    await settle();

    await first.return?.();
    expect(mockNative.ragCancelProto).not.toHaveBeenCalled();

    await second.return?.();
    expect(mockNative.ragCancelProto).toHaveBeenCalledTimes(1);
    await secondRead;
  });

  it('does not run on the session that replaced its own', async () => {
    const stale = session.queryStream('q')[Symbol.asyncIterator]();
    await session.close();
    session = await rag.open({ embeddingModel: { id: 'minilm' } });

    await expect(stale.next()).rejects.toThrow(/closed/);

    expect(mockNative.ragQueryStreamProto).not.toHaveBeenCalled();
  });

  it('does not cancel a query of the session that replaced its own', async () => {
    mockNative.ragQueryStreamProto.mockImplementation(
      () => new Promise<void>(() => undefined)
    );
    const stale = session.queryStream('q')[Symbol.asyncIterator]();
    const read = stale.next();
    await settle();
    await session.close();
    session = await rag.open({ embeddingModel: { id: 'minilm' } });

    await stale.return?.();

    expect(mockNative.ragCancelProto).not.toHaveBeenCalled();
    await read;
  });

  it('does not start a query that was closed before the native layer was ready', async () => {
    let ready!: () => void;
    jest.mocked(preflight).mockImplementationOnce(
      () =>
        new Promise((resolve) => {
          ready = () => resolve(mockNative as never);
        })
    );
    const stream = session.queryStream('q')[Symbol.asyncIterator]();
    const read = stream.next();
    await settle();

    await stream.return?.();
    ready();
    await settle();

    expect(mockNative.ragQueryStreamProto).not.toHaveBeenCalled();
    expect((await read).done).toBe(true);
  });
});

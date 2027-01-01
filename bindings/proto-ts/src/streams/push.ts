/**
 * Hand-authored push → AsyncIterable helpers for Web / React Native / Electron.
 *
 * Kept in a file that `idl/codegen/generate_streams.sh` does NOT touch (that
 * script only writes `*_service_stream.ts`). Generated wrappers live beside
 * this file and import `_streamFactory.ts`.
 *
 * Constraints preserved across all three SDKs:
 *   - Lazy start: the producer runs on the first `next()`, not on construction.
 *   - Cancel/cleanup on iterator `return()`.
 *   - Hermes-safe: consumers may drive via manual `iterator.next()` loops;
 *     nothing here requires `for await...of` over a Nitro iterable.
 *   - Electron `contextBridge`-safe: iterators are plain object literals with
 *     `next` / `return` / `throw` / `Symbol.asyncIterator` as OWN properties
 *     (prototype methods are stripped by contextBridge).
 *   - No platform APIs (no Worker, JSI, Node built-ins).
 */

/** Sink handed to a push-style stream producer. */
export interface StreamSink<T> {
  /** Deliver one value to the consumer. */
  push(value: T): void;
  /** End the stream normally. */
  end(): void;
  /** Throw into the consumer and end the stream. */
  fail(error: unknown): void;
  /** True once the stream has ended or been cancelled. */
  readonly closed: boolean;
}

/** Alias kept for RN call-site familiarity (`StreamController`). */
export type StreamController<T> = StreamSink<T>;

/**
 * Own-property AsyncIterableIterator that survives Electron `contextBridge`.
 *
 * `Symbol.asyncIterator` closes over `iterator` rather than returning `this`,
 * because a bridged copy is a different object.
 */
function bridgeIterator<T>(
  next: () => Promise<IteratorResult<T>>,
  finish: () => Promise<IteratorResult<T>>,
): AsyncIterableIterator<T> {
  const iterator: AsyncIterableIterator<T> = {
    [Symbol.asyncIterator]: () => iterator,
    next,
    return: finish,
    async throw(error?: unknown): Promise<IteratorResult<T>> {
      await finish();
      throw error;
    },
  };
  return iterator;
}

const doneResult = <T>(): IteratorResult<T> => ({
  value: undefined as unknown as T,
  done: true,
});

/** Buffers values until read and holds pending reads in invocation order. */
class ReadBuffer<T> {
  private readonly values: T[] = [];
  private waiters: Array<{ owner?: object; settle: (withdrawn?: boolean) => void }> = [];
  private notified = false;
  private failure: unknown = null;
  closed = false;

  private flush(): void {
    while (this.waiters.length && (this.values.length || this.closed)) {
      this.waiters.shift()!.settle();
    }
  }

  private notify(): void {
    if (!this.waiters.length || this.notified) return;
    this.notified = true;
    // As before, cancelling before a parked reader resumes drops buffered data.
    void Promise.resolve().then(() => {
      this.notified = false;
      this.flush();
    });
  }

  withdraw(owner: object): void {
    // Drop only this view's still-pending reads; values and terminal errors
    // continue to belong to the queue until a live reader takes them.
    this.waiters = this.waiters.filter(waiter => {
      if (waiter.owner !== owner) return true;
      waiter.settle(true);
      return false;
    });
  }

  read(start?: () => void, owner?: object): Promise<IteratorResult<T>> {
    return new Promise((resolve, reject) => {
      const deliver = (withdrawn = false): void => {
        if (withdrawn) {
          resolve(doneResult<T>());
        } else if (this.values.length) {
          resolve({ value: this.values.shift() as T, done: false });
        } else if (this.failure !== null) {
          const error = this.failure;
          this.failure = null;
          reject(error);
        } else {
          resolve(doneResult<T>());
        }
      };
      if (!this.waiters.length && (this.values.length || this.closed)) {
        deliver();
        return;
      }
      this.waiters.push({ owner, settle: deliver });
      if (start) {
        // Reserve the first read before calling user code: a synchronous
        // producer may push immediately or even reenter next().
        start();
        this.flush();
      }
    });
  }

  push(value: T): void {
    if (this.closed) return;
    this.values.push(value);
    this.notify();
  }

  end(error: unknown): void {
    if (this.closed) return;
    this.closed = true;
    this.failure = error;
    this.notify();
  }

  cancel(): void {
    this.values.length = 0;
    this.closed = true;
    this.notify();
  }
}

/**
 * Adapt a push-style producer into a lazily consumed AsyncIterableIterator.
 *
 * `producer` starts on the first `next()`. If it returns a Promise, the sink
 * auto-`end()`s when that Promise settles (Electron pattern); a synchronous
 * producer must call `end()` / `fail()` itself (RN pattern). Breaking the
 * consumer loop calls `onCancel` and drains waiters.
 */
export function pushStream<T>(
  producer: (sink: StreamSink<T>) => void | Promise<void>,
  onCancel?: () => void | Promise<void>,
): AsyncIterableIterator<T> {
  const buffer = new ReadBuffer<T>();
  let started = false;
  let cancelled = false;

  const sink: StreamSink<T> = {
    get closed() { return buffer.closed; },
    push: value => buffer.push(value),
    end: () => buffer.end(null),
    fail: error => buffer.end(error),
  };

  const start = (): void => {
    if (started || cancelled) return;
    started = true;
    try {
      const maybe = producer(sink);
      if (maybe != null && typeof (maybe as Promise<void>).then === 'function') {
        (maybe as Promise<void>).then(
          () => sink.end(),
          (e: unknown) => sink.fail(e),
        );
      }
    } catch (e) {
      sink.fail(e);
    }
  };

  const finish = async (): Promise<IteratorResult<T>> => {
    if (!cancelled) {
      cancelled = true;
      buffer.cancel();
      if (started && onCancel) {
        try {
          await onCancel();
        } catch {
          // Cancel is best-effort; the consumer already stopped listening.
        }
      }
    }
    return doneResult<T>();
  };

  return bridgeIterator<T>(() => buffer.read(started || cancelled ? undefined : start), finish);
}

/** Alias matching Electron's historical name. */
export const bridgeStream = pushStream;

/**
 * Build an AsyncIterable over a push subscription (EventBus pattern).
 *
 * The subscription is created on the first `next()` and released via
 * `return()`, which also discards buffered values. Multiple concurrent
 * `next()` waiters resolve in FIFO order.
 */
export function iterableFromSubscription<T>(
  subscribe: (listener: (value: T) => void) => () => void,
): AsyncIterableIterator<T> {
  const queue: T[] = [];
  const waiters: Array<(value: IteratorResult<T>) => void> = [];
  let closed = false;
  let unsubscribe: (() => void) | null = null;

  const ensureSubscribed = (): void => {
    if (unsubscribe !== null || closed) return;
    const dispose = subscribe((value) => {
      if (closed) return;
      if (waiters.length > 0) {
        waiters.shift()!({ value, done: false });
      } else {
        queue.push(value);
      }
    });
    // Subscription setup can synchronously close the iterator, before the
    // disposer is available to return().
    if (closed) {
      dispose();
    } else {
      unsubscribe = dispose;
    }
  };

  return bridgeIterator<T>(
    (): Promise<IteratorResult<T>> => {
      ensureSubscribed();
      if (closed) return Promise.resolve(doneResult<T>());
      if (queue.length > 0) {
        return Promise.resolve({ value: queue.shift() as T, done: false });
      }
      return new Promise((resolve) => {
        waiters.push(resolve);
      });
    },
    (): Promise<IteratorResult<T>> => {
      closed = true;
      queue.length = 0;
      if (unsubscribe !== null) {
        unsubscribe();
        unsubscribe = null;
      }
      const result = doneResult<T>();
      for (const waiter of waiters.splice(0)) {
        waiter(result);
      }
      return Promise.resolve(result);
    },
  );
}

/**
 * Project every value of a stream through `transform`, dropping the ones it
 * maps to `undefined`.
 */
export function mapStream<T, U>(
  source: AsyncIterable<T>,
  transform: (value: T) => U | undefined,
): AsyncIterableIterator<U> {
  const iterator = source[Symbol.asyncIterator]();
  let tail: Promise<void> | undefined;
  let generation = 0;
  return bridgeIterator<U>(
    async (): Promise<IteratorResult<U>> => {
      // Reserve this turn before touching the source: the first read can
      // subscribe synchronously, and a dropped event must not give up its turn.
      const previous = tail;
      const current = generation;
      let release!: () => void;
      const turn = tail = new Promise<void>(resolve => { release = resolve; });
      try {
        if (previous) await previous;
        while (current === generation) {
          const step = await iterator.next();
          if (step.done) break;
          const mapped = transform(step.value);
          if (mapped !== undefined) return { value: mapped, done: false };
        }
        return doneResult<U>();
      } finally {
        if (tail === turn) tail = undefined;
        release();
      }
    },
    async (): Promise<IteratorResult<U>> => {
      // Only withdraw reads made before return; a reusable source view may
      // still accept a new explicit next() after its pending reads are gone.
      generation++;
      await iterator.return?.();
      return doneResult<U>();
    },
  );
}

/**
 * Flatten a stream that can only be built after an async preflight into a
 * plain AsyncIterable, so consumers never await before iterating.
 */
export function deferStream<T>(
  factory: () => Promise<AsyncIterable<T>>,
): AsyncIterableIterator<T> {
  let inner: AsyncIterator<T> | null = null;
  let pending: Promise<AsyncIterator<T> | null> | null = null;
  let openingReads = 0;
  let cancelled = false;
  const open = async (): Promise<AsyncIterator<T> | null> => {
    let source: AsyncIterable<T>;
    try {
      source = await factory();
    } catch (error) {
      if (cancelled) return null;
      throw error;
    }
    const iterator = source[Symbol.asyncIterator]();
    if (cancelled) {
      // The factory was already in flight when return() ran.
      await iterator.return?.();
      return null;
    }
    inner = iterator;
    return iterator;
  };
  return bridgeIterator<T>(
    async (): Promise<IteratorResult<T>> => {
      if (cancelled) return doneResult<T>();
      if (inner && openingReads === 0) return inner.next();
      // Do not bypass callers still waiting for open(), even if inner is set.
      openingReads++;
      try {
        const iterator = await (pending ??= open().catch(error => {
          pending = null;
          throw error;
        }));
        return cancelled || !iterator ? doneResult<T>() : iterator.next();
      } finally {
        openingReads--;
      }
    },
    async (): Promise<IteratorResult<T>> => {
      if (!cancelled) {
        cancelled = true;
        await inner?.return?.();
      }
      return doneResult<T>();
    },
  );
}

/**
 * Drive an AsyncIterable to completion with a manual `next()` loop.
 *
 * Hermes cannot iterate Nitro-backed streams with `for await...of`, so
 * SDK-internal consumers should prefer this helper (or an equivalent loop).
 */
export async function forEachStream<T>(
  source: AsyncIterable<T>,
  handle: (value: T) => void | Promise<void>,
): Promise<void> {
  const iterator = source[Symbol.asyncIterator]();
  try {
    for (;;) {
      const step = await iterator.next();
      if (step.done) return;
      await handle(step.value);
    }
  } finally {
    await iterator.return?.();
  }
}

/** Wrap a ready array as a bridge-safe stream (synthetic events / tests). */
export function streamOf<T>(values: readonly T[]): AsyncIterableIterator<T> {
  return pushStream<T>((sink) => {
    for (const v of values) sink.push(v);
    sink.end();
  });
}

/** Drain a stream, returning every item. Uses {@link forEachStream} (Hermes-safe). */
export async function collect<T>(source: AsyncIterable<T>): Promise<T[]> {
  const out: T[] = [];
  await forEachStream(source, (item) => {
    out.push(item);
  });
  return out;
}

/**
 * A push queue that is also an AsyncIterable. Unlike {@link pushStream},
 * `push` works before the consumer ever calls `next()` — nothing is lost when
 * a producer starts feeding it before the caller starts reading.
 */
export class AsyncQueue<T> implements AsyncIterable<T> {
  private readonly buffer = new ReadBuffer<T>();

  /**
   * Own property (not a prototype method) so a queue handed to
   * `contextBridge` keeps its iterability.
   */
  readonly [Symbol.asyncIterator] = (): AsyncIterableIterator<T> => this.stream();

  /** Enqueue one item. A no-op once the queue has ended. */
  push(value: T): void {
    this.buffer.push(value);
  }

  /** End the queue with a terminal error; the next pending read throws it. */
  fail(error: unknown): void {
    this.buffer.end(error);
  }

  /** End the queue normally once every buffered item has been read. */
  complete(): void {
    this.buffer.end(null);
  }

  /** Bridge-safe view that drains this queue's buffer. */
  stream(): AsyncIterableIterator<T> {
    const owner = {};
    // Walking away stops delivery but does not end the queue: the producer
    // is outside it and may still be pushing. Keep this comment off the
    // argument-list comma — tsc otherwise emits a trailing space that
    // fights the trailing-whitespace pre-commit hook / IDL drift gate.
    return bridgeIterator<T>(
      () => this.buffer.read(undefined, owner),
      async (): Promise<IteratorResult<T>> => {
        this.buffer.withdraw(owner);
        return doneResult<T>();
      },
    );
  }
}

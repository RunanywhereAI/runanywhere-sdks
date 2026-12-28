/**
 * Serialize async calls on a FIFO promise chain so each starts only after the
 * previous one settles. Rejected calls propagate to their own caller without
 * blocking subsequent calls in the queue.
 */
export function createRAGCallQueue(): <T>(fn: () => Promise<T>) => Promise<T> {
  let tail: Promise<void> = Promise.resolve();
  return <T>(fn: () => Promise<T>): Promise<T> => {
    const result = tail.then(fn, fn);
    tail = result.then(() => undefined, () => undefined);
    return result;
  };
}

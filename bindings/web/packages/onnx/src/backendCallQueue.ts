/**
 * Serialize async calls on a FIFO promise chain so each starts only after the
 * previous one settles. Rejected calls propagate to their own caller without
 * blocking subsequent calls in the queue.
 */
export type BackendCallQueue = {
  <T>(fn: () => Promise<T>): Promise<T>;
  acquire(): Promise<() => void>;
};

export function createBackendCallQueue(): BackendCallQueue {
  let tail: Promise<void> = Promise.resolve();

  const enqueue = <T>(fn: () => Promise<T>): Promise<T> => {
    const result = tail.then(fn, fn);
    tail = result.then(() => undefined, () => undefined);
    return result;
  };

  const acquire = (): Promise<() => void> => {
    let resolveTurn!: () => void;
    const turn = new Promise<void>((resolve) => { resolveTurn = resolve; });
    const previous = tail;
    tail = previous.then(() => turn, () => turn);
    return previous.then(() => {
      let released = false;
      return () => {
        if (released) return;
        released = true;
        resolveTurn();
      };
    });
  };

  return Object.assign(enqueue, { acquire });
}

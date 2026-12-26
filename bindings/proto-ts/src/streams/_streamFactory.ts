export interface StreamTransport<TReq, TRsp> {
    subscribe(
        req: TReq,
        onMessage: (msg: TRsp) => void,
        onError: (err: Error) => void,
        onDone: () => void,
    ): () => void;
}

export function streamFactory<TReq, TRsp>(
    transport: StreamTransport<TReq, TRsp>,
    req: TReq,
): AsyncIterable<TRsp> {
    return {
        [Symbol.asyncIterator](): AsyncIterator<TRsp> {
            const queue: TRsp[] = [];
            const waiters: Array<{
                resolve: (v: IteratorResult<TRsp>) => void;
                reject: (reason: Error) => void;
            }> = [];
            let error: Error | null = null;
            let done = false;
            let cancel: (() => void) | null = null;

            const doneResult = (): IteratorResult<TRsp> => ({
                value: undefined as unknown as TRsp,
                done: true,
            });

            cancel = transport.subscribe(
                req,
                (msg) => {
                    if (done || error !== null) return;
                    if (waiters.length > 0) {
                        waiters.shift()!.resolve({ value: msg, done: false });
                    } else {
                        queue.push(msg);
                    }
                },
                (err) => {
                    if (done || error !== null) return;
                    // idl-007: surface the error to the current and any subsequent
                    // `next()` waiters by rejecting the pending promise (not resolving
                    // with done:true, which silently ends the iteration before the
                    // consumer ever sees the failure). `error` is sticky and the
                    // `next()` body re-checks it on every subsequent call.
                    error = err;
                    for (const waiter of waiters.splice(0)) {
                        waiter.reject(err);
                    }
                },
                () => {
                    if (done) return;
                    done = true;
                    for (const waiter of waiters.splice(0)) {
                        waiter.resolve(doneResult());
                    }
                },
            );

            return {
                next(): Promise<IteratorResult<TRsp>> {
                    if (queue.length > 0) {
                        return Promise.resolve({ value: queue.shift()!, done: false });
                    }
                    if (error !== null) return Promise.reject(error);
                    if (done) return Promise.resolve(doneResult());
                    return new Promise((res, rej) => {
                        waiters.push({ resolve: res, reject: rej });
                    });
                },
                return(): Promise<IteratorResult<TRsp>> {
                    done = true;
                    queue.length = 0;
                    error = null;
                    for (const waiter of waiters.splice(0)) {
                        waiter.resolve(doneResult());
                    }
                    if (cancel !== null) {
                        const unsubscribe = cancel;
                        cancel = null;
                        try {
                            unsubscribe();
                        } catch {
                            // Cancel is best-effort; the consumer already stopped listening.
                        }
                    }
                    return Promise.resolve(doneResult());
                },
            };
        },
    };
}

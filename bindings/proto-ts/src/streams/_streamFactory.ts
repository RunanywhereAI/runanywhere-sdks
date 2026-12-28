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
            const readers: {
                resolve: (v: IteratorResult<TRsp>) => void;
                reject: (err: Error) => void;
            }[] = [];
            let error: Error | null = null;
            let done = false;
            let cancelled = false;

            const finish = () => {
                done = true;
                for (const reader of readers.splice(0)) {
                    reader.resolve({ value: undefined, done: true });
                }
            };

            const cancel = transport.subscribe(
                req,
                (msg) => {
                    if (done) return;
                    const reader = readers.shift();
                    if (reader) reader.resolve({ value: msg, done: false });
                    else queue.push(msg);
                },
                (err) => {
                    if (done) return;
                    // Keep the failure visible to both current and future readers.
                    error = err;
                    for (const reader of readers.splice(0)) reader.reject(err);
                },
                finish,
            );

            return {
                next(): Promise<IteratorResult<TRsp>> {
                    if (queue.length > 0) {
                        return Promise.resolve({ value: queue.shift()!, done: false });
                    }
                    if (error) return Promise.reject(error);
                    if (done) return Promise.resolve({ value: undefined, done: true });
                    return new Promise((resolve, reject) => {
                        readers.push({ resolve, reject });
                    });
                },
                return(): Promise<IteratorResult<TRsp>> {
                    if (!cancelled) {
                        cancelled = true;
                        queue.length = 0;
                        error = null;
                        // Detach may synchronously deliver a callback, or never signal done.
                        finish();
                        cancel();
                    }
                    return Promise.resolve({ value: undefined, done: true });
                },
            };
        },
    };
}

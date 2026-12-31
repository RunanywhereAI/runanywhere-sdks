"""Bridge a blocking native streaming call (callback-per-token) to Python iterators."""

from __future__ import annotations

import asyncio
import queue
import threading
from typing import AsyncIterator, Callable, Iterator

# native_call runs a blocking C loop, invoking on_token(str) once per token; on_token
# returns True to keep going and False to stop the loop early (mirrors the addon ABI).
NativeCall = Callable[[Callable[[str], "bool | None"]], None]

# Sentinels distinguishing normal completion from a worker exception on the token queue.
_DONE = object()
_ERROR = object()


class _Bridge:
    """Runs ``native_call`` on a worker thread and mediates the stop/exception protocol.

    Subclasses (sync / async) supply ``_deliver`` — how a token produced on the worker
    thread reaches the consumer — and drive their own queue. This base owns the worker
    lifecycle: the thread, the stop :class:`threading.Event`, exception capture and the
    ``on_token`` callback whose return value tells the C loop whether to keep emitting.

    The queues have no limit, so the worker never waits for the consumer: an unload waits for
    the end of the native call, and the consumer can be the one that unloads.
    """

    def __init__(self, native_call: NativeCall, on_stop: Callable[[], None] | None = None) -> None:
        self._native_call = native_call
        self._on_stop = on_stop
        self._stop = threading.Event()
        self._error: BaseException | None = None
        self._has_ended = False
        self._thread = threading.Thread(target=self._run, name="ra-stream", daemon=True)

    def start(self) -> None:
        self._thread.start()

    def _run(self) -> None:
        """Worker body: drive the native call, then signal completion or the error."""
        try:
            self._native_call(self._on_token)
        except BaseException as exc:  # noqa: BLE001 — surfaced to the consumer verbatim
            self._error = exc
        self._has_ended = True
        self._deliver(_DONE if self._error is None else _ERROR)

    def _on_token(self, token: str) -> bool:
        """Called by the native loop per token. Return False once stop was requested."""
        if self._stop.is_set():
            return False
        self._deliver(token)
        return True

    def request_stop(self) -> None:
        """Signal the next ``on_token`` to return False so the C loop unwinds.

        Also invokes the optional ``on_stop`` hook (e.g. ``rac_*_component_cancel``)
        so decode stops promptly rather than waiting for the next token callback. Not after
        the end of the native call: the hook could cancel the next one of the same session.
        """
        self._stop.set()
        if self._on_stop is not None and not self._has_ended:
            try:
                self._on_stop()
            except Exception:  # noqa: BLE001 — teardown must not raise
                pass

    def join(self, timeout: float | None = None) -> None:
        self._thread.join(timeout)

    def reraise_if_error(self) -> None:
        """Re-raise (in the consumer) any exception the worker captured."""
        if self._error is not None:
            raise self._error

    def _deliver(self, item: object) -> None:  # pragma: no cover - overridden
        raise NotImplementedError


class _SyncBridge(_Bridge):
    """Backs :func:`iter_tokens`: tokens flow through a ``queue.Queue``."""

    def __init__(self, native_call: NativeCall, on_stop: Callable[[], None] | None = None) -> None:
        super().__init__(native_call, on_stop=on_stop)
        self._q: queue.Queue = queue.Queue()

    def _deliver(self, item: object) -> None:
        self._q.put(item)

    def get(self) -> object:
        return self._q.get()


def iter_tokens(
    native_call: NativeCall, *, on_stop: Callable[[], None] | None = None
) -> Iterator[str]:
    """Consume a blocking native streaming call as a synchronous token generator.

    ``native_call`` is invoked on a worker thread; it calls the supplied
    ``on_token(str) -> bool`` once per token. Tokens cross to the consumer through a
    :class:`queue.Queue` and are yielded in turn. If the generator is closed or the caller
    breaks out of the loop, a stop :class:`threading.Event` is set so the next ``on_token``
    returns ``False`` and the native loop unwinds; ``on_stop`` (when provided) also fires so
    the C component can cancel promptly. The worker is then joined. Any exception raised
    inside ``native_call`` is re-raised here, in the consumer.
    """
    bridge = _SyncBridge(native_call, on_stop=on_stop)
    bridge.start()
    try:
        while True:
            item = bridge.get()
            if item is _DONE:
                break
            if item is _ERROR:
                bridge.reraise_if_error()
                break
            yield item  # type: ignore[misc]
    finally:
        # Break/close/exception all land here: stop the C loop, then join.
        bridge.request_stop()
        bridge.join()


class _AsyncBridge(_Bridge):
    """Backs :func:`aiter_tokens`: worker hands tokens to the loop via ``call_soon_threadsafe``."""

    def __init__(
        self,
        native_call: NativeCall,
        loop: asyncio.AbstractEventLoop,
        on_stop: Callable[[], None] | None = None,
    ) -> None:
        super().__init__(native_call, on_stop=on_stop)
        self._loop = loop
        self._q: asyncio.Queue = asyncio.Queue()

    def _deliver(self, item: object) -> None:
        self._loop.call_soon_threadsafe(self._q.put_nowait, item)

    async def get(self) -> object:
        return await self._q.get()


async def aiter_tokens(
    native_call: NativeCall, *, on_stop: Callable[[], None] | None = None
) -> AsyncIterator[str]:
    """Async twin of :func:`iter_tokens` over the same blocking ``native_call``.

    The worker thread hands each token to the running event loop via
    ``loop.call_soon_threadsafe`` into an :class:`asyncio.Queue`. On ``aclose`` (or breaking
    the ``async for``) the stop event is set — so the next ``on_token`` returns ``False`` —
    ``on_stop`` fires when provided, and the worker is joined. Exceptions raised in
    ``native_call`` are re-raised in the consumer.
    """
    loop = asyncio.get_running_loop()
    bridge = _AsyncBridge(native_call, loop, on_stop=on_stop)
    bridge.start()
    try:
        while True:
            item = await bridge.get()
            if item is _DONE:
                break
            if item is _ERROR:
                bridge.reraise_if_error()
                break
            yield item  # type: ignore[misc]
    finally:
        bridge.request_stop()
        # Join off-loop so we never block the event loop on thread teardown. Shield the join so
        # a cancellation arriving DURING teardown (client disconnect / shutdown) still completes
        # it — otherwise the worker could outlive this frame and a caller's generation guard
        # could be released while the native call is still running (two in-flight calls on one
        # model handle).
        await asyncio.shield(loop.run_in_executor(None, bridge.join))

"""Tests for iter_tokens / aiter_tokens using in-Python fake native_call closures."""

from __future__ import annotations

import asyncio
import itertools
import threading
from typing import Callable, Iterable, List

import pytest

from runanywhere._streaming import aiter_tokens, iter_tokens

OnToken = Callable[[str], "bool | None"]


def _fake_native(tokens: Iterable[str], observed: dict) -> Callable[[OnToken], None]:
    """A fake native_call: pushes each token; honours a False return by stopping early.

    ``observed`` records whether the loop saw a False return (stop-on-close).
    """
    observed.setdefault("stopped", False)

    def native(on_token: OnToken) -> None:
        for tok in tokens:
            keep = on_token(tok)
            if keep is False:
                observed["stopped"] = True
                return

    return native


def _raising_native(before: List[str]) -> Callable[[OnToken], None]:
    """A fake native_call that emits ``before`` then raises mid-stream."""

    def native(on_token: OnToken) -> None:
        for tok in before:
            on_token(tok)
        raise RuntimeError("boom")

    return native


def test_iter_tokens_yields_all() -> None:
    observed: dict = {}
    native = _fake_native(["a", "b", "c"], observed)

    out = list(iter_tokens(native))

    assert out == ["a", "b", "c"]
    assert observed["stopped"] is False


def test_iter_tokens_break_stops_and_joins() -> None:
    observed: dict = {}
    # A stream without an end, so only the break can stop it.
    native = _fake_native(map(str, itertools.count()), observed)

    seen: List[str] = []
    gen = iter_tokens(native)
    for tok in gen:
        seen.append(tok)
        if len(seen) == 3:
            break
    # Closing the generator (leaving the for-loop) triggers the finally: stop + join.
    gen.close()

    assert seen == ["0", "1", "2"]
    assert observed["stopped"] is True

    # No lingering stream worker thread == we joined without hanging.
    assert not any(t.name == "ra-stream" and t.is_alive() for t in threading.enumerate())


def test_iter_tokens_reraises_worker_exception() -> None:
    native = _raising_native(["x", "y"])

    got: List[str] = []
    with pytest.raises(RuntimeError, match="boom"):
        for tok in iter_tokens(native):
            got.append(tok)

    # Tokens emitted before the raise still reached the consumer.
    assert got == ["x", "y"]
    assert not any(t.name == "ra-stream" and t.is_alive() for t in threading.enumerate())


def test_iter_tokens_empty_stream() -> None:
    observed: dict = {}
    native = _fake_native([], observed)
    assert list(iter_tokens(native)) == []


def test_aiter_tokens_yields_all() -> None:
    observed: dict = {}
    native = _fake_native(["a", "b", "c"], observed)

    async def run() -> List[str]:
        return [tok async for tok in aiter_tokens(native)]

    out = asyncio.run(run())
    assert out == ["a", "b", "c"]
    assert observed["stopped"] is False


def test_aiter_tokens_break_stops_and_joins() -> None:
    observed: dict = {}
    native = _fake_native(map(str, itertools.count()), observed)

    async def run() -> List[str]:
        seen: List[str] = []
        agen = aiter_tokens(native)
        async for tok in agen:
            seen.append(tok)
            if len(seen) == 3:
                break
        await agen.aclose()
        return seen

    seen = asyncio.run(run())
    assert seen == ["0", "1", "2"]
    assert observed["stopped"] is True
    assert not any(t.name == "ra-stream" and t.is_alive() for t in threading.enumerate())


def test_aiter_tokens_reraises_worker_exception() -> None:
    native = _raising_native(["x", "y"])

    async def run() -> List[str]:
        got: List[str] = []
        async for tok in aiter_tokens(native):
            got.append(tok)
        return got

    with pytest.raises(RuntimeError, match="boom"):
        asyncio.run(run())


def _native_with_an_end(tokens: List[str], ended: threading.Event) -> Callable[[OnToken], None]:
    def native(on_token: OnToken) -> None:
        for tok in tokens:
            on_token(tok)
        ended.set()

    return native


def test_a_reader_can_wait_for_the_end_of_the_native_call() -> None:
    """As a reader does that unloads the model of its own stream."""
    tokens, ended = [str(i) for i in range(1000)], threading.Event()
    stream = iter_tokens(_native_with_an_end(tokens, ended))
    first = next(stream)
    assert ended.wait(5), "the native call waits for its reader"
    assert [first, *stream] == tokens


def test_a_stream_is_not_cancelled_after_the_end_of_its_native_call() -> None:
    """The cancel of a session stops the query that runs, which can be a later one."""
    ended, cancelled = threading.Event(), []
    stream = iter_tokens(
        _native_with_an_end(["a", "b"], ended), on_stop=lambda: cancelled.append(True)
    )
    next(stream)
    assert ended.wait(5)
    for thread in threading.enumerate():
        if thread.name == "ra-stream":
            thread.join(5)
            assert not thread.is_alive()
    stream.close()
    assert cancelled == []


def test_an_async_reader_can_wait_for_the_end_of_the_native_call() -> None:
    tokens, ended = [str(i) for i in range(1000)], threading.Event()

    async def run() -> List[str]:
        stream = aiter_tokens(_native_with_an_end(tokens, ended))
        first = await stream.__anext__()
        assert ended.wait(5), "the native call waits for its reader"  # the loop stands still
        return [first] + [tok async for tok in stream]

    assert asyncio.run(run()) == tokens

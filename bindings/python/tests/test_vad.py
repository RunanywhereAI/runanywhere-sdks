"""When the native module frees a voice activity detector and its stream callback."""

from __future__ import annotations

import pytest

from conftest import requires_native, run_python

CALL_DURING_AN_EVENT = """
import sys
import threading
import time

import runanywhere as ra
from runanywhere._runtime import runtime

ra.initialize()
core = runtime.core()
detector = core.create_vad(0.01)
in_event = threading.Event()
done = []


def on_event(event):
    in_event.set()
    time.sleep(0.2)
    done.append("event")


call = {
    "replace the callback": lambda: core.vad_set_stream_callback(detector, print),
    "remove the callback": lambda: core.vad_unset_stream_callback(detector),
    "unload the detector": lambda: core.unload_vad(detector),
}[sys.argv[1]]

core.vad_set_stream_callback(detector, on_event)
session = core.vad_stream_start(detector, b"")
feeding = threading.Thread(target=core.vad_stream_feed, args=(session, bytes(3200)))
feeding.start()
in_event.wait()
call()
done.append("call")
feeding.join()
assert done == ["event", "call"], done
ra.reset()
"""


@requires_native
@pytest.mark.parametrize(
    "call", ["replace the callback", "remove the callback", "unload the detector"]
)
def test_a_call_that_ends_a_stream_callback_waits_for_its_event(call: str, tmp_path) -> None:
    run_python(CALL_DURING_AN_EVENT, call, home=tmp_path)


UNLOAD_IN_A_FINALIZER = """
import weakref

import runanywhere as ra
from runanywhere._runtime import runtime

ra.initialize()
core = runtime.core()
detector = core.create_vad(0.01)


def on_event(event):
    pass


unloaded = weakref.finalize(on_event, core.unload_vad, detector)
core.vad_set_stream_callback(detector, on_event)
del on_event
core.vad_set_stream_callback(detector, print)
assert not unloaded.alive
ra.reset()
"""


@requires_native
def test_a_replaced_callback_can_unload_the_detector(tmp_path) -> None:
    run_python(UNLOAD_IN_A_FINALIZER, home=tmp_path)

"""The voice activity detector of the native module, used from two threads at once."""

from __future__ import annotations

import os
import subprocess
import sys

import pytest

from conftest import requires_native

_PKG_PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# In a process of its own: when threads wait for each other here, all of Python stops.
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
    subprocess.run(
        [sys.executable, "-c", CALL_DURING_AN_EVENT, call],
        env={**os.environ, "PYTHONPATH": _PKG_PARENT, "RUNANYWHERE_HOME": str(tmp_path)},
        check=True,
        timeout=30,
    )

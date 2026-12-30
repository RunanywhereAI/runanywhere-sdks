"""When the native module frees a voice activity detector and its stream callback."""

from __future__ import annotations

import pytest

from conftest import requires_native, run_python

START_A_FEED = """
import array
import sys
import threading
import time
import weakref

import runanywhere as ra
from runanywhere._runtime import runtime

ra.initialize()
core = runtime.core()
detector = core.create_vad(0.01)
session = core.vad_stream_start(detector, b"")
for _ in range(20):  # the detector first measures how loud silence is
    core.vad_stream_feed(session, bytes(3200))

in_event = threading.Event()
go_on = threading.Event()
done = []


def on_event(event):
    done.append("event")
    in_event.set()
    go_on.wait(5)


def on_later_event(event):
    done.append("event for the new callback")


# A second of noise: one event for the frame, and one that speech began.
noise = array.array("h", [20000, -20000] * 8000).tobytes()
feeding = threading.Thread(target=core.vad_stream_feed, args=(session, noise))
core.vad_set_stream_callback(detector, on_event)
"""

REPLACE_DURING_A_FEED = (
    START_A_FEED
    + """
feeding.start()
assert in_event.wait(5), "the callback did not run"
unloaded = []
weakref.finalize(on_event, lambda: unloaded.append(core.unload_vad(detector)))
core.vad_set_stream_callback(detector, on_later_event)
done.append("replaced")
del on_event
go_on.set()
feeding.join()
assert done == ["event", "replaced", "event"], done
assert unloaded == [None], "the old callback was not freed"
ra.reset()
"""
)

REMOVE_DURING_A_FEED = (
    START_A_FEED
    + """
feeding.start()
assert in_event.wait(5), "the callback did not run"
core.vad_unset_stream_callback(detector)
core.vad_set_stream_callback(detector, on_later_event)
done.append("removed")
go_on.set()
feeding.join()
assert done == ["event", "removed"], done
ra.reset()
"""
)


@requires_native
@pytest.mark.parametrize(
    "code",
    [
        pytest.param(REPLACE_DURING_A_FEED, id="replaced"),
        pytest.param(REMOVE_DURING_A_FEED, id="removed"),
    ],
)
def test_a_feed_keeps_the_callback_it_began_with(code: str, tmp_path) -> None:
    run_python(code, home=tmp_path)


CHANGE_IN_THE_CALLBACK = (
    START_A_FEED
    + """
from runanywhere._proto import vad_options_pb2

numbers = []


def replace_itself(event):
    done.append("event")
    numbers.append(vad_options_pb2.VADStreamEvent.FromString(event).seq)
    core.vad_set_stream_callback(detector, on_later_event)


core.vad_set_stream_callback(detector, replace_itself)
core.vad_stream_feed(session, noise)
assert done == ["event", "event"], done
assert numbers[1] == numbers[0] + 1, numbers
core.vad_stream_feed(session, noise)
assert done == ["event", "event", "event for the new callback"], done
ra.reset()
"""
)


@requires_native
def test_a_callback_can_replace_itself(tmp_path) -> None:
    run_python(CHANGE_IN_THE_CALLBACK, home=tmp_path)


FREE_IN_THE_CALLBACK = (
    START_A_FEED
    + """
from runanywhere._handles import Vad, VoiceAgent
from runanywhere.api.voice import VoiceSession

vad = Vad(core, detector)
other = runtime.vad()
agent = core.create_voice_agent()
voice = VoiceSession(VoiceAgent(core, agent))
calls = [
    vad.unload,
    lambda: vad.load_model("no-such-model.onnx"),
    lambda: runtime.vad("no-such-model"),
    runtime.unload,
    core.create_voice_agent,
    voice.close,
    core.shutdown,
    ra.reset,
]


def call_all(event):
    for call in calls:
        try:
            call()
        except ra.SDKException as error:
            done.append(str(error))


core.vad_set_stream_callback(detector, call_all)
core.vad_stream_feed(session, bytes(3200))
assert len(done) == len(calls), done
assert all("a vad stream callback cannot" in error for error in done), done
assert runtime.vad() is other

done.clear()
core.vad_set_stream_callback(detector, on_later_event)
core.vad_stream_feed(session, bytes(3200))
assert done == ["event for the new callback"], "the detector works as before"

vad.unload()
voice.close()
for call in (lambda: vad.process([0.0]), lambda: core.process_voice_turn(agent, b"")):
    try:
        call()
    except RuntimeError as error:
        done.append(str(error))
assert done[1:] == ["invalid vad handle", "invalid voice agent handle"], done
ra.reset()
"""
)


@requires_native
def test_a_callback_cannot_free_what_waits_for_it(tmp_path) -> None:
    run_python(FREE_IN_THE_CALLBACK, home=tmp_path)


LOAD_A_MODEL = (
    START_A_FEED
    + """
try:
    core.load_vad_model(detector, "no-such-model.onnx")
except Exception:
    done.append("not loaded")
go_on.set()
core.vad_stream_feed(session, noise)
assert done == ["not loaded", "event", "event"], done
ra.reset()
"""
)


@requires_native
def test_a_detector_still_reports_after_a_model_load(tmp_path) -> None:
    run_python(LOAD_A_MODEL, home=tmp_path)


UNLOAD_DURING_A_FEED = (
    START_A_FEED
    + """
feeding.start()
assert in_event.wait(5), "the callback did not run"
unloading = threading.Thread(target=lambda: done.append(core.unload_vad(detector)))
unloading.start()
unloading.join(0.2)
go_on.set()
feeding.join()
unloading.join()
assert done == ["event", "event", None], done
ra.reset()
"""
)


@requires_native
def test_an_unload_waits_for_the_feed(tmp_path) -> None:
    run_python(UNLOAD_DURING_A_FEED, home=tmp_path)


UNLOAD_IN_A_FINALIZER = """
import sys
import weakref

import runanywhere as ra
from runanywhere._runtime import runtime

ra.initialize()
core = runtime.core()
detector = core.create_vad(0.01)


def on_event(event):
    pass


def unload():
    core.unload_vad(detector)
    unloaded.append(detector)


unloaded = []
weakref.finalize(on_event, unload)
core.vad_set_stream_callback(detector, on_event)
del on_event
free_callback = {
    "replaced": lambda: core.vad_set_stream_callback(detector, print),
    "still set at a reset": ra.reset,
}[sys.argv[1]]
free_callback()
assert unloaded == [detector], unloaded
ra.reset()
"""


@requires_native
@pytest.mark.parametrize("callback", ["replaced", "still set at a reset"])
def test_a_callback_is_freed_and_can_unload_the_detector(callback: str, tmp_path) -> None:
    run_python(UNLOAD_IN_A_FINALIZER, callback, home=tmp_path)

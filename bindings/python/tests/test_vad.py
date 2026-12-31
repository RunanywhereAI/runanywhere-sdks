"""The voice activity detector of the native module: what it hears, and when it is freed."""

from __future__ import annotations

import pytest

from conftest import requires_native, run_python

DETECT_IN_A_SHORT_RECORDING = """
import numpy as np

import runanywhere as ra
from runanywhere import AudioInput, VadOptions

ra.initialize()
rng = np.random.default_rng(1)
room = rng.normal(0, 0.002, 16000).astype(np.float32)
speech = room.copy()
speech[6400:11200] += 0.1 * np.sin(np.arange(4800) * 0.1).astype(np.float32)
quiet = room.copy()  # two quiet words, the first one from the first sample
for start in (0, 8000):
    quiet[start : start + 4800] += 0.017 * np.sin(np.arange(4800) * 0.1).astype(np.float32)


def segments(samples, **options):
    options = VadOptions(prefix_padding_ms=100, **options)
    result = ra.vad.detect(AudioInput.float32(samples, 16000), options)
    return [(segment.start_ms, segment.end_ms) for segment in result.segments]


# The result does not depend on the recordings before it.
for _ in range(2):
    assert segments(room) == [], "a quiet room"
    assert segments(speech) == [(300, 1000)], segments(speech)
    assert segments(speech[6400:11200]) == [(0, 300)], "speech from the first sample to the last"
    assert segments(quiet) == [(0, 1000)], "quiet speech from the first sample"
    for pause_ms in (100, 50):
        word = quiet[: 4800 + pause_ms * 16]
        assert segments(word) == [(0, 300 + pause_ms)], f"a quiet word, a pause of {pause_ms} ms"
    assert segments(speech, activation_threshold=0.5) == [], "louder than this recording"
    assert segments(np.zeros(0, np.float32)) == []
kinds = [event.kind.name for event in ra.vad.detect_stream([AudioInput.float32(speech, 16000)])]
assert kinds == ["SPEECH_STARTED", "SPEECH_ENDED"], kinds
ra.reset()
"""


@requires_native
def test_a_short_recording_is_heard_from_its_start(tmp_path) -> None:
    run_python(DETECT_IN_A_SHORT_RECORDING, home=tmp_path)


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
    except (ra.SDKException, RuntimeError) as error:
        done.append(str(error))
assert "detector is unloaded" in done[1] and done[2:] == ["invalid voice agent handle"], done
ra.reset()
"""
)


@requires_native
def test_a_callback_cannot_free_what_waits_for_it(tmp_path) -> None:
    run_python(FREE_IN_THE_CALLBACK, home=tmp_path)


USE_THE_RUNTIME_IN_THE_CALLBACK = (
    START_A_FEED
    + """
import os

from runanywhere._handles import Vad
from runanywhere.inputs import ModelCategory

category = ModelCategory.VOICE_ACTIVITY_DETECTION
if sys.argv[1] in ("replaces the detector", "resets the runtime"):
    runtime._put(category, "another detector", Vad(core, detector))
model = os.path.join(os.environ["RUNANYWHERE_HOME"], "model.onnx")
open(model, "w").close()
wait_for_the_callback = {
    "replaces the detector": runtime.vad,
    "loads a detector": lambda: runtime.vad(model),
    "starts a voice agent": lambda: runtime.create_voice_agent(model, model, model),
    "resets the runtime": ra.reset,
}[sys.argv[1]]

calls = [runtime.vad, runtime.unload, ra.reset]
if sys.argv[1] != "resets the runtime":  # which does not keep the lock while it waits
    calls.append(runtime.device_id)


def use_the_runtime(event):
    in_event.set()
    go_on.wait(5)
    for call in calls:
        try:
            call()
        except ra.SDKException as error:
            done.append(str(error))


def wait():
    try:
        wait_for_the_callback()
    except Exception:
        pass  # the model is an empty file


core.vad_set_stream_callback(detector, use_the_runtime)
feeding = threading.Thread(target=core.vad_stream_feed, args=(session, bytes(3200)))
feeding.start()
assert in_event.wait(5), "the callback did not run"
waiting = threading.Thread(target=wait)
waiting.start()
waiting.join(0.2)
assert waiting.is_alive(), "it did not wait for the callback"
go_on.set()
feeding.join()
waiting.join()
assert len(done) == len(calls), done
assert all("a vad stream callback cannot" in error for error in done), done
if sys.argv[1] == "replaces the detector":
    assert runtime.resident_id(category) == "builtin-energy-vad"
ra.reset()
"""
)


@requires_native
@pytest.mark.parametrize(
    "other",
    ["replaces the detector", "loads a detector", "starts a voice agent", "resets the runtime"],
)
def test_a_callback_does_not_wait_for_a_thread_that(other: str, tmp_path) -> None:
    run_python(USE_THE_RUNTIME_IN_THE_CALLBACK, other, home=tmp_path)


DETECT_IN_THE_CALLBACK = (
    START_A_FEED
    + """
import numpy as np

from runanywhere._handles import Vad
from runanywhere.inputs import ModelCategory

recording = ra.AudioInput.float32(np.zeros(16000, np.float32), 16000)
runtime._put(ModelCategory.VOICE_ACTIVITY_DETECTION, "loaded", Vad(core, detector))


def detect(event):
    for model in (None, "loaded"):
        try:
            ra.vad.detect(recording, ra.VadOptions(model=model))
        except ra.SDKException as error:
            done.append(error.code.name)


core.vad_set_stream_callback(detector, detect)
core.vad_stream_feed(session, bytes(3200))
core.vad_stream_feed(session, bytes(3200))
assert done == ["INVALID_STATE"] * 4, "the callback was replaced, or a recording was read"
assert core.create_vad(0.01) == detector + 1, "a detector was left behind"
ra.reset()
"""
)


@requires_native
def test_a_callback_cannot_look_for_speech_in_a_recording(tmp_path) -> None:
    run_python(DETECT_IN_THE_CALLBACK, home=tmp_path)


RESET_DURING_A_RECORDING = """
import sys

import numpy as np

import runanywhere as ra
from runanywhere._runtime import runtime

recording = ra.AudioInput.float32(np.zeros(16000, np.float32), 16000)
ra.initialize()
core = runtime.core()
name = sys.argv[1]
step = getattr(core, name)


def step_after_a_reset(*args):
    setattr(core, name, step)
    ra.reset()
    return step(*args)


setattr(core, name, step_after_a_reset)
try:
    ra.vad.detect(recording)
except ra.SDKException:
    pass
else:
    raise AssertionError("the recording did not end with an error")
assert getattr(core, name) is step, "the recording did not come to this step"
ra.initialize()
assert ra.vad.detect(recording).segments == []
ra.reset()
"""


@requires_native
@pytest.mark.parametrize(
    "step",
    [
        "vad_process",
        "vad_set_stream_callback",
        "vad_stream_start",
        "vad_stream_feed",
        "vad_stream_stop",
    ],
)
def test_a_reset_ends_a_recording_with_an_error(step: str, tmp_path) -> None:
    run_python(RESET_DURING_A_RECORDING, step, home=tmp_path)


START_DURING_A_RESET = (
    START_A_FEED
    + """
feeding.start()
assert in_event.wait(5), "the callback did not run"
resetting = threading.Thread(target=lambda: (ra.reset(), done.append("reset")))
resetting.start()
resetting.join(0.2)
assert resetting.is_alive(), "it did not wait for the callback"
try:
    ra.initialize()
except ra.SDKException as error:
    done.append(error.code)
go_on.set()
feeding.join()
resetting.join()
assert done == ["event", ra.ErrorCode.INVALID_STATE, "event", "reset"], done
assert not ra.is_ready()
ra.initialize()
runtime.vad().process([0.0] * 1600)
ra.reset()
"""
)


@requires_native
def test_a_start_during_a_reset_is_refused(tmp_path) -> None:
    run_python(START_DURING_A_RESET, home=tmp_path)


WAIT_IN_THE_CALLBACK = (
    START_A_FEED
    + """
def use_the_runtime(event):
    in_event.set()
    done.append(runtime.device_id())


core.vad_set_stream_callback(detector, use_the_runtime)
feeding = threading.Thread(target=core.vad_stream_feed, args=(session, bytes(3200)))
unloading = threading.Thread(target=runtime.unload)
with runtime._lock:  # as a thread that loads a language model
    unloading.start()  # it waits for the lock too, and has nothing to free yet
    feeding.start()
    assert in_event.wait(5), "the callback did not run"
    feeding.join(0.2)
    assert feeding.is_alive(), "the callback did not wait"
feeding.join()
unloading.join()
assert done == [runtime.device_id()], done
ra.reset()
"""
)


@requires_native
def test_a_callback_waits_for_a_thread_that_changes_no_detector(tmp_path) -> None:
    run_python(WAIT_IN_THE_CALLBACK, home=tmp_path)


LOAD_A_MODEL = (
    START_A_FEED
    + """
try:
    core.load_vad_model(detector, "no-such-model.onnx")
except ra.SDKException:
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


USE_THE_DETECTOR_DURING_A_LOAD = (
    START_A_FEED
    + """
def use_the_detector(event):
    in_event.set()
    go_on.wait(5)
    core.vad_set_threshold(detector, 0.02)
    done.append(core.vad_is_active(detector))
    done.append(core.vad_process(detector, array.array("f", [0.0] * 1600)))


def load():
    try:
        core.load_vad_model(detector, "no-such-model.onnx")
    except ra.SDKException:
        done.append("not loaded")


core.vad_set_stream_callback(detector, use_the_detector)
feeding = threading.Thread(target=core.vad_stream_feed, args=(session, bytes(3200)))
feeding.start()
assert in_event.wait(5), "the callback did not run"
loading = threading.Thread(target=load)
loading.start()
loading.join(0.2)
assert loading.is_alive(), "the load did not wait for the callback"
go_on.set()
feeding.join()
loading.join()
assert done == [False, False, "not loaded"], done
ra.reset()
"""
)


@requires_native
def test_a_callback_can_use_a_detector_that_waits_to_load(tmp_path) -> None:
    run_python(USE_THE_DETECTOR_DURING_A_LOAD, home=tmp_path)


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


REFUSE_A_DETECTOR_DURING_A_FEED = (
    START_A_FEED
    + """
def refuse():
    try:
        core.create_vad(2.0)
    except ra.SDKException:
        done.append("refused")


feeding.start()
assert in_event.wait(5), "the callback did not run"
refusing = threading.Thread(target=refuse)
refusing.start()
refusing.join(0.2)
assert refusing.is_alive(), "the refused detector did not wait"
go_on.set()
feeding.join()
refusing.join()
assert sorted(done) == ["event", "event", "refused"], done
ra.reset()
"""
)


@requires_native
def test_a_refused_detector_waits_for_the_feed(tmp_path) -> None:
    run_python(REFUSE_A_DETECTOR_DURING_A_FEED, home=tmp_path)


REFUSED_VAD_CALLS = """
import numpy as np

import runanywhere as ra
from runanywhere._runtime import runtime

ra.initialize()
core = runtime.core()
detector = core.create_vad(0.01)
core.vad_reset(detector)
refused = []
for call, *args in (
    (core.vad_set_threshold, detector, 2.0),
    (core.vad_set_threshold, detector + 1, 0.02),
    (core.vad_reset, detector + 1),
    (core.vad_process, detector + 1, np.zeros(1600, np.float32)),
    (core.vad_set_stream_callback, detector + 1, print),
    (core.vad_stream_start, detector + 1, b""),
    (core.create_vad, 2.0),
):
    try:
        call(*args)
    except ra.SDKException:
        refused.append(call.__name__)
assert len(refused) == 7, refused
ra.reset()
"""


@requires_native
def test_a_refused_vad_call_is_an_sdk_exception(tmp_path) -> None:
    run_python(REFUSED_VAD_CALLS, home=tmp_path)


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

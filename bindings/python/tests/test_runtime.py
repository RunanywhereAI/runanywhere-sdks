"""Core lifecycle and the ``models`` namespace, over a fake native core.

Replaces the old instantiable-client tests: the v3 surface is module-level
``initialize`` / ``reset`` plus one resident model per category.
"""

from __future__ import annotations

import os
import sys
import threading

_PKG_PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _PKG_PARENT not in sys.path:
    sys.path.insert(0, _PKG_PARENT)

import pytest  # noqa: E402

from conftest import requires_native, run_python  # noqa: E402

import runanywhere as ra  # noqa: E402
from runanywhere import (  # noqa: E402
    ErrorCode,
    InferenceFramework,
    LoadOptions,
    ModelCategory,
    SDKException,
)
from runanywhere._runtime import BUILTIN_VAD_ID, runtime  # noqa: E402
from runanywhere.catalog import CATALOG  # noqa: E402
from runanywhere.download import models_root, projector_for  # noqa: E402


# --------------------------------------------------------------------------- lifecycle
def test_initialize_is_idempotent(sdk) -> None:
    assert ra.is_ready() is True
    ra.initialize()  # a second call is a no-op
    assert sdk.count("initialize") == 1


def test_initialize_passes_home_dirs(fake_core, monkeypatch, tmp_path) -> None:
    home = str(tmp_path / "home")
    monkeypatch.setenv("RUNANYWHERE_HOME", home)
    ra.initialize()
    try:
        assert fake_core.args_of("initialize") == (os.path.join(home, "secure"), home)
    finally:
        ra.reset()


def test_reset_unloads_models_and_shuts_down(sdk, gguf) -> None:
    ra.models.load(gguf)
    ra.reset()
    assert sdk.count("unload_model") == 1
    assert sdk.count("shutdown") == 1
    assert ra.is_ready() is False


@pytest.mark.parametrize("step", ["unload_model", "shutdown"])
def test_initialize_during_a_reset_is_refused(sdk, gguf, monkeypatch, step: str) -> None:
    """The reset would undo it, so it must not look like a start that worked."""
    is_waiting = threading.Event()
    go_on = threading.Event()

    def wait(*_args: object) -> None:
        is_waiting.set()
        go_on.wait(5)

    ra.models.load(gguf)
    monkeypatch.setattr(sdk, step, wait)
    resetting = threading.Thread(target=ra.reset)
    resetting.start()
    assert is_waiting.wait(5)
    try:
        with pytest.raises(SDKException) as error:
            ra.initialize()
    finally:
        go_on.set()
        resetting.join()
    assert error.value.code == ErrorCode.INVALID_STATE
    assert ra.is_ready() is False
    ra.initialize()
    assert ra.is_ready() is True


def test_initialize_works_after_a_reset_that_failed(sdk, monkeypatch) -> None:
    with monkeypatch.context() as patch:
        patch.setattr(sdk, "shutdown", lambda: 1 / 0)
        with pytest.raises(ZeroDivisionError):
            ra.reset()
    ra.initialize()
    assert ra.is_ready() is True


# Writes the calls that the core got, after all else that runs at the end of the program.
PROGRAM_WITH_A_FAKE_CORE = """
import asyncio, atexit, sys, threading
from pathlib import Path

log, tests, model = sys.argv[1:]
sys.path.insert(0, tests)
from fake_core import FakeCore
import runanywhere as ra
from runanywhere import _native
from runanywhere._runtime import runtime

runtime_module = sys.modules["runanywhere._runtime"]
core = FakeCore()
_native.get_core = lambda: core
atexit.register(lambda: Path(log).write_text(" ".join(name for name, _ in core.calls)))
ra.initialize()
"""


def _calls_of_a_program(code: str, model: str, tmp_path) -> list:
    log = tmp_path / "calls"
    tests = os.path.dirname(os.path.abspath(__file__))
    run_python(PROGRAM_WITH_A_FAKE_CORE + code, str(log), tests, model, home=tmp_path)
    return log.read_text().split()


def test_the_end_of_a_program_resets_without_loaded_models(gguf, tmp_path) -> None:
    assert _calls_of_a_program("", gguf, tmp_path) == ["initialize", "shutdown"]


def test_the_end_of_a_program_resets_once(gguf, tmp_path) -> None:
    code = "ra.reset(); ra.initialize(); ra.models.load(model)"
    calls = _calls_of_a_program(code, gguf, tmp_path)
    assert calls[-4:] == ["load_model", "lora_list_proto", "unload_model", "shutdown"]
    assert calls.count("shutdown") == 2  # the one of the program, and the one at its end
    assert "cancel_generate" not in calls


def test_the_end_of_a_program_after_a_reset_does_nothing(gguf, tmp_path) -> None:
    calls = _calls_of_a_program("ra.models.load(model); ra.reset()", gguf, tmp_path)
    assert calls.count("unload_model") == calls.count("shutdown") == 1


@pytest.mark.parametrize(
    "setup, cancel, unload",
    [
        (
            "stream = runtime.llm(model).generate('Hi', {})\nnext(stream)",
            "cancel_generate",
            "unload_model",
        ),
        (
            "loop = asyncio.new_event_loop()\n"
            "stream = runtime.llm(model).agenerate('Hi', {})\n"
            "loop.run_until_complete(stream.__anext__())",
            "cancel_generate",
            "unload_model",
        ),
        (
            "from runanywhere._handles import VLMModel\n"
            "vlm = VLMModel(core, core.load_vlm_model(model, model, 'vision', None))\n"
            "runtime._put(ra.ModelCategory.VISION, 'vision', vlm)\n"
            "stream = vlm.generate('a.png', 'Hi', {})\n"
            "next(stream)",
            "cancel_generate_vlm",
            "unload_vlm_model",
        ),
        (
            "from runanywhere._handles import VLMModel\n"
            "vlm = VLMModel(core, core.load_vlm_model(model, model, 'vision', None))\n"
            "runtime._put(ra.ModelCategory.VISION, 'vision', vlm)\n"
            "loop = asyncio.new_event_loop()\n"
            "stream = vlm.agenerate('a.png', 'Hi', {})\n"
            "loop.run_until_complete(stream.__anext__())",
            "cancel_generate_vlm",
            "unload_vlm_model",
        ),
    ],
    ids=["llm-sync", "llm-async", "vlm-sync", "vlm-async"],
)
def test_the_end_of_a_program_cancels_an_open_stream(
    setup, cancel, unload, gguf, tmp_path
) -> None:
    """The unload waits for the end of the stream, which nobody reads any more."""
    code = f"core.generates_until_stopped = True\n{setup}\n"
    calls = _calls_of_a_program(code, gguf, tmp_path)
    assert calls.index(cancel) < calls.index(unload) < calls.index("shutdown")


def test_the_end_of_a_program_cancels_an_open_session(gguf, tmp_path) -> None:
    code = """
from runanywhere._handles import VoiceAgent
from runanywhere.api.rag import RagSession
core.rag_cancel = lambda handle: core._record("rag_cancel", handle)
runtime.track_session(VoiceAgent(core, 1, ("stt", "llm", "tts")))
runtime.track_session(RagSession(core, 2, "llm", ("emb", "llm")))
"""
    assert _calls_of_a_program(code, gguf, tmp_path)[-2:] == ["rag_cancel", "shutdown"]


def test_a_thread_that_keeps_the_lock_does_not_keep_the_program_alive(gguf, tmp_path) -> None:
    code = """
runtime_module._EXIT_WAIT_S = 0.1
is_held = threading.Event()
def download():
    with runtime._lock:
        is_held.set()
        threading.Event().wait()
threading.Thread(target=download, daemon=True).start()
is_held.wait()
"""
    assert "shutdown" not in _calls_of_a_program(code, gguf, tmp_path)


def test_reset_before_initialize_is_noop(fake_core) -> None:
    ra.reset()
    assert fake_core.count("shutdown") == 0


def test_model_refresh_is_noop_before_initialize(fake_core) -> None:
    """Refresh does not call the native bridge before runtime initialization."""
    ra.models.refresh()
    assert fake_core.count("refresh_model_registry") == 0


def test_version_requires_initialize(fake_core) -> None:
    with pytest.raises(SDKException) as error:
        ra.version()
    assert error.value.code == ErrorCode.NOT_INITIALIZED


def test_version_and_backends(sdk) -> None:
    assert ra.version() == "fake-0"
    assert ra.backends() == ["llamacpp", "onnx", "sherpa"]


def test_capabilities_before_initialize_reports_new_modalities_unavailable(
    fake_core,
) -> None:
    caps = ra.capabilities()
    for name in ("lora", "diarization", "segmentation", "voice", "images"):
        assert name not in caps.modalities
    names = {c.name for c in caps.unavailable}
    for name in ("lora", "diarization", "segmentation", "voice", "images"):
        assert name in names


def test_capabilities_reports_bound_modalities_when_the_core_exports_them(sdk) -> None:
    # The fake core simulates a build with lora/diarization/segmentation/voice/images bound.
    caps = ra.capabilities()
    for name in ("lora", "diarization", "segmentation", "voice", "images"):
        assert name in caps.modalities
    names = {c.name for c in caps.unavailable}
    for name in ("lora", "diarization", "segmentation", "images"):
        assert name not in names
    # File-PCM voice works; mic remains an honest gap.
    assert "voice.microphone" in names


def test_capabilities_is_honest_about_an_unrebuilt_core(sdk, monkeypatch) -> None:
    # An old native _core built before these bindings existed simply lacks the attribute
    # (methods live on the class, not the instance, so patch the class).
    monkeypatch.delattr(type(sdk), "lora_register_proto")
    monkeypatch.delattr(type(sdk), "load_diarization_model")
    monkeypatch.delattr(type(sdk), "load_segmentation_model")
    monkeypatch.delattr(type(sdk), "create_voice_agent")
    monkeypatch.delattr(type(sdk), "load_diffusion_model")
    caps = ra.capabilities()
    for name in ("lora", "diarization", "segmentation", "voice", "images"):
        assert name not in caps.modalities
    reasons = {c.name: c.reason for c in caps.unavailable}
    assert "rebuild the native extension" in reasons["lora"]
    assert "rebuild the native extension" in reasons["diarization"]
    assert "rebuild the native extension" in reasons["segmentation"]
    assert "rebuild the native extension" in reasons["voice"]
    assert "RAC_HAVE_BACKEND_NEURT" in reasons["images"]


def test_device_id_is_stable_and_persisted(sdk, tmp_path) -> None:
    first = ra.device_id()
    runtime._device_id = None  # force a re-read from disk
    assert ra.device_id() == first
    assert os.path.exists(os.path.join(str(tmp_path / "home"), "device_id"))


def test_generate_before_initialize_raises_not_initialized(fake_core, gguf) -> None:
    from runanywhere import LlmOptions

    with pytest.raises(SDKException) as error:
        ra.llm.generate("hi", LlmOptions(model=gguf))
    assert error.value.code == ErrorCode.NOT_INITIALIZED
    assert fake_core.count("load_model") == 0


# --------------------------------------------------------------------------- models namespace
def test_load_puts_the_model_in_its_category(sdk, gguf) -> None:
    ra.models.load(gguf)
    assert sdk.count("load_model") == 1
    assert runtime.resident_id(ModelCategory.LANGUAGE) == gguf
    state = ra.models.state()
    assert ModelCategory.LANGUAGE in state.loaded
    assert state.storage_free_bytes >= 0


def test_loading_a_second_id_swaps_the_resident_model(sdk, gguf, tmp_path) -> None:
    other = tmp_path / "other.gguf"
    other.write_bytes(b"gguf")
    ra.models.load(gguf)
    ra.models.load(str(other))
    assert sdk.count("load_model") == 2
    assert sdk.count("unload_model") == 1
    assert runtime.resident_id(ModelCategory.LANGUAGE) == str(other)


def test_unload_category_and_all(sdk, gguf) -> None:
    ra.models.load(gguf)
    ra.models.unload_all(ModelCategory.LANGUAGE)
    assert sdk.count("unload_model") == 1
    assert runtime.resident_id(ModelCategory.LANGUAGE) is None
    ra.models.unload_all()  # nothing resident — must not raise


def test_unload_by_id_is_idempotent_and_scoped_to_that_model(sdk, gguf) -> None:
    ra.models.load(gguf)
    ra.models.unload("some-other-id")  # not resident — must not raise or unload gguf
    assert runtime.resident_id(ModelCategory.LANGUAGE) == gguf
    ra.models.unload(gguf)
    assert sdk.count("unload_model") == 1
    assert runtime.resident_id(ModelCategory.LANGUAGE) is None
    ra.models.unload(gguf)  # already unloaded — must not raise


def test_no_other_language_model_loads_before_the_stream_of_this_one_ends(
    sdk, gguf, tmp_path, monkeypatch
) -> None:
    other = tmp_path / "other.gguf"
    other.write_bytes(b"gguf")
    is_waiting, stream_ended = threading.Event(), threading.Event()

    def wait(_handle: int) -> None:
        is_waiting.set()
        stream_ended.wait(5)

    ra.models.load(gguf)
    monkeypatch.setattr(sdk, "unload_model", wait)
    unloading = threading.Thread(target=ra.models.unload, args=(gguf,))
    loading = threading.Thread(target=ra.models.load, args=(str(other),))
    unloading.start()
    assert is_waiting.wait(5)
    loading.start()
    loading.join(0.1)
    assert sdk.count("load_model") == 1
    stream_ended.set()
    unloading.join()
    loading.join()
    assert sdk.count("load_model") == 2


def test_unload_by_id_releases_a_model_with_two_categories(sdk, gguf, tmp_path) -> None:
    from runanywhere import ModelRegistration

    (tmp_path / "mmproj-model.gguf").write_bytes(b"gguf")
    ra.models.register(ModelRegistration("eyes", ModelCategory.VISION, path=gguf))
    runtime.llm("eyes")
    ra.models.load("eyes")
    assert set(ra.models.state().loaded) == {ModelCategory.LANGUAGE, ModelCategory.VISION}
    other = tmp_path / "other.gguf"
    for name in ("other.gguf", "mmproj-other.gguf"):
        (tmp_path / name).write_bytes(b"gguf")

    def load_another(_event) -> None:
        off()
        runtime.vlm(str(other))

    off = ra.events.on(load_another)  # at the first event, and the unload must leave it alone
    ra.models.unload("eyes")
    assert runtime.resident_id(ModelCategory.LANGUAGE) is None
    assert runtime.resident_id(ModelCategory.VISION) == str(other)
    ra.models.unregister("eyes")


@pytest.mark.parametrize("category", [ModelCategory.LANGUAGE, ModelCategory.VISION])
def test_a_late_close_leaves_the_next_model_with_the_same_id_alone(
    category, sdk, gguf, tmp_path
) -> None:
    from runanywhere import ModelRegistration

    (tmp_path / "mmproj-model.gguf").write_bytes(b"gguf")
    ra.models.register(ModelRegistration("mine", ModelCategory.VISION, path=gguf))
    first = ra.models.load("mine")
    ra.models.unload("mine")
    ra.models.register(ModelRegistration("mine", category, path=gguf, label="another"))
    second = ra.models.load("mine")
    first.close()
    assert runtime.resident_id(category) == "mine"
    second.close()
    assert runtime.resident_id(category) is None
    ra.models.unregister("mine")


def test_load_options_are_rejected_until_the_bridge_carries_them(sdk, gguf) -> None:
    with pytest.raises(SDKException) as error:
        ra.models.load(gguf, LoadOptions(context_length=4096))
    assert error.value.code == ErrorCode.FEATURE_NOT_AVAILABLE
    assert "context_length" in str(error.value)


def test_load_unknown_category_is_rejected(sdk, tmp_path) -> None:
    mystery = tmp_path / "weights.bin"
    mystery.write_bytes(b"x")
    with pytest.raises(SDKException) as error:
        ra.models.load(str(mystery))
    assert error.value.code == ErrorCode.INVALID_INPUT


def test_loading_a_path_that_does_not_exist_is_reported(sdk, tmp_path) -> None:
    with pytest.raises(SDKException):
        ra.models.load(str(tmp_path / "no" / "such" / "model.gguf"))


def test_using_a_handle_after_unload_raises_instead_of_crashing(sdk, gguf) -> None:
    ra.models.load(gguf)
    handle = runtime.llm()
    ra.models.unload_all(ModelCategory.LANGUAGE)
    with pytest.raises(SDKException) as error:
        list(handle.generate("after unload", {}))
    assert error.value.code == ErrorCode.INVALID_STATE


def test_list_and_get_describe_catalog_models(fake_core) -> None:
    from runanywhere import ModelFilter

    infos = ra.models.list()
    assert infos and all(info.id for info in infos)
    language = ra.models.list(ModelFilter(category=ModelCategory.LANGUAGE))
    assert language and all(i.category == ModelCategory.LANGUAGE for i in language)
    assert ra.models.get("no-such-model") is None
    assert ra.models.get(infos[0].id).id == infos[0].id


def test_a_list_reads_the_folder_of_each_model_once(sdk, tmp_path, monkeypatch) -> None:
    from runanywhere import ModelRegistration

    ra.models.register(ModelRegistration("mine", ModelCategory.LANGUAGE, path=str(tmp_path)))
    read: list = []
    monkeypatch.setattr("runanywhere.download._dir_size", lambda folder: read.append(folder) or 7)
    infos = {info.id: info for info in ra.models.list()}
    assert len(read) == len(set(read)) == len(infos) == len(CATALOG)
    assert (infos["mine"].downloaded, infos["mine"].size_bytes) == (True, 7)
    read.clear()
    ra.models.get("mine")
    assert read == [str(tmp_path)]
    # What the app keeps in its own folder is not storage of the SDK.
    assert ra.models.state().storage_used_bytes == 7 * (len(CATALOG) - 1)


def test_model_refresh_serializes_options(sdk) -> None:
    """Refresh options are serialized into the native protobuf request."""
    from runanywhere import ModelRefreshOptions
    from runanywhere._proto import model_types_pb2

    ra.models.refresh(
        ModelRefreshOptions(
            rescan_local=False,
            include_remote_catalog=True,
            prune_orphans=True,
        )
    )

    (request_bytes,) = sdk.args_of("refresh_model_registry")
    request = model_types_pb2.ModelRegistryRefreshRequest()
    request.ParseFromString(request_bytes)
    assert request.rescan_local is False
    assert request.include_remote_catalog is True
    assert request.prune_orphans is True
    assert request.include_downloaded_state is True


def test_model_refresh_logs_native_failures_without_raising(sdk, monkeypatch, caplog) -> None:
    """Operational native refresh failures are logged and contained."""

    def fail_refresh(_request_bytes: bytes) -> bytes:
        raise RuntimeError("native refresh failed")

    monkeypatch.setattr(sdk, "refresh_model_registry", fail_refresh)
    ra.models.refresh()

    assert "models.refresh failed" in caplog.text


def test_model_refresh_requires_native_refresh_abi(sdk, monkeypatch) -> None:
    """An extension without the refresh symbol reports NOT_IMPLEMENTED."""
    monkeypatch.delattr(type(sdk), "refresh_model_registry")

    with pytest.raises(SDKException) as error:
        ra.models.refresh()

    assert error.value.code == ErrorCode.NOT_IMPLEMENTED
    assert "rac_model_registry_refresh_proto" in str(error.value)


def test_model_refresh_contains_core_acquisition_race(sdk, monkeypatch, caplog) -> None:
    """A concurrent reset between readiness and core lookup is best-effort."""
    from runanywhere._runtime import runtime

    monkeypatch.setattr(type(runtime), "is_ready", property(lambda _self: True))

    def reset_before_core_lookup():
        """Simulate reset clearing the native core after the readiness check."""
        raise SDKException.not_initialized("runtime reset during refresh")

    monkeypatch.setattr(runtime, "core", reset_before_core_lookup)
    ra.models.refresh()

    assert "models.refresh failed" in caplog.text


def test_async_model_refresh_serializes_default_options(sdk) -> None:
    """The async API sends the same default request as the sync API."""
    import asyncio

    from runanywhere._proto import model_types_pb2

    asyncio.run(ra.models.arefresh())

    (request_bytes,) = sdk.args_of("refresh_model_registry")
    request = model_types_pb2.ModelRegistryRefreshRequest()
    request.ParseFromString(request_bytes)
    assert request.rescan_local is True
    assert request.include_remote_catalog is False
    assert request.prune_orphans is False
    assert request.include_downloaded_state is True


def test_aload_puts_the_model_in_its_category(sdk, gguf) -> None:
    import asyncio

    asyncio.run(ra.models.aload(gguf))
    assert runtime.resident_id(ModelCategory.LANGUAGE) == gguf


def test_adownload_reports_completion(sdk, gguf) -> None:
    import asyncio

    from runanywhere import DownloadEventKind

    async def run():
        return [event async for event in ra.models.adownload(gguf)]

    events = asyncio.run(run())
    assert events[-1].kind == DownloadEventKind.COMPLETED


def test_register_local_path_writes_the_native_registry(sdk, gguf) -> None:
    from runanywhere import ModelRegistration

    info = ra.models.register(
        ModelRegistration(id="my-llm", category=ModelCategory.LANGUAGE, path=gguf)
    )
    assert info.id == "my-llm" and info.downloaded is True
    model_id, path, framework, category = sdk.args_of("register_model")
    assert (model_id, path) == ("my-llm", gguf)
    assert category == int(ModelCategory.LANGUAGE)
    ra.models.unregister("my-llm")


@pytest.mark.parametrize(
    ("category", "chosen", "expected"),
    [
        (ModelCategory.LANGUAGE, None, InferenceFramework.LLAMACPP),
        (ModelCategory.LANGUAGE, InferenceFramework.MLX, InferenceFramework.MLX),
        (ModelCategory.SPEECH_RECOGNITION, None, InferenceFramework.SHERPA),
        (ModelCategory.SPEECH_RECOGNITION, InferenceFramework.ONNX, InferenceFramework.ONNX),
        (ModelCategory.VOICE_ACTIVITY_DETECTION, None, InferenceFramework.SHERPA),
        (ModelCategory.EMBEDDING, None, InferenceFramework.LLAMACPP),  # for a GGUF
    ],
)
def test_a_registered_model_keeps_its_engine(category, chosen, expected, sdk, gguf) -> None:
    from runanywhere import BackendPreference, ModelRegistration

    info = ra.models.register(ModelRegistration("mine", category, path=gguf, framework=chosen))
    assert info.framework == expected
    assert sdk.args_of("register_model")[2] == int(expected)
    loaded = ra.models.load("mine")
    if chosen is None:
        assert (loaded.requested_backend, loaded.actual_backend) == (None, expected)
    else:  # the core may take another one
        assert (loaded.requested_backend, loaded.actual_backend) == (BackendPreference(chosen), None)


def test_the_core_knows_the_engine_of_a_download_before_it_loads(sdk) -> None:
    from runanywhere import ModelRegistration

    category, onnx = ModelCategory.SPEECH_RECOGNITION, InferenceFramework.ONNX
    url = "https://example.com/a.onnx"
    ra.models.register(ModelRegistration("mine", category, url=url, framework=onnx))
    path = os.path.join(models_root(), "mine", "a.onnx")
    os.makedirs(os.path.dirname(path))
    open(path, "wb").close()
    ra.models.load("mine")
    names = ("register_model", "load_stt_model")
    assert [call for call in sdk.calls if call[0] in names] == [
        ("register_model", ("mine", path, int(onnx), int(category))),
        ("load_stt_model", (path, "mine", None)),
    ]
    ra.models.unload("mine")
    ra.models.register(ModelRegistration("mine", category, url=url))  # any engine now
    assert sdk.get_model("mine") is None
    ra.models.load("mine")
    assert sdk.get_model("mine") is None

    sdk.register_model("mine", path, int(onnx), int(category))  # what the core found by itself
    ra.models.unload("mine")
    ra.models.register(ModelRegistration("mine", category, url=url + "?v=2"))
    assert sdk.get_model("mine") is not None


def test_a_reset_takes_the_chosen_engines_out_of_the_core(sdk, gguf) -> None:
    from runanywhere import ModelRegistration

    for id, engine in (("gone", InferenceFramework.COREML), ("kept", InferenceFramework.MLX)):
        ra.models.register(
            ModelRegistration(id, ModelCategory.LANGUAGE, path=gguf, framework=engine)
        )
    ra.reset()
    assert sdk.list_models() == []
    ra.models.unregister("gone")
    ra.initialize()
    ra.models.load(gguf)
    assert sdk.list_models() == []
    ra.models.load("kept")
    assert [(model["id"], model["framework"]) for model in sdk.list_models()] == [
        ("kept", int(InferenceFramework.MLX))
    ]


def test_a_registered_path_loads_by_its_id_and_stays_on_disk(sdk, gguf) -> None:
    from runanywhere import ModelRegistration

    ra.models.register(ModelRegistration(id="my-llm", category=ModelCategory.LANGUAGE, path=gguf))
    known = ra.models.get("my-llm")
    assert known is not None and known.downloaded and known.local_path == gguf
    ra.models.load("my-llm")
    assert sdk.args_of("load_model")[:2] == (gguf, "my-llm")
    assert ra.models.state().storage_used_bytes == 0  # it is not one of our downloads
    ra.models.unload("my-llm")
    os.makedirs(os.path.join(models_root(), "my-llm"))  # from a download with this id before
    with pytest.raises(SDKException, match="unregister"):
        ra.models.delete("my-llm")
    ra.models.unregister("my-llm")
    assert ra.models.get("my-llm") is None and os.path.exists(gguf)


def test_a_model_without_a_catalog_type_can_be_registered(sdk, gguf) -> None:
    from runanywhere import ModelRegistration

    category = ModelCategory.SPEAKER_DIARIZATION
    ra.models.register(ModelRegistration(id="who", category=category, path=gguf))
    ra.models.load("who")
    assert sdk.args_of("load_diarization_model") == (gguf, "who")
    ra.models.unload("who")
    ra.models.unregister("who")


def test_a_registered_voice_activity_model_loads_the_path_itself(sdk, tmp_path) -> None:
    from runanywhere import ModelRegistration

    folder = tmp_path / "vad"
    folder.mkdir()
    model = folder / "silero.onnx"
    model.write_bytes(b"onnx")
    for path in (str(model), str(folder)):
        ra.models.register(
            ModelRegistration(id="ears", category=ModelCategory.VOICE_ACTIVITY_DETECTION, path=path)
        )
        ra.models.load("ears")
        loaded = [args for name, args in sdk.calls if name == "load_vad_model"]
        assert loaded[-1][1:3] == (path, "ears")
        ra.models.unload("ears")
        ra.models.unregister("ears")


def test_a_model_loads_from_a_folder_that_cannot_be_listed(sdk, gguf, monkeypatch) -> None:
    def refuse(path: str) -> None:
        raise PermissionError(path)

    monkeypatch.setattr("runanywhere.download.os.listdir", refuse)
    ra.models.load(gguf)
    assert sdk.args_of("load_model")[0] == gguf
    with pytest.raises(SDKException, match="projector") as refused:  # which needs the list
        runtime.vlm(gguf)
    assert refused.value.code == ErrorCode.STORAGE_ERROR


def test_a_registered_vision_model_finds_its_projector(sdk, gguf, tmp_path) -> None:
    from runanywhere import ModelRegistration

    own = ModelRegistration(id="eyes", category=ModelCategory.VISION, path=gguf)
    ra.models.register(own)
    with pytest.raises(SDKException, match="mmproj"):
        ra.models.load("eyes")
    projector = tmp_path / "mmproj-model.gguf"
    projector.write_bytes(b"gguf")
    ra.models.load("eyes")
    assert sdk.args_of("load_vlm_model")[:2] == (gguf, str(projector))
    ra.models.unload("eyes")
    ra.models.unregister("eyes")

    ra.models.register(
        ModelRegistration(id="eyes", category=ModelCategory.VISION, path=str(tmp_path))
    )
    ra.models.load("eyes")
    loads = [args[:2] for name, args in sdk.calls if name == "load_vlm_model"]
    assert loads == [(gguf, str(projector))] * 2
    ra.models.unload("eyes")
    ra.models.unregister("eyes")

    base = "https://example.com/"
    names = ["mmproj-model.gguf", "model.gguf", "model-q8_0.gguf"]
    for files, primary, expected in (
        (names, None, "model.gguf"),
        (names[1:] + names[:1], None, "model.gguf"),
        (names, "model-q8_0.gguf", "model-q8_0.gguf"),
        (["config.json", *names], None, "model.gguf"),
        ([names[0], "m-00002-of-00002.gguf", "m-00001-of-00002.gguf"], None, "m-00001-of-00002.gguf"),
    ):
        ra.models.register(
            ModelRegistration(
                id="eyes",
                category=ModelCategory.VISION,
                files=[base + name for name in files],
                primary=primary,
            )
        )
        assert (CATALOG["eyes"].primary, CATALOG["eyes"].mmproj) == (expected, names[0])
        ra.models.unregister("eyes")


@pytest.mark.parametrize(
    "model, projector",
    [
        ("Cat-VL-2B-Q4_K_M.gguf", "mmproj-Cat-VL-2B-f16.gguf"),
        ("Cat-VL-7B-UD-Q4_K_XL.gguf", "mmproj-Cat-VL-7B-Q8_0.gguf"),
        ("dog.IQ4_XS.gguf", "dog.mmproj-bf16.gguf"),
        ("owl.gguf", "owl-mmproj.gguf"),
        ("ant-Q8_0-00001-of-00002.gguf", "mmproj-ant.gguf"),
    ],
)
def test_a_projector_belongs_to_the_model_with_its_name(model, projector, sdk, tmp_path) -> None:
    from runanywhere import ModelRegistration

    names = """Cat-VL-2B-Q4_K_M.gguf Cat-VL-7B-UD-Q4_K_XL.gguf ant-Q8_0-00001-of-00002.gguf
        ant-Q8_0-00002-of-00002.gguf dog.IQ4_XS.gguf dog.mmproj-bf16.gguf fox.gguf mmproj-ant.gguf
        mmproj-Cat-VL-2B-f16.gguf mmproj-Cat-VL-7B-Q8_0.gguf mmproj-Cat-VL-7B-f16.gguf
        owl-mmproj.gguf owl.gguf""".split()
    for name in names:
        (tmp_path / name).write_bytes(b"gguf")
    files = ["https://example.com/" + name for name in names]
    ra.models.register(ModelRegistration("own", ModelCategory.VISION, path=str(tmp_path / model)))
    ra.models.load("own")
    loaded = [os.path.basename(path) for path in sdk.args_of("load_vlm_model")[:2]]
    assert loaded == [model, projector]
    ra.models.unload("own")
    ra.models.unregister("own")
    ra.models.register(
        ModelRegistration("own", ModelCategory.VISION, files=files, primary=model)
    )
    assert CATALOG["own"].mmproj == projector
    ra.models.unregister("own")


@pytest.mark.parametrize(
    "others, taken",
    [
        ([], None),
        (["dog.gguf"], None),
        (["mmproj-dog.gguf"], "mmproj-dog.gguf"),
        (["cat-f16.gguf", "mmproj-f16.gguf", "mmproj-q8_0.gguf"], "mmproj-q8_0.gguf"),
        (["dog.gguf", "mmproj-dog.gguf", "cat-mmproj.gguf"], "cat-mmproj.gguf"),
    ],
)
def test_the_projector_of_a_model(others, taken) -> None:
    assert projector_for("cat-q4_0.gguf", ["cat-q4_0.gguf", *others]) == taken


@pytest.mark.parametrize(
    "others",
    [
        ["dog.gguf", "mmproj-dog.gguf"],
        ["model.gguf", "mmproj-model-f16.gguf"],
        ["q8_0.gguf", "mmproj-f16.gguf"],
        ["dog.gguf", "mmproj-f16.gguf", "mmproj-q8_0.gguf"],
    ],
)
def test_a_projector_that_can_be_for_another_model_is_refused(others) -> None:
    with pytest.raises(SDKException, match="which projector belongs to cat-q4_0.gguf") as refused:
        projector_for("cat-q4_0.gguf", ["cat-q4_0.gguf", *others])
    assert refused.value.code == ErrorCode.INVALID_ARGUMENT


def test_the_projector_is_looked_for_next_to_the_model_of_an_archive(sdk) -> None:
    from runanywhere import ModelRegistration

    bundle = os.path.join(models_root(), "eyes", "bundle")
    os.makedirs(bundle)
    model, projector = (os.path.join(bundle, name) for name in ("model.gguf", "mmproj-model.gguf"))
    for path in (model, projector):
        with open(path, "wb") as file:
            file.write(b"gguf")
    ra.models.register(
        ModelRegistration(
            id="eyes",
            category=ModelCategory.VISION,
            url="https://example.com/eyes.tar.bz2",
            archive=True,
            primary="bundle/model.gguf",
        )
    )
    ra.models.load("eyes")
    loaded = [os.path.normpath(path) for path in sdk.args_of("load_vlm_model")[:2]]
    assert loaded == [model, projector]
    ra.models.unload("eyes")
    ra.models.delete("eyes")
    ra.models.unregister("eyes")


@pytest.mark.parametrize(
    "category, framework",
    [
        (ModelCategory.MULTIMODAL, InferenceFramework.LLAMACPP),
        (ModelCategory.AUDIO, InferenceFramework.UNKNOWN),
        (ModelCategory.UNKNOWN, InferenceFramework.UNKNOWN),
    ],
)
def test_a_model_without_a_loader_can_be_registered(sdk, gguf, category, framework) -> None:
    from runanywhere import ModelRegistration

    info = ra.models.register(ModelRegistration(id="both", category=category, path=gguf))
    assert (info.category, info.framework) == (category, framework)
    assert sdk.args_of("register_model")[2:] == (int(framework), int(category))
    with pytest.raises(SDKException, match=category.name) as refused:
        ra.models.load("both")
    assert refused.value.code == ErrorCode.NOT_IMPLEMENTED
    ra.models.unregister("both")


def test_only_a_vision_model_looks_for_its_gguf_in_the_files(fake_core) -> None:
    from runanywhere import ModelRegistration

    names = ["model.onnx", "vocab.txt", "model.gguf", "mmproj-model.gguf"]
    files = ["https://example.com/" + name for name in names]
    ra.models.register(ModelRegistration("mine", ModelCategory.EMBEDDING, files=files))
    assert (CATALOG["mine"].primary, CATALOG["mine"].mmproj) == ("model.onnx", None)
    ra.models.unregister("mine")


def test_the_id_of_the_built_in_detector_is_taken(fake_core, gguf) -> None:
    from runanywhere import ModelRegistration

    with pytest.raises(SDKException, match="built-in") as refused:
        ra.models.register(
            ModelRegistration(BUILTIN_VAD_ID, ModelCategory.VOICE_ACTIVITY_DETECTION, path=gguf)
        )
    assert refused.value.code == ErrorCode.INVALID_ARGUMENT
    assert BUILTIN_VAD_ID not in CATALOG


def test_a_loaded_id_cannot_get_another_model(sdk, gguf, tmp_path) -> None:
    from runanywhere import ModelRegistration

    other = tmp_path / "other.gguf"
    other.write_bytes(b"gguf")

    def register(path: str, label: str) -> None:
        ra.models.register(
            ModelRegistration(
                id="mine", category=ModelCategory.LANGUAGE, path=path, label=label
            )
        )

    register(gguf, "one")
    ra.models.load("mine")
    register(gguf, "the same model, as an app does at each start")
    with pytest.raises(SDKException, match="currently loaded"):
        register(str(other), "two")
    assert CATALOG["mine"].path == gguf
    ra.models.unload("mine")
    register(str(other), "two")
    ra.models.load("mine")
    assert [args[0] for name, args in sdk.calls if name == "load_model"] == [gguf, str(other)]
    ra.models.unload("mine")
    ra.models.unregister("mine")


@pytest.mark.parametrize(
    "category",
    [
        ModelCategory.SPEECH_RECOGNITION,
        ModelCategory.SPEECH_SYNTHESIS,
        ModelCategory.EMBEDDING,
    ],
)
def test_a_registered_id_may_look_like_a_repo(category, sdk, gguf) -> None:
    from runanywhere import ModelRegistration

    ra.models.register(ModelRegistration(id="company/model", category=category, path=gguf))
    assert ra.models.load("company/model").id == "company/model"
    ra.models.unload("company/model")
    ra.models.unregister("company/model")


def test_register_url_adds_a_downloadable_catalog_entry(fake_core) -> None:
    from runanywhere import ModelRegistration
    from runanywhere.catalog import CATALOG

    try:
        info = ra.models.register(
            ModelRegistration(
                id="tmp-url-model",
                category=ModelCategory.LANGUAGE,
                url="https://example.invalid/weights.gguf",
            )
        )
        assert info.id == "tmp-url-model"
        assert CATALOG["tmp-url-model"].primary == "weights.gguf"
    finally:
        CATALOG.pop("tmp-url-model", None)


def test_register_without_a_source_is_rejected(fake_core) -> None:
    from runanywhere import ModelRegistration

    with pytest.raises(SDKException) as error:
        ra.models.register(ModelRegistration(id="x", category=ModelCategory.LANGUAGE))
    assert error.value.code == ErrorCode.INVALID_ARGUMENT


DELETE_WHAT_THE_CORE_DOES_NOT_KNOW = """
import os

import runanywhere as ra
from runanywhere import ModelCategory, ModelRegistration
from runanywhere.download import models_root

ra.initialize()
for is_downloaded in (True, False):
    url = "https://example.com/model.gguf"
    ra.models.register(ModelRegistration("mine", ModelCategory.LANGUAGE, url=url))
    folder = os.path.join(models_root(), "mine")
    if is_downloaded:
        os.makedirs(folder)
        open(os.path.join(folder, "model.gguf"), "w").close()
        ra.models.delete("mine")
    ra.models.unregister("mine")
    assert ra.models.get("mine") is None and not os.path.exists(folder)
ra.reset()
"""


@requires_native
def test_a_download_that_was_never_loaded_can_be_deleted(tmp_path) -> None:
    run_python(DELETE_WHAT_THE_CORE_DOES_NOT_KNOW, home=tmp_path)


def test_delete_rejects_ids_escaping_the_models_root(fake_core) -> None:
    with pytest.raises(SDKException) as error:
        ra.models.delete("../../etc")
    assert error.value.code == ErrorCode.INVALID_INPUT


def test_delete_missing_model_reports_not_found(fake_core) -> None:
    with pytest.raises(SDKException) as error:
        ra.models.delete("definitely-not-downloaded")
    assert error.value.code == ErrorCode.MODEL_NOT_FOUND

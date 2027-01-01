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

import runanywhere as ra  # noqa: E402
from runanywhere import ErrorCode, LoadOptions, ModelCategory, SDKException  # noqa: E402
from runanywhere._runtime import runtime  # noqa: E402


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
    monkeypatch.delattr(type(sdk), "lora_apply_proto")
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
    from runanywhere import ModelRegistration, ModelSource

    info = ra.models.register(
        ModelRegistration(id="my-llm", category=ModelCategory.LANGUAGE, path=gguf)
    )
    assert info.id == "my-llm" and info.downloaded is True
    model_id, path, framework, category, download_size, context_length, source, description, name = (
        sdk.args_of("register_model")
    )
    assert (model_id, path) == ("my-llm", gguf)
    assert category == int(ModelCategory.LANGUAGE)
    assert (download_size, context_length, source, description, name) == (
        0,
        0,
        int(ModelSource.LOCAL),
        None,
        None,
    )


def test_registration_metadata_round_trips_for_local_model(sdk, gguf) -> None:
    from runanywhere import InferenceFramework, ModelRegistration, ModelSource

    registered = ra.models.register(
        ModelRegistration(
            id="metadata-llm",
            category=ModelCategory.LANGUAGE,
            path=gguf,
            framework=InferenceFramework.MLX,
            label="Metadata LLM",
            download_size_bytes=1234,
            context_length=4096,
            source=ModelSource.LOCAL,
            description="Local metadata fixture",
        )
    )

    assert registered.download_size_bytes == 1234
    assert registered.context_length == 4096
    assert registered.source == ModelSource.LOCAL
    assert registered.description == "Local metadata fixture"
    read_back = ra.models.get("metadata-llm")
    assert read_back is not None
    assert (
        read_back.name,
        read_back.download_size_bytes,
        read_back.context_length,
        read_back.source,
        read_back.description,
    ) == (
        "Metadata LLM",
        1234,
        4096,
        ModelSource.LOCAL,
        "Local metadata fixture",
    )
    assert registered.framework == InferenceFramework.MLX
    assert read_back.framework == InferenceFramework.MLX
    assert sdk.args_of("register_model")[4:] == (
        1234,
        4096,
        int(ModelSource.LOCAL),
        "Local metadata fixture",
        "Metadata LLM",
    )


def test_legacy_size_bytes_alias_and_unset_metadata_defaults(sdk, gguf) -> None:
    from runanywhere import ModelRegistration, ModelSource

    registered = ra.models.register(
        ModelRegistration(
            id="legacy-size-llm",
            category=ModelCategory.LANGUAGE,
            path=gguf,
            size_bytes=777,
        )
    )
    assert registered.download_size_bytes == 777
    assert registered.context_length == 0
    assert registered.source == ModelSource.LOCAL
    assert registered.description is None
    read_back = ra.models.get("legacy-size-llm")
    assert read_back is not None
    assert (
        read_back.download_size_bytes,
        read_back.context_length,
        read_back.source,
        read_back.description,
    ) == (777, 0, ModelSource.LOCAL, None)


def test_explicit_onnx_framework_is_not_replaced_by_the_category_default(sdk, gguf) -> None:
    from runanywhere import InferenceFramework, ModelRegistration

    ra.models.register(
        ModelRegistration(
            id="onnx-llm",
            category=ModelCategory.LANGUAGE,
            path=gguf,
            framework=InferenceFramework.ONNX,  # value 0, so falsy
        )
    )
    read_back = ra.models.get("onnx-llm")
    assert read_back is not None
    assert read_back.framework == InferenceFramework.ONNX


def test_registering_a_path_that_does_not_exist_yet_is_not_downloaded(sdk, tmp_path) -> None:
    from runanywhere import ModelRegistration

    registered = ra.models.register(
        ModelRegistration(
            id="later-llm",
            category=ModelCategory.LANGUAGE,
            path=str(tmp_path / "later.gguf"),
        )
    )
    read_back = ra.models.get("later-llm")
    assert read_back is not None
    assert (registered.downloaded, read_back.downloaded) == (False, False)
    ra.models.unregister("later-llm")
    assert ra.models.get("later-llm") is None


def test_register_url_adds_a_downloadable_catalog_entry(fake_core) -> None:
    from runanywhere import ModelRegistration, ModelSource
    from runanywhere.catalog import CATALOG

    try:
        info = ra.models.register(
            ModelRegistration(
                id="tmp-url-model",
                category=ModelCategory.LANGUAGE,
                url="https://example.invalid/weights.gguf",
                download_size_bytes=1234,
                context_length=4096,
                source=ModelSource.REMOTE,
                description="Remote metadata fixture",
            )
        )
        assert info.id == "tmp-url-model"
        assert CATALOG["tmp-url-model"].primary == "weights.gguf"
        read_back = ra.models.get("tmp-url-model")
        assert read_back is not None
        assert (
            read_back.download_size_bytes,
            read_back.context_length,
            read_back.source,
            read_back.description,
        ) == (
            1234,
            4096,
            ModelSource.REMOTE,
            "Remote metadata fixture",
        )
    finally:
        CATALOG.pop("tmp-url-model", None)


def test_register_without_a_source_is_rejected(fake_core) -> None:
    from runanywhere import ModelRegistration

    with pytest.raises(SDKException) as error:
        ra.models.register(ModelRegistration(id="x", category=ModelCategory.LANGUAGE))
    assert error.value.code == ErrorCode.INVALID_ARGUMENT


def test_delete_rejects_ids_escaping_the_models_root(fake_core) -> None:
    with pytest.raises(SDKException) as error:
        ra.models.delete("../../etc")
    assert error.value.code == ErrorCode.INVALID_INPUT


def test_delete_missing_model_reports_not_found(fake_core) -> None:
    with pytest.raises(SDKException) as error:
        ra.models.delete("definitely-not-downloaded")
    assert error.value.code == ErrorCode.MODEL_NOT_FOUND

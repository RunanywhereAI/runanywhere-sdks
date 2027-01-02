"""Internal process-wide runtime: native bring-up plus the resident-model registry.

The public namespaces never touch ``_core`` directly — they ask the runtime for the model
they need. One model per category is resident at a time; asking for a different id in the
same category swaps it, which is what ``models.state()`` reports and ``models.unload()``
clears. Nothing here is public API.
"""

from __future__ import annotations

import atexit
import logging
import os
import shutil
import sys
import threading
import uuid
from contextlib import contextmanager, nullcontext, suppress
from functools import partial
from typing import Callable, Dict, Iterator, List, Optional, Protocol, Sequence, Set, Tuple

from . import _native
from ._handles import (
    DiarizationModel,
    DiffusionModel,
    Embedder,
    LLMModel,
    STTModel,
    SegmentationModel,
    TTSVoice,
    Vad,
    VLMModel,
    VoiceAgent,
)
from .catalog import CATALOG, is_catalog_id
from .download import (
    assert_remote_supported,
    home_dir,
    model_status,
    models_root,
    resolve_model,
    with_projector,
)
from .errors import SDKException
from .events import SdkEvent, SdkEventKind, bus
from .inputs import InferenceFramework, ModelCategory
from .options import Environment, LoadOptions
from .results import DownloadProgress, ModelInfo, ModelsState, ResolvedModel

__all__ = ["Runtime", "runtime"]

_LOG = logging.getLogger("runanywhere")


def _os_platform() -> str:
    """The host OS as the backend's platform enum (macos/linux/windows).

    This is the ``platform`` the control plane validates against — NOT the SDK
    binding name. The binding ("python") is reported separately as sdk_binding.
    """
    if sys.platform.startswith("darwin"):
        return "macos"
    if sys.platform.startswith("win"):
        return "windows"
    return "linux"


def _http_post(
    method: str,
    url: str,
    headers: list,
    body: bytes,
    timeout_ms: int,
    follow_redirects: bool,
) -> Optional[Tuple[int, list, bytes]]:
    """stdlib-urllib HTTP transport backing the control plane (auth + telemetry).

    Returns ``(status, [(name, value), ...], body_bytes)`` for any HTTP response —
    including 4xx/5xx, which are real responses the caller inspects. Returns
    ``None`` on a connect/DNS/TLS/timeout failure so commons maps it to a network
    error. No third-party client: urllib only, matching the SDK's HTTP rule.

    urllib repeats every header, the API key included, to a redirect target. Without
    ``follow_redirects`` the 3xx itself is the response.
    """
    import urllib.error
    import urllib.request

    class StayOnThisHost(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, *_args):  # type: ignore[override]
            return None

    opener = urllib.request.build_opener(*(() if follow_redirects else (StayOnThisHost,)))
    request = urllib.request.Request(url, data=bytes(body) if body else None, method=method or "GET")
    for name, value in headers:
        request.add_header(name, value)
    timeout = (timeout_ms / 1000.0) if timeout_ms and timeout_ms > 0 else None
    try:
        with opener.open(request, timeout=timeout) as resp:  # noqa: S310 — configured backend URL
            return (resp.status, list(resp.headers.items()), resp.read())
    except urllib.error.HTTPError as e:
        return (e.code, list(e.headers.items()) if e.headers else [], e.read() or b"")
    except Exception:  # noqa: BLE001 — URLError/timeout/TLS = transport failure
        return None


# Catalog model types → the category the registry and ModelsState report.
_CATEGORY_FOR_TYPE = {
    "llm": ModelCategory.LANGUAGE,
    "vlm": ModelCategory.VISION,
    "embedder": ModelCategory.EMBEDDING,
    "stt": ModelCategory.SPEECH_RECOGNITION,
    "tts": ModelCategory.SPEECH_SYNTHESIS,
    "vad": ModelCategory.VOICE_ACTIVITY_DETECTION,
    "diarization": ModelCategory.SPEAKER_DIARIZATION,
    "segmentation": ModelCategory.SEMANTIC_SEGMENTATION,
    "diffusion": ModelCategory.IMAGE_GENERATION,
    # These can be registered and listed, but ``Runtime.load`` has no loader for them.
    "multimodal": ModelCategory.MULTIMODAL,
    "audio": ModelCategory.AUDIO,
    "unknown": ModelCategory.UNKNOWN,
}

_FRAMEWORK_FOR_CATEGORY = {
    ModelCategory.LANGUAGE: InferenceFramework.LLAMACPP,
    ModelCategory.VISION: InferenceFramework.LLAMACPP,
    ModelCategory.EMBEDDING: InferenceFramework.ONNX,
    ModelCategory.SPEECH_RECOGNITION: InferenceFramework.SHERPA,
    ModelCategory.SPEECH_SYNTHESIS: InferenceFramework.SHERPA,
    ModelCategory.VOICE_ACTIVITY_DETECTION: InferenceFramework.SHERPA,
    ModelCategory.SPEAKER_DIARIZATION: InferenceFramework.ONNX,
    ModelCategory.SEMANTIC_SEGMENTATION: InferenceFramework.ONNX,
    ModelCategory.IMAGE_GENERATION: InferenceFramework.COREML,
    ModelCategory.MULTIMODAL: InferenceFramework.LLAMACPP,
    ModelCategory.AUDIO: InferenceFramework.UNKNOWN,
    ModelCategory.UNKNOWN: InferenceFramework.UNKNOWN,
}


#: The built-in voice detector is loaded under this id, so no model can have it.
BUILTIN_VAD_ID = "builtin-energy-vad"

#: How long the end of the program waits for a thread that loads or downloads a model.
_EXIT_WAIT_S = 5.0


def _default_framework(category: ModelCategory, primary: str) -> InferenceFramework:
    """The engine for the file ``primary`` when nobody names one."""
    if category == ModelCategory.EMBEDDING and primary.lower().endswith(".gguf"):
        return InferenceFramework.LLAMACPP
    return _FRAMEWORK_FOR_CATEGORY[category]


class _RuntimeLock:
    """The runtime's re-entrant lock.

    Making or freeing a voice detector, which a voice agent has too, waits until no vad stream
    callback runs. A callback that waited for this lock meanwhile, or changed a detector itself,
    could wait for good. It gets an error instead.
    """

    def __init__(self) -> None:
        self._lock = threading.RLock()
        self._holder: Optional[int] = None  # the thread that has the lock, and how many times
        self._depth = 0
        self._changing: List[int] = []  # the threads that change a detector, once for each time
        # The native module's, once that is loaded. bool() is False.
        self.in_vad_callback: Callable[[], bool] = bool

    def refuse_a_vad_callback(self) -> None:
        """For what a vad stream callback must not do, because its recording has not ended yet.

        Raises:
            SDKException: this thread is in a vad stream callback.
        """
        if self.in_vad_callback():
            raise SDKException.invalid_state(
                "a vad stream callback cannot start a recording with a model, or make or free a "
                "detector or a voice agent"
            )

    @contextmanager
    def changing_a_detector(self) -> Iterator[None]:
        """For all that makes or frees a detector, with this lock held or without."""
        self.refuse_a_vad_callback()
        self._changing.append(threading.get_ident())
        try:
            yield
        finally:
            self._changing.remove(threading.get_ident())

    def __enter__(self) -> None:
        if not self._lock.acquire(blocking=False):
            timeout = 0.05 if self.in_vad_callback() else -1
            while not self._lock.acquire(timeout=timeout):
                if self._holder in self._changing:
                    raise SDKException.invalid_state(
                        "a vad stream callback cannot use the runtime while another thread makes "
                        "or frees a detector"
                    )
        self._holder = threading.get_ident()
        self._depth += 1

    def __exit__(self, *_exc: object) -> None:
        self._depth -= 1
        if self._depth == 0:
            self._holder = None
        self._lock.release()

    @contextmanager
    def acquire_within(self, seconds: Optional[float]) -> Iterator[bool]:
        """Take the lock within ``seconds`` (forever when ``None``); yield whether held."""
        if seconds is None:
            with self:
                yield True
            return
        if not self._lock.acquire(timeout=seconds):
            yield False
            return
        self._holder = threading.get_ident()
        self._depth += 1
        try:
            yield True
        finally:
            self.__exit__()


class _Session(Protocol):
    """What has models of its own: a voice agent or a RAG session."""

    model_ids: Tuple[str, ...]  # none once it is closed


class Runtime:
    """Owns the native core's lifecycle and the resident model per category."""

    def __init__(self) -> None:
        self._lock = _RuntimeLock()
        self._core: object | None = None
        self._is_resetting = False
        self._resets_at_exit = False
        self._environment = Environment.PRODUCTION
        self._device_id: Optional[str] = None
        # category -> (model id, handle wrapper)
        self._resident: Dict[ModelCategory, Tuple[str, object]] = {}
        self._sessions: List[_Session] = []
        # voice agent -> the events of the models that it unloaded, until it is gone
        self._untold: Dict[VoiceAgent, List[SdkEvent]] = {}
        # What this package put into the registry of the core, which outlives a shutdown.
        self.registered_ids: Set[str] = set()

    # -- lifecycle -----------------------------------------------------------
    def initialize(
        self,
        api_key: Optional[str] = None,
        base_url: Optional[str] = None,
        environment: Environment = Environment.PRODUCTION,
    ) -> None:
        """Bring the native runtime up. Idempotent.

        With a desktop-control-plane build (``RAC_DESKTOP_ADAPTER=ON``), an
        ``api_key`` + ``base_url`` (or a ``DEVELOPMENT`` environment with a baked
        staging URL) drives the canonical two-phase init so telemetry + auth reach
        the backend, mirroring the Swift/Kotlin/rcli bring-up. Without those creds,
        or on an inference-only build, initialize does no network work.
        """
        with self._lock:
            if self._core is not None:
                return
            if self._is_resetting:
                # Not a wait: the reset may wait for the caller, for example to read a stream.
                raise SDKException.invalid_state(
                    "reset() still shuts the runtime down: call initialize() again after it"
                )
            core = _native.get_core()
            base = home_dir()
            core.initialize(os.path.join(base, "secure"), base)
            self._core = core
            if not self._resets_at_exit:
                atexit.register(self._reset_at_exit)
                self._resets_at_exit = True
            # Native extensions from before this check do not have the function.
            self._lock.in_vad_callback = getattr(core, "in_vad_callback", bool)
            self._environment = environment
            self._device_id = None
            self._configure_control_plane(core, api_key, base_url, environment)
        bus.emit(SdkEvent(kind=SdkEventKind.READY))

    # Environment (public SDKEnvironment: dev=1, prod=3) → rac_environment_t /
    # SdkInitEnvironment wire values (dev=0, prod=2). Anything unspecified is dev.
    _RAC_ENV = {Environment.PRODUCTION: 2, Environment.DEVELOPMENT: 0}

    def _configure_control_plane(
        self,
        core: object,
        api_key: Optional[str],
        base_url: Optional[str],
        environment: Environment,
    ) -> None:
        """Run the desktop two-phase init (telemetry + auth) when creds allow.

        Best-effort: HTTP/auth failures are non-fatal (the SDK stays usable
        offline), matching commons' Phase-2 contract. Held under ``self._lock``.
        """
        if not getattr(core, "has_control_plane", False):
            if api_key or base_url:
                _LOG.warning(
                    "runanywhere.initialize: api_key/base_url supplied but this build has no "
                    "desktop control plane (RAC_DESKTOP_ADAPTER=OFF) — no auth or telemetry"
                )
            return

        is_dev = environment == Environment.DEVELOPMENT
        eff_base = (base_url or "").strip()
        if not eff_base and is_dev:
            eff_base = core.dev_staging_base_url()  # type: ignore[attr-defined]
        if not eff_base:
            _LOG.debug("runanywhere: no base URL; telemetry/auth disabled")
            return
        if not is_dev and not (api_key or "").strip():
            _LOG.warning(
                "runanywhere: production environment requires an api_key; telemetry/auth disabled"
            )
            return

        try:
            from ._proto import sdk_init_pb2 as sdk_init
            from ._proto import model_types_pb2 as model_types
        except ImportError:
            _LOG.warning(
                "runanywhere: telemetry/auth needs protobuf — install the 'rag' extra "
                "(pip install 'runanywhere[rag]'); continuing without a control plane"
            )
            return

        env_int = self._RAC_ENV.get(environment, 0)
        proto_env = (
            model_types.SDK_ENVIRONMENT_PRODUCTION
            if not is_dev
            else model_types.SDK_ENVIRONMENT_DEVELOPMENT
        )
        version = str(core.version())  # type: ignore[attr-defined]
        device_id = core.device_persistent_id()  # type: ignore[attr-defined]
        self._device_id = device_id or None
        os_platform = _os_platform()

        phase1 = sdk_init.SdkInitPhase1Request(
            environment=proto_env,
            api_key=api_key or "",
            base_url=eff_base,
            platform=os_platform,
            sdk_version=version,
        )
        if device_id:
            phase1.device_id = device_id
        phase2 = sdk_init.SdkInitPhase2Request()
        try:
            core.configure_control_plane(  # type: ignore[attr-defined]
                _http_post,
                env_int,
                api_key or "",
                eff_base,
                device_id or "",
                os_platform,
                version,
                "python",
                "ai.runanywhere.python",
                "RunAnywhere Python",
                version,
                phase1.SerializeToString(),
                phase2.SerializeToString(),
            )
        except SDKException:
            # Phase-1 envelope/state failures are worth surfacing; network/auth
            # failures inside Phase 2 do not raise (they come back in the result).
            _LOG.warning("runanywhere: control-plane init failed", exc_info=True)

    def reset(self) -> None:
        """Unload every model, close the native runtime, and forget all state. Idempotent."""
        self._reset()

    def _reset(
        self, wait_s: Optional[float] = None, cancelled: Sequence[object] = ()
    ) -> None:
        with self._lock.changing_a_detector():
            with self._lock.acquire_within(wait_s) as acquired:
                if not acquired:
                    return
                core = self._core
                if core is None:
                    return
                resident = list(self._resident.values())
                sessions = list(self._sessions)
                registered = list(self.registered_ids)
                self._resident.clear()
                self._sessions.clear()
                self._untold.clear()
                self.registered_ids.clear()
                self._core = None
                self._is_resetting = True
            try:
                if wait_s is not None:
                    seen = {id(owner) for owner in cancelled}
                    extra = [
                        owner
                        for owner in [*(handle for _id, handle in resident), *sessions]
                        if id(owner) not in seen
                    ]
                    self._cancel_owners(extra)
                cleanups = [handle.unload for _id, handle in resident]  # type: ignore[attr-defined]
                remove = core.remove_model  # type: ignore[attr-defined]
                cleanups += [partial(remove, model_id) for model_id in registered]
                for clean_up in cleanups:
                    try:
                        clean_up()
                    except Exception:  # noqa: BLE001 — one bad cleanup must not block teardown
                        _LOG.debug("cleanup failed during reset", exc_info=True)
                core.shutdown()  # type: ignore[attr-defined]
            finally:
                self._is_resetting = False

    @staticmethod
    def _cancel_owners(owners: Sequence[object]) -> None:
        for owner in owners:
            cancel = getattr(owner, "cancel", None)
            if cancel is not None:
                with suppress(Exception):
                    cancel()

    def _reset_at_exit(self) -> None:
        """Reset for a program that did not: Metal aborts when a model outlives its device.

        Nobody reads a stream any more, so the reset does not wait for the rest of one. A daemon
        thread can have the lock for a whole download, which must not keep the program alive.
        """
        owners = [*(handle for _id, handle in list(self._resident.values())), *self._sessions]
        self._cancel_owners(owners)
        self._reset(wait_s=_EXIT_WAIT_S, cancelled=owners)

    @property
    def is_ready(self) -> bool:
        """True once local inference is usable."""
        return self._core is not None

    @property
    def environment(self) -> Environment:
        """The environment this runtime was initialized with."""
        return self._environment

    def version(self) -> str:
        """The native runtime version."""
        return str(self.core().version())  # type: ignore[attr-defined]

    def backends(self) -> list:
        """Engine backends compiled into this build."""
        return list(_native.get_core().backends())

    def device_id(self) -> str:
        """A stable id for this install, persisted under the RunAnywhere home directory."""
        with self._lock:
            if self._device_id is not None:
                return self._device_id
            base = home_dir()
            path = os.path.join(base, "device_id")
            try:
                os.makedirs(base, exist_ok=True)
                if os.path.exists(path):
                    with open(path, "r", encoding="utf-8") as handle:
                        value = handle.read().strip()
                else:
                    value = ""
                if not value:
                    value = str(uuid.uuid4())
                    with open(path, "w", encoding="utf-8") as handle:
                        handle.write(value)
            except OSError as exc:
                raise SDKException.storage_error(f"could not read or write {path}: {exc}") from exc
            self._device_id = value
            return value

    def core(self):
        """The live native module.

        Raises:
            SDKException: the SDK has not been initialized.
        """
        core = self._core
        if core is None:
            raise SDKException.not_initialized("runanywhere.initialize() has not been called")
        return core

    # -- model resolution ----------------------------------------------------
    def category_for(self, model_id: str) -> ModelCategory:
        """The category of a catalog id or local artifact.

        Raises:
            SDKException: the category cannot be inferred from the id.
        """
        entry = CATALOG.get(model_id)
        if entry is not None:
            return _CATEGORY_FOR_TYPE[entry.type]
        if model_id.lower().endswith((".gguf", ".ggml")):
            return ModelCategory.LANGUAGE
        raise SDKException.invalid_input(
            f"cannot infer a category for {model_id!r}: register it with "
            "models.register(ModelRegistration(id=..., category=...)) first"
        )

    def resolve(
        self,
        model_id: str,
        on_progress: Optional[Callable[[DownloadProgress], None]] = None,
    ) -> ResolvedModel:
        """Resolve a catalog id, URL, HF repo or path to concrete files, downloading if needed."""
        return resolve_model(model_id, None, on_progress)

    def resolve_for_load(self, model_id: str) -> ResolvedModel:
        """Resolve for a load, refusing a path that is not on disk.

        The core takes the engine for a path from its registry, so what the app chose goes there
        first. Other models are left alone: the core can know more about them than this package.

        ``resolve`` alone tolerates an absent local path, as ``models.register`` does for a
        model whose files arrive later; handing one to the engine would surface as an opaque
        native failure instead.

        Raises:
            SDKException: the resolved artifact does not exist.
        """
        resolved = self.resolve(model_id)
        if not os.path.exists(resolved.primary):
            raise SDKException.model_not_found(
                f"{model_id}: no file at {resolved.primary}"
            )
        entry = CATALOG.get(model_id)
        if entry is not None and (entry.framework is not None or entry.path is not None):
            self.register_native(resolved, _CATEGORY_FOR_TYPE[entry.type], entry.framework)
        return resolved

    def register_native(
        self,
        resolved: ResolvedModel,
        category: ModelCategory,
        framework: Optional[InferenceFramework] = None,
    ) -> None:
        """Register ``id -> path`` in the native model registry so commons can resolve it."""
        if framework is None:
            framework = _default_framework(category, resolved.primary)
        core = self.core()
        self.registered_ids.add(resolved.id)
        core.register_model(resolved.id, resolved.primary, int(framework), int(category))

    def unregister_native(self, model_id: str) -> None:
        """Take ``model_id`` out of the native model registry. A reset has done that already."""
        core = self._core
        if core is not None:
            core.remove_model(model_id)  # type: ignore[attr-defined]
            self.registered_ids.discard(model_id)

    def model_info(self, model_id: str) -> ModelInfo:
        """Describe a model from the catalog plus its on-disk state."""
        entry = CATALOG.get(model_id)
        if entry is None:
            return ModelInfo(id=model_id)
        status = model_status(model_id, entry)
        category = _CATEGORY_FOR_TYPE[entry.type]
        framework = entry.framework
        if framework is None:
            framework = _default_framework(category, entry.primary)
        return ModelInfo(
            id=model_id,
            category=category,
            name=entry.label,
            downloaded=status.downloaded,
            size_bytes=status.size_bytes,
            local_path=entry.path or os.path.join(models_root(), model_id),
            framework=framework,
        )

    # -- resident models -----------------------------------------------------
    def categories_of_resident(self, model_id: str) -> List[ModelCategory]:
        """The categories in which ``model_id`` is loaded: a vision model can be the LLM too."""
        resident = list(self._resident.items())
        return [category for category, (resident_id, _handle) in resident if resident_id == model_id]

    def is_loaded(self, model_id: str) -> bool:
        """Whether ``model_id`` is loaded, by itself or in an open voice or RAG session."""
        return bool(self.categories_of_resident(model_id)) or any(
            model_id in session.model_ids for session in self._sessions
        )

    def track_session(self, session: _Session) -> None:
        """Count the models of ``session`` as loaded until it closes."""
        with self._lock:
            self._sessions = [s for s in self._sessions if s.model_ids] + [session]

    def resident_id(self, category: ModelCategory) -> Optional[str]:
        """The id of the model currently resident in ``category``, if any."""
        entry = self._resident.get(category)
        return entry[0] if entry else None

    def state(self) -> ModelsState:
        """Snapshot the resident models and disk usage."""
        loaded = {cat: self.model_info(mid) for cat, (mid, _handle) in self._resident.items()}
        root = models_root()
        used = sum(
            model_status(model_id, entry).size_bytes
            for model_id, entry in list(CATALOG.items())
            if entry.path is None
        )
        try:
            os.makedirs(root, exist_ok=True)
            free = shutil.disk_usage(root).free
        except OSError:
            free = 0
        return ModelsState(loaded=loaded, storage_used_bytes=used, storage_free_bytes=free)

    def unload(self, category: Optional[ModelCategory] = None) -> None:
        """Unload one category's resident model, or every one when ``category`` is None."""
        self._unload(list(ModelCategory) if category is None else [category])

    def unload_model(self, model_id: str) -> None:
        """Unload ``model_id`` in every category that has it."""
        self._unload(self.categories_of_resident(model_id), model_id)

    def unload_handle(self, category: ModelCategory, handle: object) -> None:
        """Unload what :meth:`load` returned, unless something else took its place since."""
        self._unload([category], handle)

    def _unload(self, categories: Sequence[ModelCategory], only: Optional[object] = None) -> None:
        frees_detector = ModelCategory.VOICE_ACTIVITY_DETECTION in categories
        with self._lock.changing_a_detector() if frees_detector else nullcontext():
            for event in self._release(categories, only):
                bus.emit(event)

    def _release(
        self, categories: Sequence[ModelCategory], only: Optional[object] = None
    ) -> List[SdkEvent]:
        """Free the resident models of ``categories``, or the one with ``only`` as id or handle.

        The caller sends the events, whose listeners can load another model.
        """
        with self._lock:
            released = [
                (cat, *self._resident.pop(cat))
                for cat in categories
                if cat in self._resident and (only is None or only in self._resident[cat])
            ]
            # The cancel of a stream stops whatever the core generates. So no other language
            # model loads before the stream of this one has ended.
            for cat, loaded_id, handle in released:
                if cat == ModelCategory.LANGUAGE:
                    self._free(loaded_id, handle)
        # Without the lock: a detector waits for its callback, which can need the lock.
        for cat, loaded_id, handle in released:
            if cat != ModelCategory.LANGUAGE:
                self._free(loaded_id, handle)
        return [
            SdkEvent(kind=SdkEventKind.MODEL_UNLOADED, model_id=loaded_id, category=cat)
            for cat, loaded_id, _handle in released
        ]

    @staticmethod
    def _free(model_id: str, handle: object) -> None:
        try:
            handle.unload()  # type: ignore[attr-defined]
        except Exception:  # noqa: BLE001 — teardown is best effort
            _LOG.debug("unload failed for %s", model_id, exc_info=True)

    def _put(self, category: ModelCategory, model_id: str, handle: object) -> None:
        with self._lock:
            self._resident[category] = (model_id, handle)
        bus.emit(SdkEvent(kind=SdkEventKind.MODEL_LOADED, model_id=model_id, category=category))

    def _reuse(self, category: ModelCategory, model_id: Optional[str]):
        """The resident handle when it already serves ``model_id`` (or any, when unset)."""
        entry = self._resident.get(category)
        if entry is None:
            return None
        resident_id, handle = entry
        if model_id is None or model_id == resident_id:
            return handle
        return None

    def _missing(self, category: ModelCategory, verb: str):
        raise SDKException.invalid_state(
            f"no {category.name.lower()} model is loaded — pass options.model or call "
            f"models.load(id) before {verb}"
        )

    def check_load_options(self, options: Optional[LoadOptions]) -> None:
        """Reject placement knobs the bridge cannot carry.

        Only a single ``backend_preferences`` entry (equivalently the deprecated
        ``framework``) is even meaningful here, and the bridge's
        ``load_model(path, id, name)`` has no placement parameters for it either — so any
        of ``backend_preferences``, ``accelerator``, ``context_length``, or ``threads`` fails
        preflight rather than being silently dropped.

        Raises:
            SDKException: a LoadOptions field is set.
        """
        if options is None:
            return
        if options.resolved_backend_preferences:
            raise SDKException.unsupported_capability(
                "LoadOptions.backend_preferences",
                "the bridge's load_model(path, id, name) has no placement parameters",
            )
        if options.resolved_accelerator is not None:
            raise SDKException.unsupported_capability(
                "LoadOptions.accelerator",
                "the bridge's load_model(path, id, name) has no placement parameters",
            )
        for field in ("context_length", "threads"):
            if getattr(options, field) is not None:
                raise SDKException.unsupported_capability(
                    f"LoadOptions.{field}",
                    "the bridge's load_model(path, id, name) has no placement parameters",
                )

    # -- per-modality loaders ------------------------------------------------
    def llm(self, model_id: Optional[str] = None, *, verb: str = "generating") -> LLMModel:
        """The resident LLM, loading ``model_id`` (and downloading it) when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.LANGUAGE, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.LANGUAGE, verb)
            self.unload(ModelCategory.LANGUAGE)
            resolved = self.resolve_for_load(model_id)
            model = LLMModel(self.core(), self.core().load_model(resolved.primary, model_id, None))
            self._put(ModelCategory.LANGUAGE, model_id, model)
            return model

    def vlm(self, model_id: Optional[str] = None, *, verb: str = "generating") -> VLMModel:
        """The resident VLM, loading ``model_id`` (and downloading it) when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.VISION, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.VISION, verb)
            self.unload(ModelCategory.VISION)
            resolved = with_projector(self.resolve_for_load(model_id))
            if not resolved.mmproj:
                raise SDKException.validation_failed(
                    field_path="mmproj",
                    message=f"{model_id} has no multimodal projector; a VLM needs its mmproj "
                    "GGUF in the same folder, or in ModelRegistration.files",
                )
            handle_id = self.core().load_vlm_model(resolved.primary, resolved.mmproj, model_id, None)
            model = VLMModel(self.core(), handle_id)
            self._put(ModelCategory.VISION, model_id, model)
            return model

    def embedder(self, model_id: Optional[str] = None, *, verb: str = "embedding") -> Embedder:
        """The resident embedding model, loading ``model_id`` when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.EMBEDDING, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.EMBEDDING, verb)
            assert_remote_supported(model_id, "embedder")
            self.unload(ModelCategory.EMBEDDING)
            resolved = self.resolve_for_load(model_id)
            model = Embedder(self.core(), self.core().load_embedding_model(resolved.primary))
            self._put(ModelCategory.EMBEDDING, model_id, model)
            return model

    def stt(self, model_id: Optional[str] = None, *, verb: str = "transcribing") -> STTModel:
        """The resident STT model, loading ``model_id`` when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.SPEECH_RECOGNITION, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.SPEECH_RECOGNITION, verb)
            assert_remote_supported(model_id, "stt")
            self.unload(ModelCategory.SPEECH_RECOGNITION)
            resolved = self.resolve_for_load(model_id)
            model = STTModel(self.core(), self.core().load_stt_model(resolved.primary, model_id, None))
            self._put(ModelCategory.SPEECH_RECOGNITION, model_id, model)
            return model

    def tts(self, model_id: Optional[str] = None, *, verb: str = "synthesizing") -> TTSVoice:
        """The resident TTS voice bank, loading ``model_id`` when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.SPEECH_SYNTHESIS, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.SPEECH_SYNTHESIS, verb)
            assert_remote_supported(model_id, "tts")
            self.unload(ModelCategory.SPEECH_SYNTHESIS)
            resolved = self.resolve_for_load(model_id)
            voice = TTSVoice(self.core(), self.core().load_tts_voice(resolved.primary, model_id, None))
            self._put(ModelCategory.SPEECH_SYNTHESIS, model_id, voice)
            return voice

    def _new_detector(self, threshold: Optional[float]) -> Vad:
        return Vad(self.core(), self.core().create_vad(threshold))

    @contextmanager
    def energy_detector(self, threshold: Optional[float] = None) -> Iterator[Vad]:
        """A built-in detector of the caller's own, freed at the end of the block."""
        with self._lock.changing_a_detector():
            detector = self._new_detector(threshold)
        try:
            yield detector
        finally:
            with self._lock.changing_a_detector():
                detector.unload()

    def check_detector(self, model_id: Optional[str], threshold: Optional[float]) -> None:
        """Fail before the audio of a recording is read, and not after. Loads the model.

        Raises:
            SDKException: the SDK is not initialized, this is a vad stream callback, the model
                cannot be loaded, or the detector refuses the threshold.
        """
        self.core()
        if model_id is not None:
            self.model_detector(model_id, threshold)
            return
        with self.energy_detector(threshold):
            pass  # making it is the check

    def model_detector(self, model_id: str, threshold: Optional[float]) -> Vad:
        """The resident detector of a model, without what the recording before left in it."""
        self._lock.refuse_a_vad_callback()
        detector = self.vad(model_id)
        detector.start_recording(threshold)
        return detector

    def vad(self, model_id: Optional[str] = None, threshold: Optional[float] = None) -> Vad:
        """The resident detector: the built-in energy VAD, or a model VAD when ``model_id`` is set."""
        with self._lock:
            key = model_id or BUILTIN_VAD_ID
            handle = self._reuse(ModelCategory.VOICE_ACTIVITY_DETECTION, key)
            if handle is not None:
                if threshold is not None:
                    handle.set_threshold(threshold)  # type: ignore[attr-defined]
                return handle  # type: ignore[return-value]
            with self._lock.changing_a_detector():
                self.unload(ModelCategory.VOICE_ACTIVITY_DETECTION)
                resolved = None if model_id is None else self.resolve_for_load(model_id)
                detector = self._new_detector(threshold)
                if resolved is not None:
                    try:
                        detector.load_model(resolved.primary, id=model_id)
                    except BaseException:
                        detector.unload()
                        raise
                self._put(ModelCategory.VOICE_ACTIVITY_DETECTION, key, detector)
                return detector

    def diarization(
        self, model_id: Optional[str] = None, *, verb: str = "diarizing"
    ) -> DiarizationModel:
        """The resident diarization model, loading ``model_id`` when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.SPEAKER_DIARIZATION, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.SPEAKER_DIARIZATION, verb)
            core = self.core()
            if not hasattr(core, "load_diarization_model"):
                raise SDKException.unsupported_capability(
                    "diarization.diarize",
                    "this native/_core build predates the diarization bindings "
                    "(load_diarization_model / diarize are not exported by native/module.cpp) "
                    "— rebuild the native extension",
                )
            self.unload(ModelCategory.SPEAKER_DIARIZATION)
            resolved = self.resolve_for_load(model_id)
            handle_id = core.load_diarization_model(resolved.primary, model_id)
            model = DiarizationModel(core, handle_id)
            self._put(ModelCategory.SPEAKER_DIARIZATION, model_id, model)
            return model

    def segmentation(
        self, model_id: Optional[str] = None, *, verb: str = "segmenting"
    ) -> SegmentationModel:
        """The resident segmentation model, loading ``model_id`` when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.SEMANTIC_SEGMENTATION, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.SEMANTIC_SEGMENTATION, verb)
            core = self.core()
            if not hasattr(core, "load_segmentation_model"):
                raise SDKException.unsupported_capability(
                    "segmentation.segment",
                    "this native/_core build predates the segmentation bindings "
                    "(load_segmentation_model / segment are not exported by native/module.cpp) "
                    "— rebuild the native extension",
                )
            self.unload(ModelCategory.SEMANTIC_SEGMENTATION)
            resolved = self.resolve_for_load(model_id)
            handle_id = core.load_segmentation_model(resolved.primary, model_id)
            model = SegmentationModel(core, handle_id)
            self._put(ModelCategory.SEMANTIC_SEGMENTATION, model_id, model)
            return model

    def diffusion(
        self, model_id: Optional[str] = None, *, verb: str = "generating an image"
    ) -> DiffusionModel:
        """The resident diffusion model, loading ``model_id`` when needed."""
        with self._lock:
            handle = self._reuse(ModelCategory.IMAGE_GENERATION, model_id)
            if handle is not None:
                return handle  # type: ignore[return-value]
            if model_id is None:
                self._missing(ModelCategory.IMAGE_GENERATION, verb)
            core = self.core()
            if not hasattr(core, "load_diffusion_model"):
                raise SDKException.unsupported_capability(
                    "images.generate",
                    "this native/_core build has no diffusion bindings "
                    "(load_diffusion_model / generate_image are only exported when "
                    "RAC_HAVE_BACKEND_NEURT is set at compile time) — rebuild with the "
                    "CoreML backend, or use a wheel that includes it",
                )
            self.unload(ModelCategory.IMAGE_GENERATION)
            resolved = self.resolve_for_load(model_id)
            handle_id = core.load_diffusion_model(resolved.primary, model_id)
            model = DiffusionModel(core, handle_id)
            self._put(ModelCategory.IMAGE_GENERATION, model_id, model)
            return model

    def create_voice_agent(
        self,
        stt_id: str,
        llm_id: str,
        tts_id: str,
    ) -> VoiceAgent:
        """Create and initialize a voice agent from STT/LLM/TTS model refs."""
        released: List[SdkEvent] = []
        try:
            with self._lock.changing_a_detector(), self._lock:
                agent = self._start_voice_agent(stt_id, llm_id, tts_id, released)
                self._untold[agent] = released
                return agent
        except BaseException:
            for event in released:
                bus.emit(event)
            raise

    def _tell_unloads(self, agent: VoiceAgent) -> None:
        """Send the events of the models that ``agent`` unloaded, once.

        Not while it is open: a listener can load a model again, which would take the place of
        the agent's. Not after a reset, which tells no unload.
        """
        for event in self._untold.pop(agent, ()):
            bus.emit(event)

    def _start_voice_agent(
        self, stt_id: str, llm_id: str, tts_id: str, released: List[SdkEvent]
    ) -> VoiceAgent:
        core = self.core()
        if not hasattr(core, "create_voice_agent"):
            raise SDKException.unsupported_capability(
                "voice.create_session",
                "this native/_core build predates the voice-agent bindings "
                "(create_voice_agent / initialize_voice_agent / process_voice_turn "
                "are not exported by native/module.cpp) — rebuild the native extension",
            )
        stt = self.resolve_for_load(stt_id)
        llm = self.resolve_for_load(llm_id)
        tts = self.resolve_for_load(tts_id)
        handle_id = core.create_voice_agent()
        agent = VoiceAgent(core, handle_id, (stt_id, llm_id, tts_id), self._tell_unloads)
        try:
            self.track_session(agent)
            # Commons has one model of each kind loaded at a time, and the agent takes over.
            released += self._release(
                (
                    ModelCategory.SPEECH_RECOGNITION,
                    ModelCategory.LANGUAGE,
                    ModelCategory.SPEECH_SYNTHESIS,
                )
            )
            # Same path shape load_stt_model / load_tts_voice / load_model use.
            core.initialize_voice_agent(
                handle_id,
                stt.primary,
                llm.primary,
                tts.primary,
                stt_id=stt_id,
                llm_id=llm_id,
                tts_id=tts_id,
            )
        except BaseException:  # Ctrl-C too, or its models would count as loaded for good
            agent.unload()
            raise
        return agent

    def llm_if_resident(self) -> Optional[LLMModel]:
        """The resident LLM, or ``None`` — never loads one (used by ``lora.list``)."""
        entry = self._resident.get(ModelCategory.LANGUAGE)
        return entry[1] if entry else None  # type: ignore[return-value]

    def load(
        self, model_id: str, options: Optional[LoadOptions] = None
    ) -> Tuple[ModelCategory, object]:
        """Load ``model_id`` into its category and return that category and the handle."""
        self.check_load_options(options)
        category = self.category_for(model_id)
        loaders = {
            ModelCategory.LANGUAGE: self.llm,
            ModelCategory.VISION: self.vlm,
            ModelCategory.EMBEDDING: self.embedder,
            ModelCategory.SPEECH_RECOGNITION: self.stt,
            ModelCategory.SPEECH_SYNTHESIS: self.tts,
            ModelCategory.VOICE_ACTIVITY_DETECTION: self.vad,
            ModelCategory.SPEAKER_DIARIZATION: self.diarization,
            ModelCategory.SEMANTIC_SEGMENTATION: self.segmentation,
            ModelCategory.IMAGE_GENERATION: self.diffusion,
        }
        loader = loaders.get(category)
        if loader is None:
            raise SDKException.not_implemented(f"loading {category.name} models")
        return category, loader(model_id)

    def new_request_id(self) -> str:
        """A fresh id for one request, echoed back in the result and the started event."""
        return uuid.uuid4().hex


#: The process-wide runtime instance the namespaces talk to.
runtime = Runtime()


def is_catalog(model_id: str) -> bool:
    """True when ``model_id`` names a built-in catalog entry."""
    return is_catalog_id(model_id)

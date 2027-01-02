"""The ``models`` namespace: catalog, download, load and unload."""

from __future__ import annotations

import asyncio
import os
import shutil
import urllib.parse
from dataclasses import replace
from typing import AsyncIterator, Iterator, List, Optional

from .._runtime import _CATEGORY_FOR_TYPE, BUILTIN_VAD_ID, runtime
from .._model_registry_bridge import refresh as refresh_model_registry
from .._streaming import aiter_tokens, iter_tokens
from ..catalog import CATALOG, CatalogEntry, CatalogFile
from ..download import (
    _gguf_shard_set,
    _pick_gguf,
    has_files,
    models_root,
    projector_for,
    resolve_local,
)
from ..errors import SDKException
from ..events import DownloadEvent, DownloadEventKind
from ..inputs import ModelCategory, ModelFilter, ModelRegistration
from ..options import BackendPreference, LoadOptions, ModelRefreshOptions
from ..results import DownloadProgress, LoadedModel, ModelInfo, ModelsState

__all__ = ["models"]

# Catalog entries carry a coarse type string; these are the categories it maps to.
_TYPE_FOR_CATEGORY = {category: kind for kind, category in _CATEGORY_FOR_TYPE.items()}


def _basename(url: str) -> str:
    path = urllib.parse.urlparse(url).path
    return os.path.basename(urllib.parse.unquote(path)) or "model.bin"


def _entry(registration: ModelRegistration) -> CatalogEntry:
    """Build the catalog entry a registration describes."""
    kind = _TYPE_FOR_CATEGORY[registration.category]
    if registration.path:
        return CatalogEntry(
            type=kind,
            files=[],
            primary=registration.path,
            label=registration.label,
            path=registration.path,
            framework=registration.framework,
        )
    urls = ([registration.url] if registration.url else []) + list(registration.files)
    if not urls:
        raise SDKException.validation_failed(
            field_path="ModelRegistration",
            message="give a url, a list of files, or a local path",
        )
    files = [CatalogFile(url=u, name=_basename(u)) for u in urls]
    names = [f.name for f in files]
    primary, mmproj = registration.primary or names[0], None
    if registration.category == ModelCategory.VISION:
        models = [name for name in names if _pick_gguf([name])]  # not a config file or a projector
        if models and not registration.primary:
            primary = _gguf_shard_set(models[0], names)[0]
        mmproj = projector_for(primary, names)
    return CatalogEntry(
        type=kind,
        files=files,
        primary=primary,
        mmproj=mmproj,
        archive=registration.archive,
        label=registration.label,
        framework=registration.framework,
    )


class Models:
    """The model catalog and everything that changes what is on disk or resident."""

    def refresh(self, options: Optional[ModelRefreshOptions] = None) -> None:
        """Reconcile the shared native registry with managed model files.

        This best-effort operation is a no-op before initialization and logs refresh
        failures instead of raising, except that a native extension missing the refresh
        ABI raises ``SDKException`` with ``NOT_IMPLEMENTED``. ``prune_orphans`` clears
        download state for vanished or unfinished downloads without deleting files.
        Protobuf-backed refresh requires the optional ``runanywhere[rag]`` extra.
        """
        refresh_model_registry(options or ModelRefreshOptions())

    async def arefresh(self, options: Optional[ModelRefreshOptions] = None) -> None:
        """Async form of :meth:`refresh` (runs on the loop's default executor)."""
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, lambda: self.refresh(options))

    def list(self, filter: Optional[ModelFilter] = None) -> List[ModelInfo]:
        """Every known model, narrowed by ``filter``.

        Example:
            >>> downloaded = runanywhere.models.list(ModelFilter(downloaded=True))
            >>> print([m.id for m in downloaded])
        """
        out = [runtime.model_info(model_id) for model_id in sorted(CATALOG)]
        if filter is None:
            return out
        if filter.category is not None:
            out = [m for m in out if m.category == filter.category]
        if filter.downloaded is not None:
            out = [m for m in out if m.downloaded == filter.downloaded]
        return out

    def get(self, id: str) -> Optional[ModelInfo]:
        """Describe one model, or None when it is unknown."""
        if id not in CATALOG:
            return None
        return runtime.model_info(id)

    def register(self, model: ModelRegistration) -> ModelInfo:
        """Add a model to the catalog so it can be downloaded and loaded by id.

        A local ``path`` is used where it is, and :meth:`unregister` leaves it there. It is
        also written into the native registry, which is what lets a RAG session resolve the
        id. The catalog itself lives in this process only.

        With another address for a downloaded model, the next :meth:`download` or :meth:`load`
        gets the files again.

        Raises:
            SDKException: the registration is incomplete, or another model is loaded with this
                id; call :meth:`unload` or close the session first.
        """
        if not model.id:
            raise SDKException.validation_failed(field_path="id", message="a model needs an id")
        if model.id == BUILTIN_VAD_ID:
            raise SDKException.validation_failed(
                field_path="id", message=f"{BUILTIN_VAD_ID!r} is the built-in voice detector"
            )
        entry = _entry(model)
        before = CATALOG.get(model.id)
        is_same = before is not None and replace(before, label=entry.label) == entry
        if not is_same:
            self._require_unloaded(model.id, "you register another model with this id")
        if entry.path is not None:
            resolved = resolve_local(model.id, entry.type, entry.path)
            runtime.register_native(resolved, model.category, entry.framework)
        elif not is_same and model.id in runtime.registered_ids:
            runtime.unregister_native(model.id)  # it has the engine of the one before
        CATALOG[model.id] = entry
        return runtime.model_info(model.id)

    @staticmethod
    def _require_unloaded(id: str, action: str) -> None:
        if runtime.is_loaded(id):
            raise SDKException.invalid_state(
                f"Model '{id}' is currently loaded. Call models.unload('{id}'), or close the "
                f"voice or RAG session that uses it, before {action}."
            )

    def download(self, id: str) -> Iterator[DownloadEvent]:
        """Download a model, streaming progress then a terminal ``completed`` event.

        Raises:
            SDKException: the id is unknown or the download fails.

        Example:
            >>> for event in runanywhere.models.download("smollm2-135m"):
            ...     print(event.percent)
        """
        entry = CATALOG.get(id)
        holder: dict = {}

        def native_call(on_progress) -> None:
            holder["resolved"] = runtime.resolve(id, on_progress)

        last_percent = -1
        for progress in iter_tokens(native_call):
            if isinstance(progress, DownloadProgress) and progress.percent != last_percent:
                last_percent = progress.percent
                yield DownloadEvent(
                    kind=DownloadEventKind.PROGRESS,
                    file=progress.file,
                    bytes_done=progress.received,
                    bytes_total=progress.total,
                    percent=progress.percent,
                )
        if entry is not None and entry.archive:
            yield DownloadEvent(kind=DownloadEventKind.EXTRACTING)
        yield DownloadEvent(kind=DownloadEventKind.COMPLETED, model=runtime.model_info(id))

    async def adownload(self, id: str) -> AsyncIterator[DownloadEvent]:
        """Async form of :meth:`download`."""
        entry = CATALOG.get(id)

        def native_call(on_progress) -> None:
            runtime.resolve(id, on_progress)

        last_percent = -1
        inner = aiter_tokens(native_call)
        try:
            async for progress in inner:
                if isinstance(progress, DownloadProgress) and progress.percent != last_percent:
                    last_percent = progress.percent
                    yield DownloadEvent(
                        kind=DownloadEventKind.PROGRESS,
                        file=progress.file,
                        bytes_done=progress.received,
                        bytes_total=progress.total,
                        percent=progress.percent,
                    )
        finally:
            await inner.aclose()
        if entry is not None and entry.archive:
            yield DownloadEvent(kind=DownloadEventKind.EXTRACTING)
        yield DownloadEvent(kind=DownloadEventKind.COMPLETED, model=runtime.model_info(id))

    def delete(self, id: str) -> None:
        """Remove a downloaded model's files.

        Raises:
            SDKException: the id escapes the models directory, nothing is downloaded, or
                the model was registered with a ``path``, whose files are never deleted.
        """
        entry = CATALOG.get(id)
        if entry is not None and entry.path is not None:
            raise SDKException.invalid_state(
                f"Model '{id}' uses your own files at {entry.path}. Call models.unregister('{id}')."
            )
        root = os.path.realpath(models_root())
        directory = os.path.realpath(os.path.join(root, id))
        try:
            contained = directory != root and os.path.commonpath([root, directory]) == root
        except ValueError:  # different drives on Windows
            contained = False
        if not contained:
            raise SDKException.invalid_input(f"invalid model id: {id!r}")
        if not os.path.isdir(directory):
            raise SDKException.model_not_found(id)
        shutil.rmtree(directory, ignore_errors=True)
        runtime.unregister_native(id)

    def load(self, id: str, options: Optional[LoadOptions] = None) -> LoadedModel:
        """Load a model into its category now, instead of on first use.

        Only a single ``options.backend_preferences`` entry (equivalently the deprecated
        ``framework``) would even be meaningful here — but the bridge's
        ``load_model(path, id, name)`` has no placement parameters at all, so any placement
        knob on ``options`` fails preflight rather than being silently dropped.

        Raises:
            SDKException: the model cannot be resolved or loaded, or ``options`` sets a
                placement knob the bridge cannot honor.
        """
        category, handle = runtime.load(id, options)
        info, entry = self.get(id), CATALOG.get(id)
        requested = entry.framework if entry is not None else None
        return LoadedModel(
            id,
            category,
            requested_backend=None if requested is None else BackendPreference(requested),
            actual_backend=info.framework if info is not None and requested is None else None,
            close_handler=lambda _id: runtime.unload_handle(category, handle),
        )

    async def aload(self, id: str, options: Optional[LoadOptions] = None) -> LoadedModel:
        """Async form of :meth:`load` (runs on the loop's default executor)."""
        loop = asyncio.get_running_loop()
        return await loop.run_in_executor(None, lambda: self.load(id, options))

    def unload(self, id: str) -> None:
        """Release one resident model by ``id``, in every category that has it. Idempotent.

        An open voice or RAG session has its models for itself, and keeps them until it closes.

        Raises:
            SDKException: the unload fails.
        """
        runtime.unload_model(id)

    async def aunload(self, id: str) -> None:
        """Async form of :meth:`unload` (runs on the loop's default executor)."""
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, lambda: self.unload(id))

    def unload_all(self, category: Optional[ModelCategory] = None) -> None:
        """Unload the model resident under ``category``, or every resident model when
        ``category`` is None.

        This is the only category/global unload; :meth:`unload` releases exactly one model
        by id.
        """
        runtime.unload(category)

    async def aunload_all(self, category: Optional[ModelCategory] = None) -> None:
        """Async form of :meth:`unload_all` (runs on the loop's default executor)."""
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, lambda: self.unload_all(category))

    def state(self) -> ModelsState:
        """What is resident, plus disk used and free."""
        return runtime.state()

    def unregister(self, id: str) -> None:
        """Remove ``id`` from the catalog. Registration metadata only — ``id`` must already
        be unloaded and have no downloaded files.

        Raises:
            SDKException: ``id`` is unknown, still loaded, or still has downloaded files;
                call :meth:`unload`/:meth:`delete` first.
        """
        info = self.get(id)
        if info is None:
            raise SDKException.model_not_found(id)
        self._require_unloaded(id, "unregister")
        entry = CATALOG[id]
        if entry.path is None and has_files(os.path.join(models_root(), id), entry):
            raise SDKException.invalid_state(
                f"Model '{id}' still has local artifacts. Call models.delete('{id}') before unregister."
            )
        CATALOG.pop(id, None)
        runtime.unregister_native(id)

    async def aunregister(self, id: str) -> None:
        """Async form of :meth:`unregister` (runs on the loop's default executor)."""
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, lambda: self.unregister(id))


#: The ``models`` namespace.
models = Models()

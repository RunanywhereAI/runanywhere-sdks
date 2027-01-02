"""Hermetic tests for download.py: local Range-capable HTTP server, no real network."""
from __future__ import annotations

import http.server
import io
import os
import re
import tarfile
import threading
from typing import ClassVar

import pytest

import runanywhere as ra
from runanywhere import ModelCategory, ModelRegistration
from runanywhere.download import (
    assert_remote_supported,
    download_file,
    is_remote_source,
    models_root,
    resolve_model,
)
from runanywhere.errors import SDKException

PAYLOAD = b"the quick brown fox jumps over the lazy dog" * 500  # 21500 bytes


class _RangeHandler(http.server.BaseHTTPRequestHandler):
    """Serves a single fixed payload with Range support + a 416 when fully requested."""

    body = PAYLOAD

    def log_message(self, *args):  # silence test output
        pass

    def do_GET(self) -> None:
        total = len(self.body)
        rng = self.headers.get("Range")
        if rng:
            m = re.match(r"bytes=(\d+)-(\d*)", rng)
            start = int(m.group(1)) if m else 0
            end = int(m.group(2)) if (m and m.group(2)) else total - 1
            # 416 when the requested start is at/after the end of the resource — this is
            # the "part is already complete" case the resumer must finalize on.
            if start >= total:
                self.send_response(416)
                self.send_header("Content-Range", f"bytes */{total}")
                self.end_headers()
                return
            chunk = self.body[start : end + 1]
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
            self.send_header("Content-Length", str(len(chunk)))
            self.send_header("Accept-Ranges", "bytes")
            self.end_headers()
            self.wfile.write(chunk)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(total))
        self.send_header("Accept-Ranges", "bytes")
        self.end_headers()
        self.wfile.write(self.body)


@pytest.fixture()
def server():
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _RangeHandler)
    thread = threading.Thread(target=srv.serve_forever, daemon=True)
    thread.start()
    host, port = srv.server_address
    try:
        yield f"http://{host}:{port}/file.bin"
    finally:
        srv.shutdown()
        srv.server_close()
        thread.join(timeout=5)


def test_download_full(server, tmp_path):
    dest = os.path.join(tmp_path, "out.bin")
    seen: list[int] = []
    download_file(server, dest, on_progress=lambda p: seen.append(p.percent))
    assert os.path.exists(dest)
    assert not os.path.exists(dest + ".part")  # .part renamed away on success
    with open(dest, "rb") as f:
        assert f.read() == PAYLOAD
    assert seen and seen[-1] == 100


def test_download_resumes_from_partial(server, tmp_path):
    """A surviving .part must be resumed via Range (206) and finalized, not refetched."""
    dest = os.path.join(tmp_path, "out.bin")
    split = 8000
    # Simulate an interrupted attempt: a partial .part on disk.
    with open(dest + ".part", "wb") as f:
        f.write(PAYLOAD[:split])

    progress: list = []
    download_file(server, dest, on_progress=progress.append)

    assert os.path.exists(dest)
    assert not os.path.exists(dest + ".part")
    with open(dest, "rb") as f:
        assert f.read() == PAYLOAD
    # Resume => the first progress report already accounts for the pre-existing bytes,
    # and the total equals the full payload (start_at + remaining).
    assert progress[0].received >= split
    assert progress[-1].total == len(PAYLOAD)
    assert progress[-1].received == len(PAYLOAD)


def test_download_finalizes_complete_part_on_416(server, tmp_path):
    """A .part that is ALREADY the whole file must finalize on a 416, not error."""
    dest = os.path.join(tmp_path, "out.bin")
    with open(dest + ".part", "wb") as f:
        f.write(PAYLOAD)  # exactly complete

    download_file(server, dest)  # server returns 416 for start >= total

    assert os.path.exists(dest)
    assert not os.path.exists(dest + ".part")
    with open(dest, "rb") as f:
        assert f.read() == PAYLOAD


def test_download_restarts_on_stale_oversized_part(server, tmp_path):
    """An oversized .part (416 whose total != our size) is discarded and refetched clean."""
    dest = os.path.join(tmp_path, "out.bin")
    with open(dest + ".part", "wb") as f:
        f.write(PAYLOAD + b"EXTRA-STALE-BYTES")  # larger than the resource -> 416

    download_file(server, dest)

    assert os.path.exists(dest)
    with open(dest, "rb") as f:
        assert f.read() == PAYLOAD  # clean full payload, not the stale oversized bytes


def test_download_http_error(server, tmp_path):
    dest = os.path.join(tmp_path, "out.bin")
    # Point at a path the handler 200s regardless (it serves the same body for any path),
    # so instead exercise the error path via a closed port.
    bad_url = "http://127.0.0.1:1/nope.bin"
    with pytest.raises(Exception):
        download_file(bad_url, dest)


def test_is_remote_source_classification(tmp_path):
    assert is_remote_source("https://huggingface.co/owner/repo/resolve/main/model.gguf") is True
    assert is_remote_source("http://example.com/x.bin") is True
    assert is_remote_source("owner/repo") is True  # bare HF repo id
    assert is_remote_source("owner/repo:model.gguf") is True  # repo:file form
    # `owner/file.gguf` is a local relative path, not an HF repo id.
    assert is_remote_source("owner/model.gguf") is False
    # Windows-style paths are local.
    assert is_remote_source(r"C:\models\x.gguf") is False
    assert is_remote_source(r"models\x.gguf") is False
    # A plain local file that exists is not remote.
    local = os.path.join(tmp_path, "model.gguf")
    with open(local, "wb") as f:
        f.write(b"x")
    assert is_remote_source(local) is False


def test_assert_remote_supported():
    # Remote embedder/stt/tts sources are rejected.
    for kind in ("embedder", "stt", "tts"):
        with pytest.raises(SDKException):
            assert_remote_supported("https://x/y.gguf", kind)
    # llm/vlm remote sources are allowed (no raise).
    assert assert_remote_supported("https://x/y.gguf", "llm") is None
    assert assert_remote_supported("https://x/y.gguf", "vlm") is None
    # A local path is fine for any kind.
    assert assert_remote_supported("/some/local/path", "embedder") is None


def test_resolve_model_local_path_unchanged(tmp_path):
    local = os.path.join(tmp_path, "my-model.gguf")
    with open(local, "wb") as f:
        f.write(b"gguf-bytes")
    resolved = resolve_model(local)
    assert resolved.primary == local
    assert resolved.type == "path"
    assert resolved.id == local
    assert resolved.dir == os.path.dirname(local)
    assert resolved.mmproj is None


def test_resolve_model_direct_url(server, tmp_path):
    """A direct http(s) URL downloads to a hashed cache dir and returns type='path'."""
    resolved = resolve_model(server, dir=str(tmp_path))
    assert resolved.type == "path"
    assert resolved.id.startswith("url-")
    assert os.path.exists(resolved.primary)
    assert os.path.basename(resolved.primary) == "file.bin"
    with open(resolved.primary, "rb") as f:
        assert f.read() == PAYLOAD


def test_models_root_is_in_the_home_directory(monkeypatch, tmp_path):
    monkeypatch.delenv("RUNANYWHERE_HOME", raising=False)
    assert models_root() == os.path.join(os.path.expanduser("~"), ".runanywhere", "models")
    monkeypatch.setenv("RUNANYWHERE_HOME", str(tmp_path))
    assert models_root() == os.path.join(str(tmp_path), "models")


def test_download_once_dedups_concurrent_calls(monkeypatch, tmp_path):
    """Concurrent _download_once for one dest: exactly one real download; waiters return after it
    finishes (never handing back a path to a not-yet-written file)."""
    import threading
    import time

    from runanywhere import download as dl

    calls = []

    def slow_download(url, dest, on_progress):
        calls.append(dest)
        time.sleep(0.25)
        with open(dest, "w") as f:
            f.write("done")

    monkeypatch.setattr(dl, "download_file", slow_download)
    dest = str(tmp_path / "m.gguf")
    completed: list[bool] = []

    def run() -> None:
        dl._download_once("u", dest, None)
        # Assert completion from THIS waiter — join() alone can hide early returns.
        with open(dest) as f:
            completed.append(f.read() == "done")

    threads = [threading.Thread(target=run) for _ in range(4)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert calls.count(dest) == 1  # only one thread actually downloaded
    assert completed == [True] * len(threads)


def test_download_once_propagates_owner_failure(monkeypatch, tmp_path):
    """If the owning download FAILS, every waiter must raise too — never return a path to a file
    that was never written (one transient error must not silently become N broken model loads)."""
    import threading
    import time

    from runanywhere import download as dl

    started = threading.Event()

    def failing_download(url, dest, on_progress):
        started.set()
        time.sleep(0.2)  # hold the slot so the other callers queue as waiters
        raise SDKException.generation_failed("network boom")

    monkeypatch.setattr(dl, "download_file", failing_download)
    dest = str(tmp_path / "m.gguf")
    errors: list = []

    def run():
        try:
            dl._download_once("u", dest, None)
        except BaseException as exc:  # noqa: BLE001 - record whatever propagated
            errors.append(exc)

    threads = [threading.Thread(target=run) for _ in range(4)]
    threads[0].start()
    assert started.wait(3)  # thread 0 owns the download before the others queue behind it
    for t in threads[1:]:
        t.start()
    for t in threads:
        t.join(5)
    # Owner + 3 waiters all fail, all as SDKException (waiters wrap the owner's error).
    assert len(errors) == 4
    assert all(isinstance(e, SDKException) for e in errors)


def _tar_bz2(*names: str) -> bytes:
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w:bz2") as tar:
        for name in names:
            tar.addfile(tarfile.TarInfo(name))
    return out.getvalue()


class _TwoVersions(_RangeHandler):
    """Another file at each address."""

    bodies: ClassVar[dict[str, bytes]] = {
        "/v1/model.gguf": b"1" * 5000,
        "/v2/model.gguf": b"2" * 5000,
        "/v1/mmproj.gguf": b"p" * 100,
        "/other/mmproj.gguf": b"o" * 100,
        "/tiny.en-encoder.onnx": b"e" * 100,
        "/tiny.en-decoder.onnx": b"d" * 100,
        "/tiny.en-tokens.txt": b"<blk> 0\n",
        "/voice-1.tar.bz2": _tar_bz2("voice/model.onnx", "voice/only-in-1.onnx"),
        "/voice-2.tar.bz2": _tar_bz2("voice/model.onnx", "voice/only-in-2.onnx"),
        # the last one cannot be extracted: its folder is a file
        "/voice-3.tar.bz2": _tar_bz2(
            "voice/model.onnx", "voice/only-in-3.onnx", "voice/model.onnx/x"
        ),
    }
    asked: list

    @property
    def body(self) -> bytes:
        return self.bodies[self.path]

    def do_GET(self) -> None:
        self.asked.append(self.path)
        super().do_GET()


@pytest.fixture()
def versions(sdk, monkeypatch):
    """The server with two versions of a model, and the list of what was asked of it."""
    monkeypatch.setattr(_TwoVersions, "asked", [], raising=False)
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _TwoVersions)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        yield f"http://127.0.0.1:{srv.server_port}", _TwoVersions.asked
    finally:
        srv.shutdown()
        srv.server_close()


def _register(url: str, **more) -> None:
    ra.models.register(ModelRegistration("mine", ModelCategory.LANGUAGE, url=url, **more))


def _download() -> None:
    assert list(ra.models.download("mine"))[-1].model.downloaded


def _read(name: str = "model.gguf") -> bytes:
    with open(os.path.join(models_root(), "mine", name), "rb") as f:
        return f.read()


def test_a_model_with_another_address_is_downloaded_again(versions):
    base, asked = versions
    projector = [f"{base}/v1/mmproj.gguf"]
    _register(f"{base}/v1/model.gguf", files=projector)
    _download()
    _register(f"{base}/v2/model.gguf", files=projector)
    assert not ra.models.get("mine").downloaded
    with pytest.raises(SDKException, match="local artifacts"):
        ra.models.unregister("mine")
    for _ in range(2):
        _download()
        assert _read() == b"2" * 5000
    assert asked == ["/v1/model.gguf", "/v1/mmproj.gguf", "/v2/model.gguf"]


def test_an_archive_with_another_address_replaces_what_was_extracted(versions):
    base, asked = versions
    for version in ("1", "2", "2"):
        _register(f"{base}/voice-{version}.tar.bz2", archive=True, primary="voice")
        _download()
        folder = os.path.join(models_root(), "mine", "voice")
        assert sorted(os.listdir(folder)) == ["model.onnx", f"only-in-{version}.onnx"]
    assert asked == ["/voice-1.tar.bz2", "/voice-2.tar.bz2"]


def test_an_archive_extracted_in_part_is_not_taken_for_the_version_before(versions):
    base, _ = versions
    folder = os.path.join(models_root(), "mine", "voice")
    _register(f"{base}/voice-1.tar.bz2", archive=True, primary="voice")
    _download()
    _register(f"{base}/voice-3.tar.bz2", archive=True, primary="voice")
    with pytest.raises(SDKException, match="extraction failed"):
        _download()
    assert sorted(os.listdir(folder)) == ["model.onnx", "only-in-3.onnx"]
    _register(f"{base}/voice-1.tar.bz2", archive=True, primary="voice")
    assert not ra.models.get("mine").downloaded
    _download()
    assert sorted(os.listdir(folder)) == ["model.onnx", "only-in-1.onnx"]


@pytest.mark.parametrize("primary", [".", "../other"])
def test_an_archive_never_removes_what_is_not_its_own(versions, primary):
    base, _ = versions
    other = os.path.join(models_root(), "other")
    os.makedirs(other)
    for version in ("1", "2"):
        _register(f"{base}/voice-{version}.tar.bz2", archive=True, primary=primary)
        list(ra.models.download("mine"))
    assert os.path.isdir(other) and os.path.isdir(os.path.join(models_root(), "mine"))


def test_a_part_from_another_address_is_not_resumed(versions, monkeypatch):
    base, _ = versions
    with monkeypatch.context() as patch:
        patch.setattr(_TwoVersions, "send_header", _send_double_length)
        _register(f"{base}/v1/model.gguf")
        with pytest.raises(SDKException, match="incomplete"):
            _download()
    assert _read("model.gguf.part") == b"1" * 5000
    with open(os.path.join(models_root(), "mine", "model.gguf.part"), "r+b") as part:
        part.truncate(1000)
    _register(f"{base}/v2/model.gguf")
    _download()
    assert _read() == b"2" * 5000


def _send_double_length(self, name: str, value: str) -> None:
    value = str(2 * int(value)) if name == "Content-Length" else value
    http.server.BaseHTTPRequestHandler.send_header(self, name, value)


def test_a_file_from_before_sources_were_kept_is_not_downloaded_again(versions):
    base, asked = versions
    os.makedirs(os.path.join(models_root(), "mine"))
    with open(os.path.join(models_root(), "mine", "model.gguf"), "wb") as f:
        f.write(b"old")
    _register(f"{base}/v1/model.gguf")
    _download()
    assert (_read(), asked) == (b"old", [])
    _register(f"{base}/v2/model.gguf")
    _download()
    assert _read() == b"2" * 5000


def test_what_is_kept_of_a_file_is_not_taken_for_it(versions):
    base, _ = versions
    names = ["tiny.en-decoder.onnx", "tiny.en-encoder.onnx", "tiny.en-tokens.txt"]
    files = [f"{base}/{name}" for name in names]
    ra.models.register(
        ModelRegistration("mine", ModelCategory.SPEECH_RECOGNITION, files=files, primary=".")
    )
    _download()
    found = os.listdir(resolve_model("mine").primary)
    # sherpa gets the folder and looks for its files by a part of the name, also in hidden ones
    assert [name for name in found if "tokens" in name and ".txt" in name] == names[2:]
    assert all(name.startswith("._") for name in set(found) - set(names))


def test_two_files_with_one_name_are_downloaded_once(versions):
    base, asked = versions
    for _ in range(2):
        _register(f"{base}/v1/mmproj.gguf", files=[f"{base}/other/mmproj.gguf"])
        _download()
    assert asked == ["/v1/mmproj.gguf"]


class _TwoCalls:
    """Two calls for the model ``mine``: the second one comes while the first is stopped."""

    def __init__(self) -> None:
        self.stopped, self.go_on, self.first_done = (threading.Event() for _ in range(3))
        self.failed: list[str] = []

    def stop_first(self) -> None:
        if not self.stopped.is_set():
            self.stopped.set()
            assert self.go_on.wait(5)

    def run(self, before_second) -> None:
        first = threading.Thread(target=self._resolve, args=("first",))
        second = threading.Thread(target=self._resolve, args=("second",))
        first.start()
        assert self.stopped.wait(5)
        before_second()
        second.start()
        second.join(0.2)  # it has to come before the first goes on
        self.go_on.set()
        first.join(5)
        self.first_done.set()
        second.join(5)

    def _resolve(self, name: str) -> None:
        try:
            resolve_model("mine")
        except SDKException:
            self.failed.append(name)


@pytest.mark.parametrize("first_fails", [False, True])
def test_a_download_waits_for_one_from_another_address_and_then_starts(
    versions, monkeypatch, first_fails
):
    from runanywhere import download as dl

    base, _ = versions
    calls, real = _TwoCalls(), dl.download_file

    def download(url, dest, on_progress):
        calls.stop_first()
        if first_fails and "/v1/" in url:
            raise SDKException.storage_error(f"HTTP 404 for {url}")
        real(url, dest, on_progress)

    monkeypatch.setattr(dl, "download_file", download)
    _register(f"{base}/v1/model.gguf")
    calls.run(before_second=lambda: _register(f"{base}/v2/model.gguf"))
    assert calls.failed == (["first"] if first_fails else [])
    assert _read() == b"2" * 5000


def test_a_file_is_not_taken_before_its_address_is_saved(versions, monkeypatch):
    from runanywhere import download as dl

    base, _ = versions
    calls, real = _TwoCalls(), dl._save_source

    def save(path, source):
        if not path.endswith(".part"):
            calls.stop_first()
        real(path, source)

    monkeypatch.setattr(dl, "_save_source", save)
    _register(f"{base}/v1/model.gguf")
    calls.run(before_second=lambda: _register(f"{base}/v2/model.gguf"))
    assert calls.failed == []
    assert _read() == b"2" * 5000


def test_two_downloads_of_an_archive_leave_all_its_files(versions, monkeypatch):
    from runanywhere import download as dl

    base, _ = versions
    calls, real = _TwoCalls(), dl._extract_tar_bz2

    def extract(archive, dest_dir):
        if calls.stopped.is_set():
            assert calls.first_done.wait(5)
        real(archive, dest_dir)
        calls.stop_first()

    _register(f"{base}/voice-1.tar.bz2", archive=True, primary="voice")
    _download()
    _register(f"{base}/voice-2.tar.bz2", archive=True, primary="voice")
    monkeypatch.setattr(dl, "_extract_tar_bz2", extract)
    calls.run(before_second=lambda: None)
    assert calls.failed == []
    folder = os.path.join(models_root(), "mine", "voice")
    assert sorted(os.listdir(folder)) == ["model.onnx", "only-in-2.onnx"]

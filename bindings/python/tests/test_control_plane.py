"""What the Python SDK sends to the RunAnywhere backend, and when.

The core builds every path and body and decides who signs in;
``core/tests/test_backend_contract.cpp`` covers that. This file covers the parts that are
Python: the ``urllib`` transport, whether ``initialize`` starts the control plane, and, when
the native module is built, what a whole run sends.
"""

from __future__ import annotations

import http.server
import json
import os
import subprocess
import sys
import threading
import time
from typing import Iterator, List, Optional

_PKG_PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _PKG_PARENT not in sys.path:
    sys.path.insert(0, _PKG_PARENT)

import pytest  # noqa: E402

import runanywhere as ra  # noqa: E402
from runanywhere import Environment  # noqa: E402
from runanywhere._proto import model_types_pb2, sdk_init_pb2  # noqa: E402
from runanywhere._runtime import _http_post  # noqa: E402

from conftest import requires_native  # noqa: E402

API_KEY = "contract-test-api-key"
BASE_URL = "https://backend.contract.test"
STAGING_URL = "https://staging.contract.test"
SIGN_IN_PATH = "/api/v1/auth/sdk/authenticate"
REFRESH_PATH = "/api/v1/auth/sdk/refresh"
TELEMETRY_PATH = "/api/v2/sdk/telemetry"
SIGNED_IN = {
    "access_token": "contract-jwt",
    "refresh_token": "contract-refresh",
    "device_id": "contract-device",
    "organization_id": "contract-org",
    "token_type": "bearer",
    "expires_in": 3600,
}
HEADERS = [("Content-Type", "application/json"), ("apikey", API_KEY)]


# --------------------------------------------------------------------------- transport
class Backend:
    """A local HTTP server that records what it gets."""

    def __init__(
        self, status: int = 200, location: Optional[str] = None, token_lifetime: int = 3600
    ) -> None:
        self.requests: List[dict] = []
        backend = self
        answers = {
            SIGN_IN_PATH: {**SIGNED_IN, "expires_in": token_lifetime},
            REFRESH_PATH: {**SIGNED_IN, "access_token": "renewed-jwt"},
        }

        class Handler(http.server.BaseHTTPRequestHandler):
            def answer(self) -> None:
                length = int(self.headers.get("Content-Length") or 0)
                body = json.dumps(answers.get(self.path, {})).encode()
                backend.requests.append(
                    {
                        "method": self.command,
                        "path": self.path,
                        "headers": dict(self.headers.items()),
                        "body": self.rfile.read(length),
                    }
                )
                if self.path == REFRESH_PATH:
                    time.sleep(0.5)  # long enough for the other threads to need the token too
                self.send_response(status)
                if location is not None:
                    self.send_header("Location", location)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            do_GET = do_POST = answer

            def log_message(self, *_args: object) -> None:
                pass

        self._server = http.server.HTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self._server.server_port}"
        self._thread = threading.Thread(target=self._server.serve_forever, daemon=True)
        self._thread.start()

    def close(self) -> None:
        self._server.shutdown()
        self._server.server_close()
        self._thread.join()


@pytest.fixture()
def backend() -> Iterator[Backend]:
    server = Backend()
    yield server
    server.close()


@pytest.fixture()
def redirecting(backend: Backend) -> Iterator[Backend]:
    server = Backend(status=302, location=f"{backend.url}/elsewhere")
    yield server
    server.close()


def test_a_request_is_sent_as_the_core_built_it(backend: Backend) -> None:
    result = _http_post("POST", f"{backend.url}/api/v2/x", HEADERS, b'{"a":1}', 5000, False)

    assert result is not None
    assert (result[0], result[2]) == (200, b"{}")
    (request,) = backend.requests
    assert (request["method"], request["path"]) == ("POST", "/api/v2/x")
    assert request["body"] == b'{"a":1}'
    sent = {name.lower(): value for name, value in request["headers"].items()}
    assert sent["apikey"] == API_KEY
    assert sent["content-type"] == "application/json"


def test_the_key_does_not_follow_a_redirect(redirecting: Backend, backend: Backend) -> None:
    result = _http_post("POST", f"{redirecting.url}/api", HEADERS, b"{}", 5000, False)

    assert result is not None and result[0] == 302
    assert len(redirecting.requests) == 1
    assert backend.requests == []


def test_a_redirect_is_followed_when_the_core_allows_it(
    redirecting: Backend, backend: Backend
) -> None:
    result = _http_post("GET", f"{redirecting.url}/file", [], b"", 5000, True)

    assert result is not None and result[0] == 200
    assert backend.requests[0]["path"] == "/elsewhere"


def test_an_error_status_is_an_answer() -> None:
    server = Backend(status=401)
    try:
        result = _http_post("POST", server.url, HEADERS, b"{}", 5000, False)
    finally:
        server.close()

    assert result is not None and result[0] == 401


def test_no_answer_is_none(backend: Backend) -> None:
    backend.close()

    assert _http_post("POST", backend.url, HEADERS, b"{}", 5000, False) is None


# --------------------------------------------------------------------------- initialize
@pytest.fixture()
def control_plane(fake_core, monkeypatch, tmp_path) -> Iterator[list]:
    """The arguments of every ``configure_control_plane`` call of this SDK run."""
    calls: list = []
    monkeypatch.setenv("RUNANYWHERE_HOME", str(tmp_path))
    fake_core.has_control_plane = True
    fake_core.dev_staging_base_url = lambda: STAGING_URL
    fake_core.device_persistent_id = lambda: "contract-device"
    fake_core.configure_control_plane = lambda *args: calls.append(args)
    yield calls
    ra.reset()


def phase1_of(call: tuple) -> sdk_init_pb2.SdkInitPhase1Request:
    return sdk_init_pb2.SdkInitPhase1Request.FromString(call[11])


def test_an_account_starts_the_control_plane(control_plane: list) -> None:
    ra.initialize(api_key=API_KEY, base_url=BASE_URL)

    (call,) = control_plane
    assert call[:5] == (_http_post, 2, API_KEY, BASE_URL, "contract-device")
    assert call[7] == "python"
    phase1 = phase1_of(call)
    assert phase1.environment == model_types_pb2.SDK_ENVIRONMENT_PRODUCTION
    assert (phase1.api_key, phase1.base_url) == (API_KEY, BASE_URL)
    assert phase1.device_id == "contract-device"


@pytest.mark.parametrize("base_url", [None, BASE_URL])
def test_the_default_sends_nothing_without_a_key(control_plane: list, base_url) -> None:
    ra.initialize(base_url=base_url)

    assert control_plane == []


def test_development_without_a_key_uses_the_built_in_url(control_plane: list) -> None:
    ra.initialize(environment=Environment.DEVELOPMENT)

    (call,) = control_plane
    assert call[1:4] == (0, "", STAGING_URL)
    phase1 = phase1_of(call)
    assert phase1.environment == model_types_pb2.SDK_ENVIRONMENT_DEVELOPMENT
    assert (phase1.api_key, phase1.base_url) == ("", STAGING_URL)


def test_development_without_a_built_in_url_sends_nothing(control_plane: list, fake_core) -> None:
    fake_core.dev_staging_base_url = lambda: ""

    ra.initialize(environment=Environment.DEVELOPMENT)

    assert control_plane == []


# --------------------------------------------------------------------------- a whole run
def header(request: dict, name: str) -> Optional[str]:
    return {key.lower(): value for key, value in request["headers"].items()}.get(name.lower())


@requires_native
@pytest.mark.parametrize("api_key", [API_KEY, None])
def test_a_run_sends_its_telemetry(backend: Backend, monkeypatch, tmp_path, api_key) -> None:
    monkeypatch.setenv("RUNANYWHERE_HOME", str(tmp_path))

    ra.initialize(api_key=api_key, base_url=backend.url, environment=Environment.DEVELOPMENT)
    ra.reset()

    paths = [request["path"] for request in backend.requests]
    telemetry = [r for r in backend.requests if r["path"].startswith(TELEMETRY_PATH)]
    assert paths.count(SIGN_IN_PATH) == (1 if api_key else 0)
    assert telemetry
    expected = "Bearer contract-jwt" if api_key else None
    assert {header(request, "Authorization") for request in telemetry} == {expected}


@requires_native
def test_production_refuses_an_http_backend(backend: Backend, monkeypatch, tmp_path) -> None:
    monkeypatch.setenv("RUNANYWHERE_HOME", str(tmp_path))

    ra.initialize(api_key=API_KEY, base_url=backend.url)
    ra.reset()

    assert backend.requests == []


# In a process of its own: when threads wait for each other here, all of Python stops.
TWO_DETECTORS = """
import sys
import threading

import numpy as np

import runanywhere as ra
from runanywhere._runtime import runtime

ra.initialize(api_key=sys.argv[1], base_url=sys.argv[2], environment=ra.Environment.DEVELOPMENT)
core = runtime.core()
detectors = [core.create_vad(0.01), core.create_vad(0.01)]
silence = np.zeros(1600, np.float32)
speech = np.sin(np.arange(1600) * 0.1).astype(np.float32)


def listen(detector):
    for frame in [silence] * 40 + [speech] * 20:
        core.vad_process(detector, frame)
        for other in detectors:
            core.vad_is_active(other)


threads = [threading.Thread(target=listen, args=(detector,)) for detector in detectors]
for thread in threads:
    thread.start()
for thread in threads:
    thread.join()
ra.reset()
"""


@requires_native
def test_threads_that_need_a_new_token_at_once_do_not_block_python(tmp_path) -> None:
    server = Backend(token_lifetime=1)
    try:
        subprocess.run(
            [sys.executable, "-c", TWO_DETECTORS, API_KEY, server.url],
            env={**os.environ, "PYTHONPATH": _PKG_PARENT, "RUNANYWHERE_HOME": str(tmp_path)},
            check=True,
            timeout=30,
        )
    finally:
        server.close()

    paths = [request["path"] for request in server.requests]
    assert paths.count(REFRESH_PATH) == 1
    speech = [r for r in server.requests if b"vad.speech.started" in r["body"]]
    assert [header(request, "Authorization") for request in speech] == ["Bearer renewed-jwt"] * 2

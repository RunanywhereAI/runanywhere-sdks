"""Exercise the public LLM proto path from a wheel installed without extras."""

from __future__ import annotations

import importlib.util
import os
import sys
from pathlib import Path
from tempfile import TemporaryDirectory
from typing import Callable
from unittest.mock import patch

import runanywhere as ra
from fake_core import FakeCore
from runanywhere import _native


class _ProtoCore(FakeCore):
    """Use the existing fake native core, but take the production proto path."""

    def __init__(self) -> None:
        super().__init__()
        self.prefer_legacy_generate = False
        self.requests = 0

    def llm_generate_stream_proto(self, request: bytes, on_event: Callable[[bytes], bool]) -> None:
        from runanywhere._proto import finish_reason_pb2 as fr_pb
        from runanywhere._proto import llm_service_pb2 as llm_pb

        message = llm_pb.LLMGenerateRequest.FromString(request)
        assert message.messages[-1].content == "Hello"
        self.requests += 1
        token = llm_pb.LLMStreamEvent(
            event_kind=llm_pb.LLM_STREAM_EVENT_KIND_TOKEN, token="ok"
        )
        assert on_event(token.SerializeToString())
        completed = llm_pb.LLMStreamEvent(
            event_kind=llm_pb.LLM_STREAM_EVENT_KIND_COMPLETED,
            finish_reason=fr_pb.FINISH_REASON_STOP,
        )
        completed.result.text = "ok"
        completed.result.finish_reason = fr_pb.FINISH_REASON_STOP
        assert on_event(completed.SerializeToString())


def main() -> None:
    # A source checkout or the build interpreter would not test wheel dependencies.
    assert sys.prefix != sys.base_prefix, "smoke test requires a fresh virtual environment"
    assert Path(ra.__file__).resolve().is_relative_to(Path(sys.prefix).resolve())
    for module in ("pytest", "fastapi", "grpc_tools"):
        assert importlib.util.find_spec(module) is None, f"unexpected extra: {module}"
    core = _ProtoCore()
    with TemporaryDirectory() as tmp, patch.dict(os.environ, {"RUNANYWHERE_HOME": tmp}):
        model = Path(tmp) / "model.gguf"
        model.write_bytes(b"gguf")
        with patch.object(_native, "get_core", return_value=core):
            ra.initialize()
            try:
                options = ra.LlmOptions(model=str(model))
                result = ra.llm.generate("Hello", options)
                assert result.text == "ok"
                assert result.finish_reason == ra.FinishReason.STOP
                events = list(ra.llm.generate_stream("Hello", options))
                assert "".join(event.text for event in events if event.is_token) == "ok"
                assert events[-1].result is not None
                assert events[-1].result.finish_reason == ra.FinishReason.STOP
                assert core.requests == 2
            finally:
                ra.reset()
    print("Base wheel: public LLM generation and streaming passed")


if __name__ == "__main__":
    main()

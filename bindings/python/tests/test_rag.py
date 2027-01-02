"""The ``rag`` namespace, over an in-process implementation of the native ``rag_*`` byte ABI.

No native build and no models: the fake core parses and builds the exact proto messages
commons would, so config marshaling, ingest, search, query, streaming, stats and lifecycle are
all covered. Skips cleanly when the protobuf runtime (the ``[rag]`` extra) is absent.
"""
from __future__ import annotations

import os
import sys
from fractions import Fraction

_PKG_PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _PKG_PARENT not in sys.path:
    sys.path.insert(0, _PKG_PARENT)

import pytest  # noqa: E402

pytest.importorskip("google.protobuf", reason="RAG tests need the [rag] extra (protobuf)")

from fake_core import FakeCore  # noqa: E402

import runanywhere as ra  # noqa: E402
import runanywhere._native as _native  # noqa: E402
from runanywhere import (  # noqa: E402
    ErrorCode,
    LlmOptions,
    Match,
    ModelCategory,
    ModelRef,
    ModelRegistration,
    RagConfig,
    RagDocument,
    RagQueryOptions,
    RagResult,
    RagRetrievalOptions,
    RagVectorStore,
    RagSession,
    ReasoningMode,
    ReasoningOptions,
    SDKException,
)
from runanywhere._proto import rag_pb2 as pb  # noqa: E402
from runanywhere._runtime import runtime  # noqa: E402
from runanywhere.events import RagEventKind  # noqa: E402
from runanywhere.inputs import InferenceFramework  # noqa: E402
from runanywhere.results import ResolvedModel  # noqa: E402


class RagCore(FakeCore):
    """The shared fake core plus the RAG byte ABI."""

    def __init__(self, *, fail_query: bool = False) -> None:
        super().__init__()
        self.docs: list = []
        self.created_config = None
        self.last_query = None
        self.last_search = None
        self.cancelled = False
        self.destroyed = False
        self._fail_query = fail_query

    def rag_session_create(self, config_bytes):
        config = pb.RAGConfiguration()
        config.ParseFromString(config_bytes)
        self.created_config = config
        return 7

    def rag_ingest(self, handle, document_bytes):
        document = pb.RAGDocument()
        document.ParseFromString(document_bytes)
        self.docs.append(document)
        stats = pb.RAGStatistics(indexed_documents=len(self.docs), indexed_chunks=len(self.docs))
        return stats.SerializeToString()

    def rag_query(self, handle, query_bytes):
        query = pb.RAGQueryOptions()
        query.ParseFromString(query_bytes)
        self.last_query = query
        result = pb.RAGResult()
        if self._fail_query:
            result.error.code = 130
            result.error.message = "no context"
            return result.SerializeToString()
        result.answer = "Paris"
        result.usage.output_tokens = 2
        result.usage.ttft_ms = 3
        result.usage.decode_tokens_per_second = 200.0
        result.retrieved_chunks.add(
            chunk_id="c0",
            text=(self.docs[0].text if self.docs else ""),
            score=0.9,
        )
        return result.SerializeToString()

    def rag_search(self, handle, request_bytes):
        request = pb.RAGSearchRequest()
        request.ParseFromString(request_bytes)
        self.last_search = request
        response = pb.RAGSearchResponse()
        response.retrieval_time_ms = 3
        response.chunks.add(
            chunk_id="c0",
            text=(self.docs[0].text if self.docs else ""),
            score=0.9,
        )
        return response.SerializeToString()

    def rag_query_stream(self, handle, query_bytes, on_event):
        query = pb.RAGQueryOptions()
        query.ParseFromString(query_bytes)
        self.last_query = query
        for token in ("Par", "is"):
            event = pb.RAGStreamEvent(kind=pb.RAG_STREAM_EVENT_KIND_TOKEN, token=token)
            if on_event(event.SerializeToString()) is False:
                return
        done = pb.RAGStreamEvent(kind=pb.RAG_STREAM_EVENT_KIND_COMPLETED)
        done.result.answer = "Paris"
        on_event(done.SerializeToString())

    def rag_stats(self, handle):
        return pb.RAGStatistics(
            indexed_documents=len(self.docs),
            indexed_chunks=len(self.docs),
            vector_store_size_bytes=64,
        ).SerializeToString()

    def rag_clear(self, handle):
        self.docs.clear()
        return pb.RAGStatistics().SerializeToString()

    def rag_cancel(self, handle):
        self.cancelled = True

    def rag_session_destroy(self, handle):
        self.destroyed = True


def _resolved(model_id: str) -> ResolvedModel:
    suffix = "onnx" if model_id == "minilm" else "gguf"
    kind = "embedder" if model_id == "minilm" else "llm"
    return ResolvedModel(id=model_id, type=kind, dir="/tmp", primary=f"/tmp/{model_id}.{suffix}")


@pytest.fixture()
def rag_core(monkeypatch, tmp_path):
    """An initialized SDK whose core speaks the RAG ABI, with resolution stubbed out."""
    core = RagCore()
    monkeypatch.setattr(_native, "get_core", lambda: core)
    monkeypatch.setattr(runtime, "resolve", lambda model_id, on_progress=None: _resolved(model_id))
    monkeypatch.setenv("RUNANYWHERE_HOME", str(tmp_path / "home"))
    runtime._core = None
    runtime._resident.clear()
    ra.initialize()
    try:
        yield core
    finally:
        ra.reset()


def _open(core: RagCore, llm: str | None = "qwen", config: RagConfig | None = None) -> RagSession:
    return ra.rag.open(ModelRef("minilm"), ModelRef(llm) if llm else None, config)


# --------------------------------------------------------------------------- open
def test_open_registers_both_models_and_marshals_config(rag_core) -> None:
    _open(rag_core, config=RagConfig(top_k=3, chunk_size=256, chunk_overlap=16))
    registered = {args[0]: args for name, args in rag_core.calls if name == "register_model"}
    assert registered["minilm"][1:] == (
        "/tmp/minilm.onnx",
        int(InferenceFramework.ONNX),
        int(ModelCategory.EMBEDDING),
    )
    assert registered["qwen"][1:] == (
        "/tmp/qwen.gguf",
        int(InferenceFramework.LLAMACPP),
        int(ModelCategory.LANGUAGE),
    )
    config = rag_core.created_config
    assert config.embedding_model_id == "minilm" and config.llm_model_id == "qwen"
    assert (config.top_k, config.chunk_size, config.chunk_overlap) == (3, 256, 16)


def test_open_retrieval_only_omits_the_answer_model(rag_core) -> None:
    _open(rag_core, llm=None)
    assert rag_core.created_config.llm_model_id == ""


def test_open_requires_the_rag_bindings(rag_core, monkeypatch) -> None:
    class NoRag:
        pass

    monkeypatch.setattr(runtime, "core", lambda: NoRag())
    with pytest.raises(SDKException) as error:
        _open(rag_core)
    assert error.value.code == ErrorCode.SERVICE_NOT_AVAILABLE
    assert "without the RAG backend" in str(error.value)


# --------------------------------------------------------------------------- ingest / query
def test_ingest_one_and_many(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France.", {"src": "unit"}))
    session.ingest([RagDocument("a"), RagDocument("b")])
    assert [doc.text for doc in rag_core.docs] == ["Paris is the capital of France.", "a", "b"]
    assert dict(rag_core.docs[0].metadata) == {"src": "unit"}


def test_query_returns_answer_sources_and_metrics(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    with pytest.deprecated_call():
        result = session.query(
            "Capital of France?",
            LlmOptions(
                max_output_tokens=64, top_k=4, reasoning=ReasoningOptions(mode=ReasoningMode.OFF)
            ),
        )
    assert isinstance(result, RagResult) and result.answer == "Paris"
    assert result.sources and isinstance(result.sources[0], Match)
    assert result.sources[0].score == pytest.approx(0.9)
    assert result.output_tokens == 2 and result.tokens_per_second == pytest.approx(200.0)
    assert result.time_to_first_token_ms == pytest.approx(3.0)
    query = rag_core.last_query
    assert query.query == "Capital of France?"
    assert query.generation.max_output_tokens == 64 and query.generation.top_k == 4
    assert query.generation.reasoning.mode == int(ReasoningMode.OFF)


def test_query_accepts_rag_query_options_with_retrieval_overrides(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    result = session.query(
        "Capital of France?",
        RagQueryOptions(
            retrieval=RagRetrievalOptions(top_k=7, similarity_threshold=0.42),
            generation=LlmOptions(max_output_tokens=64),
        ),
    )
    assert result.answer == "Paris"
    query = rag_core.last_query
    assert query.retrieval.top_k == 7
    assert query.retrieval.score_threshold == pytest.approx(0.42)
    assert query.generation.max_output_tokens == 64


def test_query_threads_bm25_rrf_and_vector_store_into_the_proto(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    session.query(
        "Capital of France?",
        RagQueryOptions(
            retrieval=RagRetrievalOptions(
                bm25_k1=1.5, bm25_b=0.8, rrf_k=30, vector_store=RagVectorStore.USEARCH
            ),
        ),
    )
    retrieval = rag_core.last_query.retrieval
    assert retrieval.bm25_k1 == pytest.approx(1.5)
    assert retrieval.bm25_b == pytest.approx(0.8)
    assert retrieval.rrf_k == 30
    assert retrieval.vector_store == RagVectorStore.USEARCH


@pytest.mark.parametrize(
    ("retrieval", "named"),
    [
        # Fractional / non-finite: int() would have laundered these into 0, 2 or a bare
        # ValueError; the error names the value the caller actually passed.
        (RagRetrievalOptions(rrf_k=-0.5), r"rrf_k.*-0\.5"),  # type: ignore[arg-type]
        (RagRetrievalOptions(rrf_k=2.5), r"rrf_k.*2\.5"),  # type: ignore[arg-type]
        (RagRetrievalOptions(rrf_k=float("nan")), r"rrf_k.*nan"),  # type: ignore[arg-type]
        (RagRetrievalOptions(rrf_k=2**31), r"rrf_k.*int32.*2147483648"),
        (RagRetrievalOptions(rrf_k=10**5000), r"rrf_k.*int32"),
        (RagRetrievalOptions(vector_store=7), r"vector_store"),  # type: ignore[arg-type]
        (RagRetrievalOptions(vector_store=True), r"vector_store"),  # type: ignore[arg-type]
        (RagRetrievalOptions(vector_store=1), r"vector_store"),  # type: ignore[arg-type]
        (RagRetrievalOptions(bm25_k1=True), r"bm25_k1"),  # type: ignore[arg-type]
        (RagRetrievalOptions(bm25_b=1j), r"bm25_b"),  # type: ignore[arg-type]
        (RagRetrievalOptions(bm25_b="0.5"), r"bm25_b"),  # type: ignore[arg-type]
        (RagRetrievalOptions(top_k=2.5), r"top_k"),  # type: ignore[arg-type]
        (RagRetrievalOptions(rrf_k=Fraction(10**5000, 3)), r"rrf_k.*Fraction"),  # type: ignore[arg-type]
        (RagRetrievalOptions(vector_store=10**5000), r"vector_store must be"),  # type: ignore[arg-type]
        (RagRetrievalOptions(bm25_k1=10**400), r"bm25_k1.*too large"),
    ],
)
def test_query_rejects_malformed_retrieval_knobs_before_serializing(
    rag_core, retrieval, named
) -> None:
    session = _open(rag_core)
    with pytest.raises(SDKException, match=named):
        session.query("Capital of France?", RagQueryOptions(retrieval=retrieval))
    assert rag_core.last_query is None


def test_query_accepts_numpy_integer_rrf_k(rag_core) -> None:
    np = pytest.importorskip("numpy")
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    session.query("Capital?", RagQueryOptions(retrieval=RagRetrievalOptions(rrf_k=np.int64(30))))
    assert rag_core.last_query.retrieval.rrf_k == 30


def test_query_accepts_numpy_bm25_scalars(rag_core) -> None:
    np = pytest.importorskip("numpy")
    session = _open(rag_core)
    retrieval = RagRetrievalOptions(bm25_k1=np.float32(1.2), bm25_b=np.float32(0.75))
    session.query("Capital?", RagQueryOptions(retrieval=retrieval))
    assert rag_core.last_query.retrieval.bm25_k1 == pytest.approx(1.2)
    assert rag_core.last_query.retrieval.bm25_b == pytest.approx(0.75)


def test_query_leaves_rrf_k_range_validation_to_commons(rag_core) -> None:
    session = _open(rag_core)
    session.query("Capital?", RagQueryOptions(retrieval=RagRetrievalOptions(rrf_k=-5)))
    assert rag_core.last_query.retrieval.rrf_k == -5


def test_query_forwards_every_rag_generation_knob(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    session.query(
        "Capital of France?",
        RagQueryOptions(
            generation=LlmOptions(
                min_p=0.1,
                frequency_penalty=0.2,
                presence_penalty=0.3,
                repetition_penalty=1.2,
                seed=42,
                stop_sequences=["</s>", "###"],
            )
        ),
    )
    generation = rag_core.last_query.generation
    assert generation.HasField("min_p") and generation.min_p == pytest.approx(0.1)
    assert generation.frequency_penalty == pytest.approx(0.2)
    assert generation.presence_penalty == pytest.approx(0.3)
    assert generation.repeat_penalty == pytest.approx(1.2)
    assert generation.seed == 42
    assert list(generation.stop_sequences) == ["</s>", "###"]


def test_query_leaves_unset_generation_knobs_absent(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    session.query("Capital of France?", RagQueryOptions(generation=LlmOptions()))
    generation = rag_core.last_query.generation
    for name in ("min_p", "frequency_penalty", "presence_penalty", "repeat_penalty", "seed"):
        assert not generation.HasField(name), name
    assert list(generation.stop_sequences) == []


def test_query_stream_accepts_rag_query_options(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    events = list(
        session.query_stream(
            "Capital?", RagQueryOptions(retrieval=RagRetrievalOptions(top_k=3))
        )
    )
    assert events[-1].is_completed
    assert rag_core.last_query.retrieval.top_k == 3


def test_search_returns_only_matches(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("Paris is the capital of France."))
    matches = session.search("capital", top_k=2)
    assert [match.text for match in matches] == ["Paris is the capital of France."]
    assert rag_core.last_search.query == "capital"
    assert rag_core.last_search.retrieval.top_k == 2
    assert rag_core.last_query is None


@pytest.mark.parametrize("top_k", [2.5, True, float("nan"), 2**31])
def test_search_rejects_a_malformed_top_k_before_serializing(rag_core, top_k) -> None:
    session = _open(rag_core)
    with pytest.raises(SDKException, match=r"search\.top_k"):
        session.search("capital", top_k=top_k)
    assert rag_core.last_search is None


def test_search_requires_retrieval_abi(rag_core, monkeypatch) -> None:
    session = _open(rag_core)
    monkeypatch.delattr(RagCore, "rag_search")
    with pytest.raises(SDKException) as error:
        session.search("capital")
    assert error.value.code == ErrorCode.FEATURE_NOT_AVAILABLE
    assert "rac_rag_search_proto" in str(error.value)


def test_query_raises_on_a_pipeline_error(monkeypatch, tmp_path) -> None:
    core = RagCore(fail_query=True)
    monkeypatch.setattr(_native, "get_core", lambda: core)
    monkeypatch.setattr(runtime, "resolve", lambda model_id, on_progress=None: _resolved(model_id))
    monkeypatch.setenv("RUNANYWHERE_HOME", str(tmp_path / "home"))
    runtime._core = None
    ra.initialize()
    try:
        session = _open(core)
        with pytest.raises(SDKException) as error:
            session.query("anything")
        assert error.value.code == ErrorCode.GENERATION_FAILED
        assert "no context" in str(error.value)
    finally:
        ra.reset()


# --------------------------------------------------------------------------- streaming
def test_query_stream_follows_the_event_grammar(rag_core) -> None:
    session = _open(rag_core)
    events = list(session.query_stream("Capital?"))
    # RAGStreamEventKind has no retrieval-progress stage (collapsed to
    # TOKEN/COMPLETED/ERROR) — the stream starts directly with answer tokens.
    assert events[0].kind == RagEventKind.TOKEN
    assert [event.text for event in events if event.is_token] == ["Par", "is"]
    assert events[-1].is_completed and events[-1].result.answer == "Paris"


def test_query_stream_early_break_stops_the_pipeline(rag_core) -> None:
    session = _open(rag_core)
    seen = []
    stream = session.query_stream("Capital?")
    for event in stream:
        if event.is_token:
            seen.append(event.text)
            break
    stream.close()
    assert seen == ["Par"]


def test_aquery_and_aquery_stream(rag_core) -> None:
    import asyncio

    session = _open(rag_core)

    async def run():
        result = await session.aquery("Capital?")
        events = [event async for event in session.aquery_stream("Capital?")]
        return result, events

    result, events = asyncio.run(run())
    assert result.answer == "Paris"
    assert events[-1].is_completed


def test_aopen_aingest_and_asearch(rag_core) -> None:
    import asyncio

    async def run():
        session = await ra.rag.aopen(ModelRef("minilm"), ModelRef("qwen"))
        try:
            await session.aingest(RagDocument("Paris is the capital of France."))
            return await session.asearch("Capital?", top_k=1)
        finally:
            session.close()

    assert all(isinstance(match, Match) for match in asyncio.run(run()))


def test_a_session_whose_caller_went_away_is_closed(rag_core, monkeypatch) -> None:
    import asyncio
    import threading

    create = rag_core.rag_session_create
    is_opening, go_on = threading.Event(), threading.Event()

    def create_later(config_bytes):
        is_opening.set()
        go_on.wait(5)
        return create(config_bytes)

    async def run():
        opening = asyncio.ensure_future(ra.rag.aopen(ModelRef("minilm"), ModelRef("qwen")))
        assert await asyncio.to_thread(is_opening.wait, 5)
        opening.cancel()
        with pytest.raises(asyncio.CancelledError):
            await opening
        go_on.set()

    monkeypatch.setattr(rag_core, "rag_session_create", create_later)
    asyncio.run(run())
    assert rag_core.destroyed is True
    assert not runtime.is_loaded("minilm")


# --------------------------------------------------------------------------- lifecycle
def test_stats_clear_cancel_close(rag_core) -> None:
    session = _open(rag_core)
    session.ingest(RagDocument("x"))
    stats = session.stats()
    assert stats.document_count == 1 and stats.index_size_bytes == 64
    session.clear()
    assert rag_core.docs == []
    session.cancel()
    assert rag_core.cancelled is True
    session.close()
    assert rag_core.destroyed is True
    session.close()  # idempotent


def test_closed_session_rejects_operations(rag_core) -> None:
    session = _open(rag_core)
    session.close()
    with pytest.raises(SDKException) as error:
        session.query("x")
    assert error.value.code == ErrorCode.INVALID_STATE


def test_a_model_of_an_open_session_cannot_be_replaced(rag_core) -> None:
    def register(path: str) -> None:
        ra.models.register(ModelRegistration("qwen", ModelCategory.LANGUAGE, path=path))

    register("/tmp/qwen.gguf")
    first, second = _open(rag_core), _open(rag_core)
    first.close()
    with pytest.raises(SDKException, match="RAG session"):
        register("/tmp/other.gguf")
    with pytest.raises(SDKException, match="RAG session"):
        ra.models.unregister("qwen")
    second.close()
    register("/tmp/other.gguf")
    ra.models.unregister("qwen")


def test_an_open_session_holds_the_name_of_a_repository_too(rag_core, monkeypatch) -> None:
    repo = "owner/repo"
    cached = ResolvedModel(id="hf-owner-repo", type="llm", dir="/tmp", primary="/tmp/a.gguf")
    monkeypatch.setattr(
        runtime, "resolve", lambda id, on_progress=None: cached if id == repo else _resolved(id)
    )
    session = _open(rag_core, llm=repo)
    assert runtime.is_loaded(repo) and runtime.is_loaded(cached.id)
    ra.models.unload(repo)
    assert runtime.is_loaded(repo)  # the session keeps it
    session.close()
    assert not runtime.is_loaded(repo) and not runtime.is_loaded(cached.id)


def test_context_manager_closes_the_session(rag_core) -> None:
    with _open(rag_core) as session:
        session.ingest(RagDocument("x"))
    assert rag_core.destroyed is True


def test_document_from_file(tmp_path) -> None:
    path = tmp_path / "notes.txt"
    path.write_text("on-device", encoding="utf-8")
    document = RagDocument.file(str(path))
    assert document.text == "on-device"
    assert document.metadata == {"source": str(path)}
    assert document.id == "notes.txt"


def test_registry_ints_pin_the_c_abi() -> None:
    assert int(InferenceFramework.ONNX) == 0
    assert int(InferenceFramework.LLAMACPP) == 1
    assert int(ModelCategory.LANGUAGE) == 0
    assert int(ModelCategory.EMBEDDING) == 7

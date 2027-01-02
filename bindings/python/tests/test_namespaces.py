"""The speech, vision, embedding and not-yet-bridged namespaces."""

from __future__ import annotations

import asyncio
import contextlib
import os
import sys
import threading
from concurrent.futures import ThreadPoolExecutor

_PKG_PARENT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _PKG_PARENT not in sys.path:
    sys.path.insert(0, _PKG_PARENT)

import numpy as np  # noqa: E402
import pytest  # noqa: E402

import runanywhere as ra  # noqa: E402
from runanywhere import (  # noqa: E402
    AudioEncoding,
    AudioFormat,
    AudioFormatSpec,
    AudioInput,
    DiarizationOptions,
    EmbedOptions,
    ErrorCode,
    ImageInput,
    ImageOptions,
    LlmOptions,
    ModelCategory,
    ModelRef,
    ModelRegistration,
    PoolingMode,
    SDKException,
    SdkEventKind,
    SegmentationOptions,
    SttOptions,
    TtsOptions,
    VadOptions,
)
from runanywhere.audio import encode_wav  # noqa: E402
from runanywhere.errors import raise_for_rac  # noqa: E402
from runanywhere.results import ResolvedModel  # noqa: E402


@pytest.fixture()
def sherpa_dir(tmp_path) -> str:
    """A local directory path standing in for an unpacked sherpa model."""
    directory = tmp_path / "sherpa-model"
    directory.mkdir()
    return str(directory)


@pytest.fixture()
def sortformer_dir(tmp_path) -> str:
    """A local directory path standing in for an unpacked ONNX diarization model."""
    directory = tmp_path / "sortformer-model"
    directory.mkdir()
    return str(directory)


def _wav(seconds: float = 1.0, rate: int = 16000, amplitude: float = 0.0) -> AudioInput:
    samples = np.full(int(rate * seconds), amplitude, dtype=np.float32)
    return AudioInput.wav(encode_wav(samples, rate))


# --------------------------------------------------------------------------- stt
def test_transcribe_returns_text_and_duration(sdk, sherpa_dir) -> None:
    result = ra.stt.transcribe(_wav(0.5), SttOptions(model=sherpa_dir))
    assert result.text == "hello there"
    # Text-only bridge does not carry STTOutput.duration_ms; do not invent from input length.
    assert result.duration_ms == 0
    assert result.words == []  # the bridge returns text only
    # Input length remains available on AudioInput for request formatting only.
    assert 400 <= _wav(0.5).duration_ms() <= 600


def test_transcribe_accepts_pcm16_and_float32_inputs(sdk, sherpa_dir) -> None:
    pcm = AudioInput.pcm16(b"\x00\x00" * 1600, sample_rate=16000)
    assert ra.stt.transcribe(pcm, SttOptions(model=sherpa_dir)).text == "hello there"
    floats = AudioInput.float32(np.zeros(1600, dtype=np.float32), 16000)
    assert ra.stt.transcribe(floats, SttOptions(model=sherpa_dir)).text == "hello there"


def test_transcribe_resamples_to_16k(sdk, sherpa_dir) -> None:
    ra.stt.transcribe(_wav(1.0, rate=32000), SttOptions(model=sherpa_dir))
    _handle, byte_count = sdk.args_of("transcribe")
    assert byte_count == 16000 * 2  # one second of 16 kHz mono PCM16


def test_atranscribe(sdk, sherpa_dir) -> None:
    result = asyncio.run(ra.stt.atranscribe(_wav(0.2), SttOptions(model=sherpa_dir)))
    assert result.text == "hello there"


def test_stt_state_reports_readiness(sdk, sherpa_dir) -> None:
    assert ra.stt.state().is_ready is False
    ra.stt.transcribe(_wav(0.2), SttOptions(model=sherpa_dir))
    state = ra.stt.state()
    assert state.is_ready is True and state.model_id == sherpa_dir
    assert state.supports_streaming is False


@pytest.mark.parametrize(
    "options",
    [
        SttOptions(language="fr-FR"),
        SttOptions(punctuation=False),
        SttOptions(diarization=True),
        SttOptions(max_speakers=2),
        SttOptions(translate_to_english=True),
    ],
)
def test_unsupported_stt_options_raise(sdk, options) -> None:
    with pytest.raises(SDKException) as error:
        ra.stt.transcribe(_wav(0.1), options)
    assert error.value.code == ErrorCode.NOT_IMPLEMENTED
    assert "rac_stt" in str(error.value)


def test_transcribe_stream_is_reported_as_a_gap(sdk) -> None:
    with pytest.raises(SDKException) as error:
        ra.stt.transcribe_stream([_wav(0.1)])
    assert "rac_stt_component_transcribe_stream_proto" in str(error.value)


# --------------------------------------------------------------------------- tts
def test_synthesize_returns_pcm_by_default(sdk, sherpa_dir) -> None:
    audio = ra.tts.synthesize("hello", TtsOptions(model=sherpa_dir))
    assert audio.format == AudioFormat.PCM
    assert audio.sample_rate == 22050
    assert len(audio.data) == 2048 * 2  # 16-bit samples
    assert audio.duration_ms > 0


def test_synthesize_can_return_wav(sdk, sherpa_dir) -> None:
    audio = ra.tts.synthesize("hello", TtsOptions(model=sherpa_dir, format=AudioFormat.WAV))
    assert audio.data[:4] == b"RIFF"
    assert audio.samples().shape[0] == 2048


def test_synthesize_downsamples_when_asked(sdk, sherpa_dir) -> None:
    audio = ra.tts.synthesize("hello", TtsOptions(model=sherpa_dir, sample_rate=16000))
    assert audio.sample_rate == 16000


def test_synthesize_stream_yields_one_final_chunk(sdk, sherpa_dir) -> None:
    chunks = list(ra.tts.synthesize_stream("hello", TtsOptions(model=sherpa_dir)))
    assert len(chunks) == 1
    assert chunks[0].is_final is True and chunks[0].index == 0


def test_asynthesize(sdk, sherpa_dir) -> None:
    audio = asyncio.run(ra.tts.asynthesize("hello", TtsOptions(model=sherpa_dir)))
    assert audio.sample_rate == 22050


@pytest.mark.parametrize("options", [TtsOptions(speed=1.5), TtsOptions(pitch=0.5)])
def test_unsupported_tts_options_raise(sdk, options) -> None:
    with pytest.raises(SDKException) as error:
        ra.tts.synthesize("hi", options)
    assert error.value.code == ErrorCode.NOT_IMPLEMENTED
    assert "rac_tts_options_t" in str(error.value)


def test_speak_and_stop_are_reported_as_gaps(sdk) -> None:
    with pytest.raises(SDKException) as speak_error:
        ra.tts.speak("hi")
    assert "no audio output device" in str(speak_error.value)
    with pytest.raises(SDKException) as stop_error:
        ra.tts.stop()
    assert "rac_tts_component_stop" in str(stop_error.value)


def test_voices_lists_loadable_banks(fake_core) -> None:
    voices = ra.tts.voices()
    assert voices and all(voice.id for voice in voices)


# --------------------------------------------------------------------------- vad
def test_detect_finds_speech_segments(sdk) -> None:
    # 6 frames of 100 ms: silence, then speech, then silence.
    sdk.vad_decisions = [False] * 2 + [True] * 2 + [False] * 2
    options = VadOptions(min_speech_ms=100, min_silence_ms=100, prefix_padding_ms=100)
    result = ra.vad.detect(_wav(0.6), options)
    assert result.is_speech is True
    assert result.probability == 1.0
    assert [(segment.start_ms, segment.end_ms) for segment in result.segments] == [(100, 500)]


def test_detect_measures_the_noise_of_each_recording(sdk) -> None:
    for _ in range(2):
        ra.vad.detect(_wav(0.3))
    calls = [name for name, _args in sdk.calls]
    steps = ("create_vad", "vad_process", "vad_stream_start", "unload_vad")
    # One detector is the check before the audio is read. The next one hears 20 frames for the
    # noise and then the recording from its start.
    check = ["create_vad", "unload_vad"]
    recording = ["create_vad", *["vad_process"] * 20, "vad_stream_start", "unload_vad"]
    assert [name for name in calls if name in steps] == (check + recording) * 2
    assert ra.models.state().loaded == {}


def test_detect_feeds_the_last_part_of_a_frame_too(sdk) -> None:
    ra.vad.detect(_wav(0.25))
    fed = [call[1][1] for call in sdk.calls if call[0] == "vad_stream_feed"]
    assert fed == [3200, 3200, 1600]


def test_detect_reports_silence(sdk) -> None:
    sdk.vad_decisions = [False]
    result = ra.vad.detect(_wav(0.3))
    assert result.is_speech is False and result.segments == []
    assert result.probability == 0.0


def test_activation_threshold_reaches_the_detector(sdk) -> None:
    ra.vad.detect(_wav(0.1), VadOptions(activation_threshold=0.7))
    assert sdk.args_of("create_vad") == (0.7,)


def test_a_model_detector_starts_each_recording_afresh(sdk, sherpa_dir) -> None:
    # The core swaps the threshold for each frame when the detector has another one, and that
    # makes the engine forget what it heard. So it is set before the stream.
    ra.vad.detect(_wav(0.1), VadOptions(model=sherpa_dir, activation_threshold=0.7))
    ra.vad.detect(_wav(0.1), VadOptions(model=sherpa_dir))
    ra.vad.open_stream(
        AudioFormatSpec(AudioEncoding.PCM16, 16000), VadOptions(model=sherpa_dir)
    ).close()
    fresh = ["vad_set_threshold", "vad_reset"]
    steps = ("load_vad_model", *fresh, "vad_stream_start")
    calls = [(name, args) for name, args in sdk.calls if name in steps]
    detect = [*fresh, *fresh, "vad_stream_start"]  # the first time before the audio is read
    stream = [*fresh, "vad_stream_start"]
    assert [name for name, _args in calls] == ["load_vad_model", *detect, *detect, *stream]
    thresholds = [args[1] for name, args in calls if name == "vad_set_threshold"]
    assert thresholds == [0.7, 0.7, 0.5, 0.5, 0.5]
    ra.models.unload(sherpa_dir)
    assert ra.models.state().loaded == {}


@pytest.mark.parametrize("fault", ["the engine refuses", "an extension from before"])
def test_a_model_detector_that_does_not_load_is_freed(fault, sdk, sherpa_dir, monkeypatch) -> None:
    def refuse(*_args: object) -> None:
        raise SDKException.generation_failed("the engine refuses")

    if fault == "the engine refuses":
        monkeypatch.setattr(sdk, "load_vad_model", refuse)
    else:
        monkeypatch.delattr(type(sdk), "vad_get_threshold")
        fault = "rebuild the native extension"
    with pytest.raises(SDKException, match=fault):
        ra.vad.detect(_wav(0.1), VadOptions(model=sherpa_dir))
    assert sdk.count("create_vad") == sdk.count("unload_vad") == 1
    assert sdk.count("load_vad_model") == 0 and ra.models.state().loaded == {}


@pytest.mark.parametrize(
    "fault", [SDKException.generation_failed("the engine refused"), KeyboardInterrupt()]
)
def test_a_recording_that_fails_leaves_no_session(fault, sdk, monkeypatch) -> None:
    def refuse(session_id: int, audio_bytes: bytes) -> None:
        raise fault

    def cancel(session_id: int) -> None:
        cancelled.append(session_id)
        raise SDKException.generation_failed("nothing to cancel")

    cancelled: list = []
    monkeypatch.setattr(sdk, "vad_stream_feed", refuse)
    monkeypatch.setattr(sdk, "vad_stream_cancel", cancel)
    with pytest.raises(type(fault)) as raised:
        ra.vad.detect(_wav(0.1))
    assert raised.value is fault
    assert len(cancelled) == 1 and sdk.count("unload_vad") == sdk.count("create_vad")


def test_prefix_padding_moves_the_segment_start_earlier(sdk) -> None:
    sdk.vad_decisions = [False] * 2 + [True] * 2 + [False] * 2
    plain = ra.vad.detect(
        _wav(0.6), VadOptions(min_speech_ms=32, min_silence_ms=64, prefix_padding_ms=32)
    )
    padded = ra.vad.detect(
        _wav(0.6), VadOptions(min_speech_ms=32, min_silence_ms=64, prefix_padding_ms=64)
    )
    assert padded.segments[0].start_ms < plain.segments[0].start_ms


def test_adetect(sdk) -> None:
    sdk.vad_decisions = [False] * 2 + [True] * 2 + [False] * 2
    result = asyncio.run(ra.vad.adetect(_wav(0.6), VadOptions(min_speech_ms=32, min_silence_ms=64)))
    assert result.is_speech is True and result.segments


def test_detect_stream_emits_boundaries(sdk) -> None:
    sdk.vad_decisions = [False] * 2 + [True] * 2 + [False] * 2
    events = list(
        ra.vad.detect_stream(
            [_wav(0.3), _wav(0.3)], VadOptions(min_speech_ms=32, min_silence_ms=64)
        )
    )
    kinds = [event.kind.name for event in events]
    assert "SPEECH_STARTED" in kinds and "SPEECH_ENDED" in kinds


def test_detect_stream_fails_before_it_reads_the_audio(sdk, tmp_path) -> None:
    read = []
    live = (read.append(chunk) or chunk for chunk in [_wav(0.1)])
    with pytest.raises(SDKException):
        list(ra.vad.detect_stream(live, VadOptions(model=str(tmp_path / "gone.onnx"))))
    ra.reset()
    with pytest.raises(SDKException) as refused:
        list(ra.vad.detect_stream(live))
    assert refused.value.code == ErrorCode.NOT_INITIALIZED
    assert read == []


def test_a_refused_threshold_is_told_before_the_audio_is_read(sdk, sherpa_dir, monkeypatch) -> None:
    def refuse(*args: object) -> None:
        if args[-1] == 2.0:
            raise SDKException.invalid_input("a threshold is from 0 to 1")

    read = []
    live = (read.append(chunk) or chunk for chunk in [_wav(0.1)])
    for native_call, model in (("create_vad", None), ("vad_set_threshold", sherpa_dir)):
        options = VadOptions(model=model, activation_threshold=2.0)
        with monkeypatch.context() as patched, pytest.raises(SDKException, match="from 0 to 1"):
            patched.setattr(sdk, native_call, refuse)
            list(ra.vad.detect_stream(live, options))
    assert read == []


# --------------------------------------------------------------------------- embeddings
def test_embed_returns_vectors_in_input_order(sdk, sherpa_dir) -> None:
    vectors = ra.embeddings.embed(["a", "b"], EmbedOptions(model=sherpa_dir))
    assert [v.index for v in vectors] == [0, 1]
    assert vectors[0].vector.shape == (4,)


def test_embed_rejects_an_empty_batch(sdk, sherpa_dir) -> None:
    with pytest.raises(SDKException) as error:
        ra.embeddings.embed([], EmbedOptions(model=sherpa_dir))
    assert error.value.code == ErrorCode.INVALID_INPUT


def test_aembed(sdk, sherpa_dir) -> None:
    vectors = asyncio.run(ra.embeddings.aembed(["a"], EmbedOptions(model=sherpa_dir)))
    assert len(vectors) == 1


@pytest.mark.parametrize("pooling", [PoolingMode.CLS, PoolingMode.LAST])
def test_unsupported_embed_options_raise(sdk, pooling: PoolingMode) -> None:
    with pytest.raises(SDKException) as error:
        ra.embeddings.embed(["a"], EmbedOptions(pooling=pooling))
    assert error.value.code == ErrorCode.NOT_IMPLEMENTED
    assert "only PoolingMode.MEAN is currently supported" in str(error.value)


def test_embed_normalize_false_returns_unnormalized_vector(sdk, sherpa_dir) -> None:
    # Normalized vector has unit L2 norm (~1.0)
    norm_vectors = ra.embeddings.embed(["a"], EmbedOptions(model=sherpa_dir, normalize=True))
    assert len(norm_vectors) == 1
    norm_mag = float(np.linalg.norm(norm_vectors[0].vector))
    assert abs(norm_mag - 1.0) < 1e-4

    # Raw / unnormalized vector retains raw magnitude (sqrt(14) ~ 3.74 for dimension=4)
    raw_vectors = ra.embeddings.embed(["a"], EmbedOptions(model=sherpa_dir, normalize=False))
    assert len(raw_vectors) == 1
    raw_mag = float(np.linalg.norm(raw_vectors[0].vector))
    assert abs(raw_mag - float(np.sqrt(14))) < 1e-4
    np.testing.assert_array_equal(raw_vectors[0].vector, np.arange(4, dtype=np.float32))

    # Recorded embed_batch calls forward normalize and leave pooling=None when unset
    batch_calls = [args for name, args in sdk.calls if name == "embed_batch"]
    assert len(batch_calls) == 2
    assert batch_calls[0][2] is True and batch_calls[0][3] is None
    assert batch_calls[1][2] is False and batch_calls[1][3] is None


# --------------------------------------------------------------------------- vlm
def test_vlm_generate_passes_the_image_path(sdk, monkeypatch, tmp_path) -> None:
    weights = tmp_path / "vlm.gguf"
    weights.write_bytes(b"gguf")
    mmproj = tmp_path / "mmproj.gguf"
    mmproj.write_bytes(b"gguf")
    image = tmp_path / "cat.png"
    image.write_bytes(b"\x89PNG")

    from runanywhere._runtime import runtime

    monkeypatch.setattr(
        runtime,
        "resolve",
        lambda model_id, on_progress=None: ResolvedModel(
            id=model_id, type="vlm", dir=str(tmp_path), primary=str(weights), mmproj=str(mmproj)
        ),
    )
    result = ra.vlm.generate(
        ImageInput.file(str(image)), "What is this?", LlmOptions(model="fake-vlm")
    )
    assert result.text == "Paris"
    _handle, image_path, prompt = sdk.args_of("generate_vlm")
    assert image_path == str(image) and prompt == "What is this?"


def test_vlm_rejects_structured_output(sdk, tmp_path) -> None:
    from runanywhere import StructuredOutput

    image = tmp_path / "cat.png"
    image.write_bytes(b"\x89PNG")
    options = LlmOptions(model="fake-vlm", structured_output=StructuredOutput(schema={}))
    with pytest.raises(SDKException) as error:
        ra.vlm.generate(ImageInput.file(str(image)), "hi", options)
    assert error.value.code == ErrorCode.NOT_IMPLEMENTED


# --------------------------------------------------------------------------- not-yet-bridged
def test_rerank_reports_the_missing_symbols(sdk) -> None:
    with pytest.raises(SDKException) as error:
        ra.rerank.rerank("q", ["a", "b"], top_n=1)
    assert "rac_rerank_component_rerank_proto" in str(error.value)


# --------------------------------------------------------------------------- images
# native/module.cpp exports load_diffusion_model only when RAC_HAVE_BACKEND_NEURT;
# the fake core simulates a CoreML-enabled build so generate() smokes the real shape.
def test_images_generate_returns_rgba(sdk, tmp_path) -> None:
    model_dir = tmp_path / "sd-model"
    model_dir.mkdir()
    result = ra.images.generate(
        "a cat", ImageOptions(model=str(model_dir), width=32, height=32, seed=7)
    )
    assert len(result.images) == 1
    assert result.images[0].width == 32 and result.images[0].height == 32
    assert len(result.images[0].data) == 32 * 32 * 4
    assert result.seed == 7


def test_images_generate_stream_still_unsupported(sdk) -> None:
    with pytest.raises(SDKException) as error:
        next(ra.images.generate_stream("a cat"))
    assert "generate_stream" in str(error.value)


def test_images_report_unavailable_when_symbols_missing(sdk, monkeypatch, tmp_path) -> None:
    monkeypatch.delattr(type(sdk), "load_diffusion_model")
    model_dir = tmp_path / "sd-model"
    model_dir.mkdir()
    with pytest.raises(SDKException) as error:
        ra.images.generate("a cat", ImageOptions(model=str(model_dir)))
    assert "RAC_HAVE_BACKEND_NEURT" in str(error.value) or "diffusion" in str(error.value).lower()


# --------------------------------------------------------------------------- segmentation
# native/module.cpp binds load_segmentation_model/segment (rac_segmentation_create/
# initialize/segment) — same smoke-vs-stub split as diarization.
def test_segmentation_returns_mask_and_classes(sdk, tmp_path) -> None:
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    pixels = bytes([255, 0, 0]) * (8 * 8)
    result = ra.segmentation.segment(
        ImageInput.raw_rgb(pixels, 8, 8),
        SegmentationOptions(model=str(model_dir)),
    )
    assert result.width == 8 and result.height == 8
    assert len(result.class_mask) == 8 * 8 * 2  # uint16 LE
    assert [c.label for c in result.classes] == ["bg", "fg"]
    assert result.confidence_mask is None


def test_segmentation_preserves_positional_model(sdk, tmp_path) -> None:
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    options = SegmentationOptions(False, str(model_dir))
    assert options.model == str(model_dir)
    assert options.include_confidence is False

    result = ra.segmentation.segment(ImageInput.raw_rgb(bytes(2 * 3 * 3), 2, 3), options)
    assert result.width == 2 and result.height == 3
    assert sdk.args_of("segment")[4] == 2 * 3  # commons refuses a stride of 0
    assert sdk.args_of("load_segmentation_model")[0] == str(model_dir)
    assert result.confidence_mask is None


def test_segmentation_forwards_confidence_and_preserves_bytes(sdk, tmp_path) -> None:
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    result = ra.segmentation.segment(
        ImageInput.raw_rgb(bytes(2 * 3 * 3), 2, 3),
        SegmentationOptions(False, str(model_dir), include_confidence=True),
    )
    assert sdk.args_of("segment")[-1] is True
    assert result.confidence_mask == bytes([192]) * 6


def test_segmentation_propagates_binding_exception(sdk, monkeypatch, tmp_path) -> None:
    """An SDKException raised by the native binding must reach the caller unchanged."""

    def segment(*args, **kwargs):
        raise_for_rac(-331, "segment")

    monkeypatch.setattr(sdk, "segment", segment)
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    with pytest.raises(SDKException) as error:
        ra.segmentation.segment(
            ImageInput.raw_rgb(bytes(2 * 3 * 3), 2, 3),
            SegmentationOptions(model=str(model_dir), include_confidence=True),
        )
    assert error.value.c_abi_code == -331
    assert int(error.value.code) == 331
    assert "segment" in str(error.value)


@pytest.mark.parametrize("include_confidence", [False, True])
def test_segmentation_with_legacy_extension(
    sdk, monkeypatch, tmp_path, include_confidence
) -> None:
    original_segment = sdk.segment
    calls = []

    def segment(
        handle,
        data,
        width,
        height,
        pixel_format=None,
        stride_bytes=None,
        include_diagnostic_rgba=None,
    ):
        calls.append(handle)
        return original_segment(
            handle, data, width, height, pixel_format, stride_bytes, include_diagnostic_rgba
        )

    monkeypatch.setattr(sdk, "segment", segment)
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    image = ImageInput.raw_rgb(bytes(2 * 3 * 3), 2, 3)
    options = SegmentationOptions(model=str(model_dir), include_confidence=include_confidence)
    if include_confidence:
        with pytest.raises(SDKException) as error:
            ra.segmentation.segment(image, options)
        assert error.value.code == ErrorCode.FEATURE_NOT_AVAILABLE
        assert "include_confidence" in str(error.value)
        assert "rebuild the native extension" in str(error.value)
        assert isinstance(error.value.__cause__, TypeError)
        assert calls == []
    else:
        result = ra.segmentation.segment(image, options)
        assert result.confidence_mask is None
        assert len(calls) == 1


@pytest.mark.parametrize("include_confidence", [False, True])
def test_segmentation_with_legacy_pybind_signature(
    sdk, monkeypatch, tmp_path, include_confidence
) -> None:
    native_error = TypeError(
        "segment(): incompatible function arguments. The following argument types are supported:\n"
        "    1. (handle: int, data: object, width: int, height: int, pixel_format: object = None, "
        "stride_bytes: object = None, include_diagnostic_rgba: object = None) -> dict\n\n"
        "Invoked with: 1, b'', 2, 3; kwargs: include_confidence=True"
    )

    def segment(*args, **kwargs):
        raise native_error

    monkeypatch.setattr(sdk, "segment", segment)
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    expected_error = SDKException if include_confidence else TypeError
    with pytest.raises(expected_error) as error:
        ra.segmentation.segment(
            ImageInput.raw_rgb(bytes(2 * 3 * 3), 2, 3),
            SegmentationOptions(model=str(model_dir), include_confidence=include_confidence),
        )
    if include_confidence:
        assert error.value.code == ErrorCode.FEATURE_NOT_AVAILABLE
        assert error.value.__cause__ is native_error
    else:
        assert error.value is native_error


@pytest.mark.parametrize(
    "message",
    [
        "invalid pixel input",
        "decoder() got an unexpected keyword argument 'include_confidence'",
        "segment(): incompatible function arguments. The following argument types are supported:\n"
        "    1. (handle: int, data: object, width: int, height: int, "
        "include_confidence: object = None) -> dict\n\n"
        "Invoked with: 1, b'', 2, 3; kwargs: include_confidence=True",
    ],
)
def test_segmentation_preserves_unrelated_type_errors(sdk, monkeypatch, tmp_path, message) -> None:
    native_error = TypeError(message)

    def segment(*args, **kwargs):
        raise native_error

    monkeypatch.setattr(sdk, "segment", segment)
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    with pytest.raises(TypeError) as error:
        ra.segmentation.segment(
            ImageInput.raw_rgb(bytes(2 * 3 * 3), 2, 3),
            SegmentationOptions(model=str(model_dir), include_confidence=True),
        )
    assert error.value is native_error


def test_segmentation_requires_raw_rgb(sdk, tmp_path) -> None:
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    image = tmp_path / "x.png"
    image.write_bytes(b"\x89PNG")
    with pytest.raises(SDKException) as error:
        ra.segmentation.segment(
            ImageInput.file(str(image)), SegmentationOptions(model=str(model_dir))
        )
    assert "raw RGB" in str(error.value)


def test_segmentation_report_unavailable_when_symbols_missing(
    sdk, monkeypatch, tmp_path
) -> None:
    monkeypatch.delattr(type(sdk), "load_segmentation_model")
    model_dir = tmp_path / "seg-model"
    model_dir.mkdir()
    pixels = bytes([0, 0, 0]) * 4
    with pytest.raises(SDKException) as error:
        ra.segmentation.segment(
            ImageInput.raw_rgb(pixels, 2, 2), SegmentationOptions(model=str(model_dir))
        )
    assert "rebuild the native extension" in str(error.value)


# --------------------------------------------------------------------------- diarization
# native/module.cpp binds load_diarization_model/diarize (rac_diarization_create/
# initialize/diarize) — the fake core simulates a "bound" build, so these smoke the real
# call shapes rather than the capability gap.
def test_diarize_returns_segments_and_speaker_count(sdk, sortformer_dir) -> None:
    result = ra.diarization.diarize(_wav(1.0), DiarizationOptions(model=sortformer_dir))
    assert result.speaker_count == 2
    assert [s.speaker_id for s in result.segments] == ["speaker_0", "speaker_1"]
    assert result.segments[0].start_ms == 0 and result.segments[0].end_ms == 500


def test_diarize_requires_a_model_the_first_time(sdk) -> None:
    with pytest.raises(SDKException):
        ra.diarization.diarize(_wav(0.1))


def test_diarize_passes_options_through(sdk, sortformer_dir) -> None:
    ra.diarization.diarize(
        _wav(0.2),
        DiarizationOptions(
            model=sortformer_dir, threshold=0.7, minimum_duration_ms=250, merge_gap_ms=100
        ),
    )
    _handle, _n, sample_rate_hz, threshold, min_dur, merge_gap = sdk.args_of("diarize")
    assert sample_rate_hz == 16000
    assert threshold == 0.7 and min_dur == 250 and merge_gap == 100


# --------------------------------------------------------------------------- lora
# native/module.cpp binds lora_*_proto (rac_lora_*_proto). Commons owns optional
# scale resolution — unset scale is forwarded without coercing to 1.0.
def test_lora_apply_remove_and_list_round_trip(sdk, gguf) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))  # a resident LLM is required
    assert ra.lora.list().applied == []

    ra.lora.apply("adapter.gguf", scale=0.5)
    state = ra.lora.list()
    assert len(state.applied) == 1
    assert state.applied[0].id == "adapter.gguf" and state.applied[0].scale == 0.5
    _nbytes, recorded, keep_existing = sdk.args_of("lora_apply_proto")
    assert keep_existing is True
    assert recorded == (("adapter", "adapter.gguf", True, 0.5),)

    ra.lora.remove("adapter.gguf")
    assert ra.lora.list().applied == []
    with pytest.raises(SDKException, match="not applied"):
        ra.lora.remove("adapter.gguf")

    ra.lora.apply("adapter.gguf")
    # Unset scale must reach commons without a host-side 1.0 default.
    _nbytes, recorded, _keep = [
        args for name, args in sdk.calls if name == "lora_apply_proto"
    ][-1]
    assert recorded == (("adapter", "adapter.gguf", False, None),)
    ra.lora.remove_all()
    assert ra.lora.list().applied == []


def test_lora_remove_does_not_touch_the_other_adapters(sdk, gguf, tmp_path) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))
    # The files are not there: an adapter that is applied needs its file no longer.
    paths = [str(tmp_path / folder / "style.gguf") for folder in ("a", "b", "c")]
    for path in paths:
        ra.lora.apply(path, scale=0.5)
    ids = [args[0] for name, args in sdk.calls if name == "lora_register_proto"]
    assert ids == ["style", "style-2", "style-3"], "ids are unique, and never have the folder"
    ra.lora.remove(paths[0])
    ra.lora.remove(paths[2])
    assert [(adapter.id, adapter.scale) for adapter in ra.lora.list().applied] == [(paths[1], 0.5)]
    assert sdk.count("lora_apply_proto") == 3, "a removal applied something"
    with pytest.raises(SDKException, match="already loaded"):
        ra.lora.apply(paths[1], scale=0.25)
    ra.lora.remove(paths[1])
    ra.lora.apply(paths[1], scale=0.25)
    assert [adapter.scale for adapter in ra.lora.list().applied] == [0.25]


def test_a_lora_id_is_not_the_file_name_of_another_adapter(sdk, gguf, tmp_path) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))
    paths = [str(tmp_path / name) for name in ("style-2.gguf", "a/style.gguf", "b/style.gguf")]
    for path in paths:
        ra.lora.apply(path)
    ra.lora.remove(paths[2])
    assert [adapter.id for adapter in ra.lora.list().applied] == paths[:2]


def test_lora_adapters_applied_at_the_same_time_get_ids_of_their_own(
    sdk, gguf, tmp_path, monkeypatch
) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))
    both_have_an_id = threading.Barrier(2)
    register = sdk.lora_register_proto

    def slow_register(entry: bytes) -> bytes:
        with contextlib.suppress(threading.BrokenBarrierError):
            both_have_an_id.wait(timeout=0.3)
        return register(entry)

    monkeypatch.setattr(sdk, "lora_register_proto", slow_register)
    paths = [str(tmp_path / folder / "style.gguf") for folder in ("a", "b")]
    threads = [threading.Thread(target=ra.lora.apply, args=(path,)) for path in paths]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    for path in paths:
        ra.lora.remove(path)
    assert ra.lora.list().applied == []


def test_a_late_lora_removal_leaves_the_next_adapter_alone(
    sdk, gguf, tmp_path, monkeypatch
) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))
    old, new = (str(tmp_path / folder / "style.gguf") for folder in ("a", "b"))
    ra.lora.apply(old)
    replaced = threading.Event()

    def replace() -> None:
        with contextlib.suppress(SDKException):
            ra.lora.remove(old)
        ra.lora.apply(new)
        replaced.set()

    remove = sdk.lora_remove_proto
    replacing = threading.Thread(target=replace)

    def late_remove(request: bytes) -> bytes:
        monkeypatch.setattr(sdk, "lora_remove_proto", remove)
        replacing.start()
        replaced.wait(0.3)
        return remove(request)

    monkeypatch.setattr(sdk, "lora_remove_proto", late_remove)
    ra.lora.remove(old)
    replacing.join()
    assert [adapter.id for adapter in ra.lora.list().applied] == [new]


def test_a_model_that_is_loaded_again_has_no_adapters(sdk, gguf) -> None:
    ra.models.load(gguf)
    ra.models.unload(gguf)
    assert sdk.count("lora_remove_proto") == 0
    ra.models.load(gguf)
    ra.lora.apply("adapter.gguf")
    ra.models.unload(gguf)
    ra.models.load(gguf)
    assert ra.lora.list().applied == []


def test_lora_remove_all_reports_a_native_failure(sdk, gguf) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))
    ra.lora.apply("adapter.gguf")
    sdk.lora_clear_error = "the engine refused"
    with pytest.raises(SDKException, match="the engine refused") as refused:
        ra.lora.remove_all()
    assert refused.value.code == ErrorCode.NOT_SUPPORTED
    assert len(ra.lora.list().applied) == 1


def test_lora_list_reports_a_native_failure(sdk, gguf) -> None:
    ra.llm.generate("hi", LlmOptions(model=gguf))
    sdk.lora_list_error = "the core refused"
    with pytest.raises(SDKException, match="the core refused") as refused:
        ra.lora.list()
    assert refused.value.code == ErrorCode.NOT_SUPPORTED


def test_lora_list_is_empty_without_a_resident_llm(sdk) -> None:
    assert ra.lora.list().applied == []


def test_lora_apply_requires_a_resident_llm(sdk) -> None:
    with pytest.raises(SDKException):
        ra.lora.apply("adapter.gguf")


# --------------------------------------------------------------------------- voice
# native/module.cpp binds create_voice_agent / initialize_voice_agent /
# process_voice_turn (file-PCM STT→LLM→TTS — no mic).
def test_voice_session_process_turn(sdk, sherpa_dir, gguf, tmp_path) -> None:
    tts_dir = tmp_path / "tts-model"
    tts_dir.mkdir()
    session = ra.voice.create_session(
        ModelRef(sherpa_dir), ModelRef(gguf), ModelRef(str(tts_dir))
    )
    try:
        result = session.process_turn(_wav(0.2))
        assert result.transcription == "hello there"
        assert result.response == "hi from the agent"
        assert result.speech_detected is True
        assert result.audio.data[:4] == b"RIFF" and result.audio.sample_rate == 22050
        assert sdk.count("process_voice_turn") == 1
    finally:
        session.close()
    assert sdk.count("destroy_voice_agent") == 1


def test_a_voice_session_takes_over_from_the_loaded_models(sdk, sherpa_dir, gguf, tmp_path) -> None:
    ra.stt.transcribe(_wav(0.2), SttOptions(model=sherpa_dir))
    ra.llm.generate("hi", LlmOptions(model=gguf))
    session = ra.voice.create_session(ModelRef(sherpa_dir), ModelRef(gguf), ModelRef(str(tmp_path)))
    session.close()
    assert ra.models.state().loaded == {}
    ra.stt.transcribe(_wav(0.2), SttOptions(model=sherpa_dir))
    assert sdk.count("load_stt_model") == 2


@pytest.mark.parametrize(
    "fault", [None, SDKException.generation_failed("the engine refuses"), KeyboardInterrupt()]
)
def test_the_unloads_of_a_voice_session_are_told_when_it_is_gone(
    fault, sdk, sherpa_dir, gguf, tmp_path, monkeypatch
) -> None:
    from runanywhere._runtime import runtime

    def refuse(*_args: object, **_kwargs: object) -> None:
        raise fault

    def listen(event) -> None:
        if event.kind == SdkEventKind.MODEL_UNLOADED:
            heard.append((event.model_id, sdk.count("destroy_voice_agent")))
            others.submit(ra.models.load, "mine").result(timeout=5)

    if fault is not None:
        monkeypatch.setattr(sdk, "initialize_voice_agent", refuse)
    other = tmp_path / "other.gguf"
    other.write_bytes(b"gguf")
    heard: list = []
    others = ThreadPoolExecutor(1)  # a listener can wait for another thread
    ra.models.register(ModelRegistration("mine", ModelCategory.LANGUAGE, path=gguf))
    ra.models.load("mine")
    off = ra.events.on(listen)
    try:
        session = ra.voice.create_session(
            ModelRef(sherpa_dir), ModelRef(str(other)), ModelRef(sherpa_dir)
        )
        assert fault is None and heard == []
        assert runtime.resident_id(ModelCategory.LANGUAGE) is None
        session.close()
        session.close()
    except (SDKException, KeyboardInterrupt) as error:
        assert error is fault
    finally:
        off()
    others.shutdown()
    assert heard == [("mine", 1)]
    assert runtime.resident_id(ModelCategory.LANGUAGE) == "mine"


def test_a_session_from_before_a_reset_tells_no_unload(sdk, sherpa_dir, gguf) -> None:
    ra.models.load(gguf)
    session = ra.voice.create_session(ModelRef(sherpa_dir), ModelRef(gguf), ModelRef(sherpa_dir))
    ra.reset()
    ra.initialize()
    heard: list = []
    off = ra.events.on(heard.append)
    session.close()
    off()
    assert heard == []


@pytest.mark.parametrize("end", ["close", "reset"])
def test_a_model_of_a_voice_session_cannot_be_replaced(
    end: str, sdk, sherpa_dir, gguf, tmp_path
) -> None:
    def register(path: str) -> None:
        ra.models.register(ModelRegistration("mine", ModelCategory.LANGUAGE, path=path))

    other = tmp_path / "other.gguf"
    other.write_bytes(b"gguf")
    register(gguf)
    session = ra.voice.create_session(ModelRef(sherpa_dir), ModelRef("mine"), ModelRef(sherpa_dir))
    register(gguf)
    with pytest.raises(SDKException, match="close the voice or RAG session"):
        register(str(other))
    with pytest.raises(SDKException, match="close the voice or RAG session"):
        ra.models.unregister("mine")
    if end == "close":
        session.close()
    else:
        ra.reset()
        ra.initialize()
    register(str(other))
    ra.models.unregister("mine")


def test_voice_session_reports_unavailable_when_symbols_missing(sdk, monkeypatch) -> None:
    monkeypatch.delattr(type(sdk), "create_voice_agent")
    with pytest.raises(SDKException) as error:
        ra.voice.create_session(ModelRef("stt"), ModelRef("llm"), ModelRef("tts"))
    assert "rebuild the native extension" in str(error.value)

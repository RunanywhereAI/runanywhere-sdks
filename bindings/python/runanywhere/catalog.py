"""Curated built-in model catalog so callers can load models by id instead of files.

This catalog is local on purpose, and it is the one place in the repo where model
ids and download URLs are written out by hand. Every other SDK fetches its
catalog from the control plane during phase-2 initialization.

The reason is that the Python package has no control-plane dependency: it
initializes offline, `complete_services_initialization` is a local-only
lifecycle seam with no network auth, and the package's whole premise is that
inference needs no network beyond fetching weights. Requiring a backend round
trip just to resolve ``smollm2-360m`` to a URL would put a server in the path of
an otherwise offline SDK.

So this is a decision, not drift. Two things follow from it:

  - These strings are catalog data, not defaults. They do not belong in
    idl/sdk_defaults.proto, and scripts/validation/gates/check_no_hardcoded_defaults.sh
    does not scan for them.
  - Nothing here may be read as a capability signal. Resolve a model id to files
    and then inspect the artifact; never branch on the id to decide what a model
    can do. Vendors ship reasoning and non-reasoning checkpoints under one name
    prefix, so the id predicts nothing.

If the Python SDK ever grows a control-plane client, this should move behind it
and the local table become a fallback.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Literal

ModelType = Literal["llm", "vlm", "embedder", "stt", "tts"]

_HF = "https://huggingface.co"
_K2 = "https://github.com/k2-fsa/sherpa-onnx/releases/download"


@dataclass
class CatalogFile:
    """A single downloadable file. ``name`` is the save-as filename (electron field ``as``)."""

    url: str
    name: str  # electron field 'as' — filename to save as inside the model's dir


@dataclass
class CatalogEntry:
    """One catalog model: its type, files to download, and load metadata."""

    type: ModelType
    files: list[CatalogFile]
    primary: str
    archive: bool = False
    mmproj: str | None = None
    label: str | None = None
    params: str | None = None
    size_mb: int | None = None
    heavy: bool = False


def _llm(
    repo: str,
    file: str,
    label: str,
    params: str,
    size_mb: int,
    heavy: bool = False,
    revision: str = "main",
) -> CatalogEntry:
    return CatalogEntry(
        type="llm",
        files=[CatalogFile(url=f"{_HF}/{repo}/resolve/{revision}/{file}", name="model.gguf")],
        primary="model.gguf",
        label=label,
        params=params,
        size_mb=size_mb,
        heavy=heavy,
    )


def _vlm(
    repo: str,
    file: str,
    mm: str,
    label: str,
    params: str,
    size_mb: int,
    heavy: bool = False,
    revision: str = "main",
) -> CatalogEntry:
    return CatalogEntry(
        type="vlm",
        files=[
            CatalogFile(url=f"{_HF}/{repo}/resolve/{revision}/{file}", name="model.gguf"),
            CatalogFile(url=f"{_HF}/{repo}/resolve/{revision}/{mm}", name="mmproj.gguf"),
        ],
        primary="model.gguf",
        mmproj="mmproj.gguf",
        label=label,
        params=params,
        size_mb=size_mb,
        heavy=heavy,
    )


def _whisper(size: str, label: str, size_mb: int) -> CatalogEntry:
    return CatalogEntry(
        type="stt",
        files=[
            CatalogFile(
                url=f"{_K2}/asr-models/sherpa-onnx-whisper-{size}.tar.bz2",
                name="whisper.tar.bz2",
            )
        ],
        archive=True,
        primary=f"sherpa-onnx-whisper-{size}",
        label=label,
        size_mb=size_mb,
    )


def _piper(voice: str, label: str, size_mb: int) -> CatalogEntry:
    return CatalogEntry(
        type="tts",
        files=[
            CatalogFile(
                url=f"{_K2}/tts-models/vits-piper-en_US-{voice}-medium.tar.bz2",
                name="piper.tar.bz2",
            )
        ],
        archive=True,
        primary=f"vits-piper-en_US-{voice}-medium",
        label=label,
        size_mb=size_mb,
    )


def _hnpu(repo: str, files: list[str], primary: str, type_: ModelType, label: str,
          params: str, size_mb: int) -> CatalogEntry:
    """A Qualcomm Hexagon NPU (QHexRT) bundle from a ``*_HNPU`` HF repo.

    QHexRT ships a directory bundle (compiled context binaries + manifest + tokenizer), not a
    single GGUF. ``files`` are the repo-relative paths to fetch (flattened to their basenames);
    ``primary`` is the file the engine loads (typically the manifest). These entries auto-route
    to the ``qhexrt`` engine when it is registered (a QHexRT-enabled build on a supported NPU
    host); on a non-NPU build they simply have no engine and won't load. See
    ``https://huggingface.co/runanywhere/models`` for the published bundles.
    """
    return CatalogEntry(
        type=type_,
        files=[CatalogFile(url=f"{_HF}/{repo}/resolve/main/{f}", name=f.rsplit("/", 1)[-1])
               for f in files],
        primary=primary,
        label=label,
        params=params,
        size_mb=size_mb,
    )


# QHexRT (Hexagon NPU) bundle catalog.
# TODAY: Android/Snapdragon-only (`RAC_PLATFORM_ANDROID` + private prebuilt). Windows Snapdragon
# ARM64 HNPU is NOT enabled — no Windows QNN/QHexRT archive in-repo. Keep empty until a
# Windows-capable engine + model contract ship. Example shape (commented):
#   "qwen3-0.6b-npu": _hnpu(
#       "runanywhere/qwen3_0_6b_HNPU", files=["v79/manifest.json", "v79/model.bin", ...],
#       primary="manifest.json", type_="llm", label="Qwen3-0.6B (NPU)", params="0.6B", size_mb=900),
QHEXRT_BUNDLES: dict[str, CatalogEntry] = {}


CATALOG: dict[str, CatalogEntry] = {
    # ---- LLMs (GGUF, llama.cpp) ----
    "smollm2-135m": _llm(
        "bartowski/SmolLM2-135M-Instruct-GGUF",
        "SmolLM2-135M-Instruct-Q4_K_M.gguf",
        "SmolLM2 135M",
        "135M",
        92,
    ),
    "smollm2-360m": _llm(
        "bartowski/SmolLM2-360M-Instruct-GGUF",
        "SmolLM2-360M-Instruct-Q4_K_M.gguf",
        "SmolLM2 360M",
        "360M",
        258,
    ),
    "smollm2-1.7b": _llm(
        "bartowski/SmolLM2-1.7B-Instruct-GGUF",
        "SmolLM2-1.7B-Instruct-Q4_K_M.gguf",
        "SmolLM2 1.7B",
        "1.7B",
        1007,
    ),
    "qwen2.5-0.5b": _llm(
        "bartowski/Qwen2.5-0.5B-Instruct-GGUF",
        "Qwen2.5-0.5B-Instruct-Q4_K_M.gguf",
        "Qwen2.5 0.5B",
        "0.5B",
        398,
    ),
    "qwen2.5-1.5b": _llm(
        "bartowski/Qwen2.5-1.5B-Instruct-GGUF",
        "Qwen2.5-1.5B-Instruct-Q4_K_M.gguf",
        "Qwen2.5 1.5B",
        "1.5B",
        940,
    ),
    "qwen2.5-3b": _llm(
        "bartowski/Qwen2.5-3B-Instruct-GGUF",
        "Qwen2.5-3B-Instruct-Q4_K_M.gguf",
        "Qwen2.5 3B",
        "3B",
        1841,
        True,
    ),
    # Qwen3.5 (Apache-2.0): thinks first, and can be told not to
    "qwen3.5-0.8b": _llm(
        "ggml-org/Qwen3.5-0.8B-GGUF",
        "Qwen3.5-0.8B-Q4_0.gguf",
        "Qwen3.5 0.8B",
        "0.8B",
        537,
        revision="1c0b5292de5ccd62235595d1557c0d70d46c3d9d",
    ),
    "qwen3.5-2b": _llm(
        "unsloth/Qwen3.5-2B-GGUF",
        "Qwen3.5-2B-Q4_K_M.gguf",
        "Qwen3.5 2B",
        "2B",
        1222,
        revision="f6d5376be1edb4d416d56da11e5397a961aca8ae",
    ),
    "qwen3.5-4b": _llm(
        "ggml-org/Qwen3.5-4B-GGUF",
        "Qwen3.5-4B-Q4_K_M.gguf",
        "Qwen3.5 4B",
        "4B",
        2892,
        True,
        revision="8d43d974efc48399cb58957ad49c8b26bf5a109c",
    ),
    "qwen3.5-9b": _llm(
        "unsloth/Qwen3.5-9B-GGUF",
        "Qwen3.5-9B-Q4_K_M.gguf",
        "Qwen3.5 9B (needs 7 GB of free memory)",
        "9B",
        5417,
        True,
        revision="3885219b6810b007914f3a7950a8d1b469d598a5",
    ),
    # Newer and larger Qwen models (Apache-2.0), for desktops. Thinking can be turned off here too.
    "qwen3.8-27b": _llm(
        "ggml-org/Qwen3.8-27B-GGUF",
        "Qwen3.8-27B-Q4_K_M.gguf",
        "Qwen3.8 27B (needs 21 GB of free memory)",
        "27B",
        18505,
        True,
        revision="04022f64f79dd60cc01a1916a0021683f6bf5a06",
    ),
    "qwen3.6-35b-a3b": _llm(
        "ggml-org/Qwen3.6-35B-A3B-GGUF",
        "Qwen3.6-35B-A3B-Q4_K_M.gguf",
        "Qwen3.6 35B-A3B (needs 21 GB of free memory)",
        "35B-A3B",
        19591,
        True,
        revision="52f9f9b8052fb9c8b69bba4a95eda0f319ac3d2a",
    ),
    # Ornith 1.5 (ornith-ai, MIT): tuned for coding and tool use, same architecture as Qwen3.5
    "ornith-1.5-9b": _llm(
        "ornith-ai/Ornith-1.5-9B-GGUF",
        "Ornith-1.5-9B-Q4_K_M.gguf",
        "Ornith 1.5 9B (needs 7 GB of free memory)",
        "9B",
        5512,
        True,
        revision="abdd624b12ebf020b767fff532ff44fe552b28c3",
    ),
    # Bonsai 2 (PrismML, Apache-2.0): Qwen3.5 with ternary weights; the 27B is built on Qwen3.8
    "bonsai-2-2b": _llm(
        "prism-ml/Ternary-Bonsai-2-2B-gguf",
        "Ternary-Bonsai-2-2B-Q2_0.gguf",
        "Bonsai 2 2B",
        "2B",
        521,
        revision="a6032a5089ac27e96be3a80c7b42d1ad0bd89887",
    ),
    "bonsai-2-4b": _llm(
        "prism-ml/Ternary-Bonsai-2-4B-gguf",
        "Ternary-Bonsai-2-4B-Q2_0.gguf",
        "Bonsai 2 4B",
        "4B",
        1156,
        revision="50ebba61be85e5be07e8083db468ace0fc1bac43",
    ),
    "bonsai-2-9b": _llm(
        "prism-ml/Ternary-Bonsai-2-9B-gguf",
        "Ternary-Bonsai-2-9B-Q2_0.gguf",
        "Bonsai 2 9B (needs 4 GB of free memory)",
        "9B",
        2438,
        True,
        revision="82265ccc78ddaac4700286a35e9badcc32376dd9",
    ),
    "bonsai-2-27b": _llm(
        "prism-ml/Ternary-Bonsai-2-27B-gguf",
        "Ternary-Bonsai-2-27B-Q2_0.gguf",
        "Bonsai 2 27B (needs 9 GB of free memory)",
        "27B",
        7273,
        True,
        revision="839bd57023c1558945afea70a74fa83c054f35f9",
    ),
    # NVIDIA. Nemotron 3 Nano uses the NVIDIA Nemotron Open Model License: commercial use is
    # allowed; keep the license and notice when redistributing. Bolt is built on Gemma 4.
    "nemotron-3-nano-4b": _llm(
        "nvidia/NVIDIA-Nemotron-3-Nano-4B-GGUF",
        "NVIDIA-Nemotron3-Nano-4B-Q4_K_M.gguf",
        "Nemotron 3 Nano 4B (needs 4 GB of free memory)",
        "4B",
        2706,
        True,
        revision="ba223d14e45525f7fae81db77ea8cabeb2fc6c25",
    ),
    "nemotron-3.5-bolt-e2b": _llm(
        "nvidia/NVIDIA-Nemotron-3.5-Bolt-E2B-2GB",
        "Nemotron-3.5-Bolt-E2B-Q4_K_M.gguf",
        "Nemotron 3.5 Bolt E2B (needs 5 GB of free memory)",
        "E2B",
        3905,
        True,
        revision="2d9e14bfc11f514814d65fd3c1f7126ded6cc524",
    ),
    "nemotron-3.5-lightning-30b-a3b": _llm(
        "ggml-org/NVIDIA-Nemotron-3.5-Lightning-30B-A3B-GGUF",
        "NVIDIA-Nemotron-3.5-Lightning-30B-A3B-Q4_0.gguf",
        "Nemotron 3.5 Lightning 30B-A3B (needs 20 GB of free memory)",
        "30B",
        18023,
        True,
        revision="75d8aba6a80eb9481ae3802f39ed8abb06d6e2e0",
    ),
    "llama-3.2-1b": _llm(
        "bartowski/Llama-3.2-1B-Instruct-GGUF",
        "Llama-3.2-1B-Instruct-Q4_K_M.gguf",
        "Llama 3.2 1B",
        "1B",
        770,
    ),
    "llama-3.2-3b": _llm(
        "bartowski/Llama-3.2-3B-Instruct-GGUF",
        "Llama-3.2-3B-Instruct-Q4_K_M.gguf",
        "Llama 3.2 3B",
        "3B",
        1926,
        True,
    ),
    "gemma-2-2b": _llm(
        "bartowski/gemma-2-2b-it-GGUF",
        "gemma-2-2b-it-Q4_K_M.gguf",
        "Gemma 2 2B",
        "2B",
        1629,
        True,
    ),
    # Gemma 3 and 3n use the Gemma Terms of Use: its use restrictions must be passed on to users.
    "gemma-3n-e2b": _llm(
        "unsloth/gemma-3n-E2B-it-GGUF",
        "gemma-3n-E2B-it-Q4_K_M.gguf",
        "Gemma 3n E2B (needs 4 GB of free memory)",
        "E2B",
        2887,
        True,
        revision="d7bd20d510eff26f3f95260c50f032fee8931a35",
    ),
    "gemma-3n-e4b": _llm(
        "unsloth/gemma-3n-E4B-it-GGUF",
        "gemma-3n-E4B-it-Q4_K_M.gguf",
        "Gemma 3n E4B (needs 6 GB of free memory)",
        "E4B",
        4329,
        True,
        revision="90fa8b0e431faeae50c305828bc260d6f71720e1",
    ),
    "gemma-4-e2b": _llm(
        "unsloth/gemma-4-E2B-it-GGUF",
        "gemma-4-E2B-it-Q4_K_M.gguf",
        "Gemma 4 E2B (needs 4 GB of free memory)",
        "E2B",
        2963,
        True,
        revision="0314792d7f1f7e229411f620751375812bb9faf2",
    ),
    "gemma-4-e4b": _llm(
        "unsloth/gemma-4-E4B-it-GGUF",
        "gemma-4-E4B-it-Q4_K_M.gguf",
        "Gemma 4 E4B (needs 6 GB of free memory)",
        "E4B",
        4747,
        True,
        revision="bfc15c382204943c3a8fff0c750b94ae2364d7a3",
    ),
    "phi-3.5-mini": _llm(
        "bartowski/Phi-3.5-mini-instruct-GGUF",
        "Phi-3.5-mini-instruct-Q4_K_M.gguf",
        "Phi 3.5 mini",
        "3.8B",
        2283,
        True,
    ),
    # Liquid AI, LFM Open License v1.0: commercial use is free only for companies
    # under $10M annual revenue.
    "lfm2.5-350m": _llm(
        "LiquidAI/LFM2.5-350M-GGUF",
        "LFM2.5-350M-Q4_K_M.gguf",
        "LFM2.5 350M",
        "350M",
        219,
        revision="657e078c94084481950a2d555a941481f715536b",
    ),
    "lfm2.5-1.2b": _llm(
        "LiquidAI/LFM2.5-1.2B-Instruct-GGUF",
        "LFM2.5-1.2B-Instruct-Q4_K_M.gguf",
        "LFM2.5 1.2B",
        "1.2B",
        697,
        revision="8ed288026e23958ad9dfa92d53ed773a8eee7125",
    ),
    "lfm2.5-1.2b-thinking": _llm(
        "LiquidAI/LFM2.5-1.2B-Thinking-GGUF",
        "LFM2.5-1.2B-Thinking-Q4_K_M.gguf",
        "LFM2.5 1.2B Thinking",
        "1.2B",
        697,
        revision="b71945805f7d4d87dabd73e26098d44bcad6c35f",
    ),
    "lfm2.5-1.2b-jp": _llm(
        "LiquidAI/LFM2.5-1.2B-JP-202606-GGUF",
        "LFM2.5-1.2B-JP-202606-Q4_K_M.gguf",
        "LFM2.5 1.2B Japanese",
        "1.2B",
        697,
        revision="448ba3f7d408c2f5c32cec8038612f7c1ed9f054",
    ),
    "lfm2.5-8b-a1b": _llm(
        "LiquidAI/LFM2.5-8B-A1B-GGUF",
        "LFM2.5-8B-A1B-Q4_K_M.gguf",
        "LFM2.5 8B-A1B (needs 6 GB of free memory)",
        "8B",
        4917,
        True,
        revision="49c14831707011e64d70b2ebd8462ba08d608434",
    ),
    "lfm3-1.7b": _llm(
        "LiquidAI/LFM3-1.7B-GGUF",
        "LFM3-1.7B-Q4_K_M.gguf",
        "LFM3 1.7B",
        "1.7B",
        1049,
        revision="cd0c74c575b5c416f3011b5b4c298077f26ca8c2",
    ),
    "lfm2.5-2.6b": _llm(
        "LiquidAI/LFM2.5-2.6B-GGUF",
        "LFM2.5-2.6B-Q4_K_M.gguf",
        "LFM2.5 2.6B",
        "2.6B",
        1597,
        True,
        revision="e7caca5d835a3901a8e0d63e94009429bafafdfc",
    ),
    # Text only: llama.cpp v1.2.0 cannot load this release's image projector.
    "muse-glimmer-1.5-30b": _llm(
        "meta-models/Muse-Glimmer-1.5-30B-GGUF",
        "Muse-Glimmer-1.5-30B-INT4-Q4_K.gguf",
        "Muse Glimmer 1.5 30B (needs 17 GB of free memory)",
        "30B",
        14959,
        True,
        revision="916bf4e6737f6e99751310a7d4c569f21da516aa",
    ),
    # ---- VLMs (GGUF + mmproj, llama.cpp mtmd) ----
    "smolvlm-256m": _vlm(
        "ggml-org/SmolVLM-256M-Instruct-GGUF",
        "SmolVLM-256M-Instruct-Q8_0.gguf",
        "mmproj-SmolVLM-256M-Instruct-Q8_0.gguf",
        "SmolVLM 256M",
        "256M",
        300,
    ),
    "smolvlm-500m": _vlm(
        "ggml-org/SmolVLM-500M-Instruct-GGUF",
        "SmolVLM-500M-Instruct-Q8_0.gguf",
        "mmproj-SmolVLM-500M-Instruct-Q8_0.gguf",
        "SmolVLM 500M",
        "500M",
        521,
    ),
    "smolvlm-2.2b": _vlm(
        "ggml-org/SmolVLM-Instruct-GGUF",
        "SmolVLM-Instruct-Q8_0.gguf",
        "mmproj-SmolVLM-Instruct-Q8_0.gguf",
        "SmolVLM 2.2B",
        "2.2B",
        2402,
        True,
    ),
    "nemotron-3.5-bolt-e4b": _vlm(
        "nvidia/NVIDIA-Nemotron-3.5-Bolt-E4B-4GB",
        "Nemotron-3.5-Bolt-E4B-Q4_K_M.gguf",
        "Nemotron-3.5-Bolt-E4B-mmproj-BF16.gguf",
        "Nemotron 3.5 Bolt E4B (needs 9 GB of free memory)",
        "E4B",
        6840,
        True,
        revision="f42033d1f1cbbb6c01610ee05d33644e7a611f49",
    ),
    "smolvlm2-500m": _vlm(
        "ggml-org/SmolVLM2-500M-Video-Instruct-GGUF",
        "SmolVLM2-500M-Video-Instruct-Q8_0.gguf",
        "mmproj-SmolVLM2-500M-Video-Instruct-Q8_0.gguf",
        "SmolVLM2 500M (video)",
        "500M",
        521,
    ),
    # Gemma 3 uses the Gemma Terms of Use: its use restrictions must be passed on to users.
    "gemma-3-4b": _vlm(
        "ggml-org/gemma-3-4b-it-GGUF",
        "gemma-3-4b-it-Q4_K_M.gguf",
        "mmproj-model-f16.gguf",
        "Gemma 3 4B (needs 5 GB of free memory)",
        "4B",
        3186,
        True,
        revision="d0976223747697cb51e056d85c532013931fe52e",
    ),
    "gemma-3-12b": _vlm(
        "ggml-org/gemma-3-12b-it-GGUF",
        "gemma-3-12b-it-Q4_K_M.gguf",
        "mmproj-model-f16.gguf",
        "Gemma 3 12B (needs 11 GB of free memory)",
        "12B",
        7777,
        True,
        revision="ec0cbabd8dbff316f659876a50202295c3c4a314",
    ),
    "gemma-3-27b": _vlm(
        "ggml-org/gemma-3-27b-it-GGUF",
        "gemma-3-27b-it-Q4_K_M.gguf",
        "mmproj-model-f16.gguf",
        "Gemma 3 27B (needs 21 GB of free memory)",
        "27B",
        16598,
        True,
        revision="f94c25afed0072339c5fa3b705a7b4222afe5f62",
    ),
    "gemma-4-12b": _vlm(
        "google/gemma-4-12B-it-qat-q4_0-gguf",
        "gemma-4-12b-it-qat-q4_0.gguf",
        "mmproj-gemma-4-12b-it-qat-q4_0.gguf",
        "Gemma 4 12B (needs 10 GB of free memory)",
        "12B",
        6820,
        True,
        revision="29d097773436b69ff9feafd636ab4cf873786537",
    ),
    "gemma-4-26b-a4b": _vlm(
        "google/gemma-4-26B-A4B-it-qat-q4_0-gguf",
        "gemma-4-26B_q4_0-it.gguf",
        "gemma-4-26B-it-mmproj.gguf",
        "Gemma 4 26B-A4B (needs 18 GB of free memory)",
        "26B",
        14910,
        True,
        revision="d1c082be9cf3c8a514acf63b8761f4b41935842e",
    ),
    "gemma-4-31b": _vlm(
        "google/gemma-4-31B-it-qat-q4_0-gguf",
        "gemma-4-31B_q4_0-it.gguf",
        "gemma-4-31B-it-mmproj.gguf",
        "Gemma 4 31B (needs 24 GB of free memory)",
        "31B",
        17978,
        True,
        revision="59dde24573e7e61570dba08b18a2e1fe246955ed",
    ),
    "qwen2-vl-2b": _vlm(
        "ggml-org/Qwen2-VL-2B-Instruct-GGUF",
        "Qwen2-VL-2B-Instruct-Q8_0.gguf",
        "mmproj-Qwen2-VL-2B-Instruct-Q8_0.gguf",
        "Qwen2-VL 2B",
        "2B",
        2247,
        True,
    ),
    "qwen3-vl-2b": _vlm(
        "Qwen/Qwen3-VL-2B-Instruct-GGUF",
        "Qwen3VL-2B-Instruct-Q4_K_M.gguf",
        "mmproj-Qwen3VL-2B-Instruct-Q8_0.gguf",
        "Qwen3-VL 2B",
        "2B",
        1481,
        revision="52d6c8ffea26cc873ac5ad116f8631268d7eb503",
    ),
    "qwen3-vl-4b": _vlm(
        "Qwen/Qwen3-VL-4B-Instruct-GGUF",
        "Qwen3VL-4B-Instruct-Q4_K_M.gguf",
        "mmproj-Qwen3VL-4B-Instruct-Q8_0.gguf",
        "Qwen3-VL 4B",
        "4B",
        2815,
        True,
        revision="1cd86afb9a95c410a6038ab3b40d8b578c892266",
    ),
    "qwen3.5-0.8b-vl": _vlm(
        "ggml-org/Qwen3.5-0.8B-GGUF",
        "Qwen3.5-0.8B-Q4_0.gguf",
        "mmproj-Qwen3.5-0.8B-BF16.gguf",
        "Qwen3.5 0.8B with images",
        "0.8B",
        735,
        revision="1c0b5292de5ccd62235595d1557c0d70d46c3d9d",
    ),
    "qwen3.8-27b-vl": _vlm(
        "ggml-org/Qwen3.8-27B-GGUF",
        "Qwen3.8-27B-Q4_K_M.gguf",
        "mmproj-Qwen3.8-27B-BF16.gguf",
        "Qwen3.8 27B with images (needs 22 GB of free memory)",
        "27B",
        19393,
        True,
        revision="04022f64f79dd60cc01a1916a0021683f6bf5a06",
    ),
    "qwen3.6-35b-a3b-vl": _vlm(
        "ggml-org/Qwen3.6-35B-A3B-GGUF",
        "Qwen3.6-35B-A3B-Q4_K_M.gguf",
        "mmproj-Qwen3.6-35B-A3B-BF16.gguf",
        "Qwen3.6 35B-A3B with images (needs 22 GB of free memory)",
        "35B-A3B",
        20452,
        True,
        revision="52f9f9b8052fb9c8b69bba4a95eda0f319ac3d2a",
    ),
    "bonsai-2-2b-vl": _vlm(
        "prism-ml/Ternary-Bonsai-2-2B-gguf",
        "Ternary-Bonsai-2-2B-Q2_0.gguf",
        "Ternary-Bonsai-2-2B-mmproj-BF16.gguf",
        "Bonsai 2 2B with images",
        "2B",
        1162,
        revision="a6032a5089ac27e96be3a80c7b42d1ad0bd89887",
    ),
    "bonsai-2-9b-vl": _vlm(
        "prism-ml/Ternary-Bonsai-2-9B-gguf",
        "Ternary-Bonsai-2-9B-Q2_0.gguf",
        "Ternary-Bonsai-2-9B-mmproj-BF16.gguf",
        "Bonsai 2 9B with images (needs 5 GB of free memory)",
        "9B",
        3317,
        True,
        revision="82265ccc78ddaac4700286a35e9badcc32376dd9",
    ),
    "bonsai-2-27b-vl": _vlm(
        "prism-ml/Ternary-Bonsai-2-27B-gguf",
        "Ternary-Bonsai-2-27B-Q2_0.gguf",
        "Ternary-Bonsai-2-27B-mmproj-BF16.gguf",
        "Bonsai 2 27B with images (needs 10 GB of free memory)",
        "27B",
        8161,
        True,
        revision="839bd57023c1558945afea70a74fa83c054f35f9",
    ),
    "qwen3-vl-8b": _vlm(
        "Qwen/Qwen3-VL-8B-Instruct-GGUF",
        "Qwen3VL-8B-Instruct-Q4_K_M.gguf",
        "mmproj-Qwen3VL-8B-Instruct-F16.gguf",
        "Qwen3-VL 8B (needs 8 GB of free memory)",
        "8B",
        5900,
        True,
        revision="f982a07559d4a2f6c8744d840bf6fccab30eea96",
    ),
    "qwen3-vl-30b-a3b": _vlm(
        "Qwen/Qwen3-VL-30B-A3B-Instruct-GGUF",
        "Qwen3VL-30B-A3B-Instruct-Q4_K_M.gguf",
        "mmproj-Qwen3VL-30B-A3B-Instruct-F16.gguf",
        "Qwen3-VL 30B-A3B (needs 22 GB of free memory)",
        "30B",
        18730,
        True,
        revision="f54435e6cc31258f04b0969105c3f6badb197931",
    ),
    "qwen3-vl-32b": _vlm(
        "Qwen/Qwen3-VL-32B-Instruct-GGUF",
        "Qwen3VL-32B-Instruct-Q4_K_M.gguf",
        "mmproj-Qwen3VL-32B-Instruct-F16.gguf",
        "Qwen3-VL 32B (needs 24 GB of free memory)",
        "32B",
        19988,
        True,
        revision="e3e1fe0c76de7ee58ea65db420c643adfe2e457c",
    ),
    # Liquid AI, same license as the LFM2.5 text models above.
    "lfm2.5-vl-450m": _vlm(
        "LiquidAI/LFM2.5-VL-450M-GGUF",
        "LFM2.5-VL-450M-Q4_K_M.gguf",
        "mmproj-LFM2.5-VL-450m-BF16.gguf",
        "LFM2.5-VL 450M",
        "450M",
        400,
        revision="1abed04b6fe71314d8c446a1371c03d7c332266d",
    ),
    "lfm2.5-vl-3b": _vlm(
        "LiquidAI/LFM2.5-VL-3B-GGUF",
        "LFM2.5-VL-3B-Q4_K_M.gguf",
        "mmproj-LFM2.5-VL-3B-BF16.gguf",
        "LFM2.5-VL 3B",
        "3B",
        2413,
        True,
        revision="6f730e9a2c454e8af9adc29db58e638e01e5957f",
    ),
    "lfm3-vl-2b": _vlm(
        "LiquidAI/LFM3-VL-2B-GGUF",
        "LFM3-VL-2B-Q4_K_M.gguf",
        "mmproj-LFM3-VL-2B-BF16.gguf",
        "LFM3-VL 2B",
        "2B",
        1410,
        revision="1add221a5ea6c047fcf1eaaf2d247939d7cf8849",
    ),
    "lfm2.5-vl-1.6b": _vlm(
        "LiquidAI/LFM2.5-VL-1.6B-GGUF",
        "LFM2.5-VL-1.6B-Q4_K_M.gguf",
        "mmproj-LFM2.5-VL-1.6b-BF16.gguf",
        "LFM2.5-VL 1.6B",
        "1.6B",
        1513,
        revision="36fc16bc95133424921bcc3da009e83b2f23ffb5",
    ),
    "muse-glimmer-30b": _vlm(
        "meta-models/Muse-Glimmer-30B-GGUF",
        "Muse-Glimmer-30B-KQuant-17GB-Q4_K_M.gguf",
        "mmproj-Muse-Glimmer-30B-Q4_K_M.gguf",
        "Muse Glimmer 30B (needs 20 GB of free memory)",
        "30B",
        17316,
        True,
        revision="b44f1072cf75e918a1b82a3a17b45c4389b076e7",
    ),
    "inkling-2-mini": _vlm(
        "unsloth/Inkling-2-Mini-GGUF",
        "Inkling-2-Mini-UD-Q4_K_M.gguf",
        "mmproj-F16.gguf",
        "Inkling 2 Mini 26B (needs 20 GB of free memory)",
        "26B",
        16451,
        True,
        revision="8078d149286eec7193795413b9e0643da6d11fa1",
    ),
    # ---- Embeddings (ONNX) ----
    "minilm": CatalogEntry(
        type="embedder",
        files=[
            CatalogFile(
                url=f"{_HF}/sentence-transformers/all-MiniLM-L6-v2/resolve/main/onnx/model.onnx",
                name="model.onnx",
            ),
            CatalogFile(
                url=f"{_HF}/sentence-transformers/all-MiniLM-L6-v2/resolve/main/vocab.txt",
                name="vocab.txt",
            ),
        ],
        primary="model.onnx",
        label="all-MiniLM-L6-v2",
        params="22M",
        size_mb=90,
    ),
    # ---- Speech-to-text (Whisper via sherpa-onnx) ----
    "whisper-tiny": _whisper("tiny.en", "Whisper tiny (en)", 75),
    "whisper-base": _whisper("base.en", "Whisper base (en)", 142),
    "whisper-small": _whisper("small.en", "Whisper small (en)", 466),
    # ---- Text-to-speech (Piper via sherpa-onnx) ----
    "piper-lessac": _piper("lessac", "Piper · Lessac", 64),
    "piper-amy": _piper("amy", "Piper · Amy", 64),
    "piper-ryan": _piper("ryan", "Piper · Ryan", 64),
}

# Fold in QHexRT bundles when populated (Android HNPU today; Windows Snapdragon deferred).
CATALOG.update(QHEXRT_BUNDLES)


def is_catalog_id(id_or_path: str) -> bool:
    """True iff ``id_or_path`` is a known built-in catalog id."""
    return id_or_path in CATALOG

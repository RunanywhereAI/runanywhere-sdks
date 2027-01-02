# RunAnywhere Python SDK

On-device AI for Python — LLM, VLM, STT, TTS, embeddings, and voice pipelines run entirely on the host. Inference needs no network. The SDK uses it to download models and, with an `api_key` or `Environment.DEVELOPMENT`, to sign in and to send usage telemetry (see [Notes](#notes)).

**Current release:** `0.21.2`

## Install

`runanywhere` is not on PyPI yet, so install from the root of a clone of this repo. The build compiles the native runtime (CMake and a C++ toolchain required), and the IDL bindings it imports are generated, not checked in, so generate them first. The codegen script fetches the pinned `protoc` and `protobuf` itself and needs `grpcio-tools`.

```bash
git clone https://github.com/RunanywhereAI/runanywhere-sdks.git
cd runanywhere-sdks
python3 -m pip install "grpcio-tools==1.71.*"
./idl/codegen/generate_all.sh --only python
case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) bash core/scripts/macos/download-sherpa-onnx.sh ;;
  Linux-*)      bash core/scripts/linux/download-sherpa-onnx.sh ;;
  *)            echo "Unsupported platform for Sherpa-ONNX script: $(uname -s)-$(uname -m)" >&2 ;;
esac
python3 -m pip install ./bindings/python   # macOS (Apple Silicon) only; on Linux and Windows, build and repair a wheel (see below)
```

Speech-to-text, text-to-speech and model-based VAD need the Sherpa-ONNX download (on macOS the script builds it from source for Apple Silicon only; Intel Macs are not covered). Without it, the build links against shared libraries that are not bundled and a plain install is likely to fail to load at all, not only lose speech calls.

On Linux, `pip install ./bindings/python` does not bundle the shared ONNX Runtime / Sherpa-ONNX libraries; build a wheel, repair it with `auditwheel repair` (with `core/third_party/sherpa-onnx-linux/lib` on `LD_LIBRARY_PATH`), and install the repaired wheel instead. See [PACKAGING.md](PACKAGING.md) for the wheel repair details.

On Windows, use `python` in place of `python3`, and run the codegen from Git Bash as `PYTHON_BIN=python ./idl/codegen/generate_all.sh --only python` so it uses the interpreter that has `grpcio-tools`. The Sherpa-ONNX script is `core\scripts\windows\download-sherpa-onnx.bat`. Also, `pip install ./bindings/python` skips the step that copies `onnxruntime.dll` and `sherpa-onnx-c-api.dll` into the package. Build a wheel and repair it with `delvewheel` instead, as the `python-windows` job in [`pr-build.yml`](../../.github/workflows/pr-build.yml) does; [PACKAGING.md](PACKAGING.md) has the details.

Python **3.9+** and `numpy >= 1.21` are required.

Optional extras (on Windows and Linux, install extras from the repaired wheel — installing from `./bindings/python[...]` replaces it with an unrepaired build):

```bash
# macOS (Apple Silicon)
python3 -m pip install "./bindings/python[rag]"      # RAG / document Q&A
python3 -m pip install "./bindings/python[server]"   # OpenAI-compatible local server

# Windows (use python) and Linux
python3 -m pip install "<repaired wheel>[rag]"
python3 -m pip install "<repaired wheel>[server]"
```

## Quick start

One `initialize()` call, then a namespace per modality:

```python
import runanywhere as ra
from runanywhere import LlmOptions

ra.initialize()
print(ra.llm.generate("Explain quantum computing in one sentence.",
                      LlmOptions(model="smollm2-360m")).text)
```

`options.model` takes a catalog id (downloaded on first use), a local `.gguf` path, an
`https://` URL, or a HuggingFace repo. Once a model is loaded it stays resident, so later
calls can leave `model` out (`ra.vad` takes its built-in detector then). `ra.reset()` unloads
everything.

`RUNANYWHERE_HOME` changes where models and state are cached (default `~/.runanywhere`).

## Text generation

```python
result = ra.llm.generate("What is the capital of France?", LlmOptions(max_output_tokens=32))
print(result.text, result.output_tokens, result.tokens_per_second)

for event in ra.llm.generate_stream("Describe a sunset."):
    if event.is_token:
        print(event.text, end="", flush=True)
    elif event.is_completed:
        r = event.result
        print(f"\n{r.output_tokens} tokens, {r.tokens_per_second:.1f} tok/s")
```

Multi-turn is a list of messages, not a separate object:

```python
from runanywhere import ChatMessage, Role

ra.llm.generate([
    ChatMessage(Role.SYSTEM, "You are terse."),
    ChatMessage(Role.USER, "Who wrote Hamlet?"),
])
```

Every verb that blocks has an `a`-prefixed async twin (`agenerate`, `agenerate_stream`,
`atranscribe`, `aembed`, `aquery`, …).

### Structured output and tools

```python
schema = {
    "type": "object",
    "properties": {"city": {"type": "string"}, "temp_c": {"type": "integer"}},
    "required": ["city", "temp_c"],
}
result = ra.llm.generate_structured("Weather in Paris, as JSON.", schema)
print(result.value, result.valid)

from runanywhere import ToolDefinition

ra.llm.tools.register(
    ToolDefinition(name="get_weather", parameters=schema, description="Current weather"),
    lambda args: {"temp_c": 21},
)
result = ra.llm.generate("Weather in Berlin?")   # the SDK runs the tool and continues
print(result.tool_calls, result.text)
```

## Vision, speech, and voice

```python
from runanywhere import AudioInput, ImageInput, LlmOptions, SttOptions, TtsOptions

answer = ra.vlm.generate(
    ImageInput.file("photo.jpg"), "Describe this image.", LlmOptions(model="smolvlm-256m")
)
print(answer.text)

transcript = ra.stt.transcribe(AudioInput.file("speech.wav"), SttOptions(model="whisper-base"))
audio = ra.tts.synthesize("Hello from RunAnywhere.", TtsOptions(voice="piper-amy"))
speech = ra.vad.detect(AudioInput.file("speech.wav"))
```

A voice session answers one recording at a time. The package has no microphone or speaker
adapter, so you pass the audio in and play the reply yourself:

```python
from runanywhere import ModelRef

with ra.voice.create_session(
    ModelRef("whisper-base"), ModelRef("qwen2.5-0.5b"), ModelRef("piper-amy")
) as session:
    turn = session.process_turn(AudioInput.file("question.wav"))
    print(turn.transcription, turn.response)
    open("reply.wav", "wb").write(turn.audio.data)
```

`ra.diarization` and `ra.segmentation` take an ONNX model that you register or a local path, and
`ra.lora.apply` takes the path of an adapter for the loaded LLM. `ra.rerank` raises
`SDKException`, and so does `ra.images` in a build without the CoreML backend.
`ra.capabilities()` lists what your build has. Text generation, `ra.vad` and `ra.lora` need the
protobuf runtime, which `runanywhere[rag]` installs. `grpcio-tools` from the install above has it
too.

## Embeddings and RAG

```python
from runanywhere import EmbedOptions, ModelRef, RagDocument

# numpy float32, L2-normalized, returned in input order
vectors = ra.embeddings.embed(["hello world"], EmbedOptions(model="minilm"))

with ra.rag.open(ModelRef("minilm"), ModelRef("qwen2.5-0.5b")) as session:
    session.ingest(RagDocument("Paris is the capital of France."))
    print(session.search("capital of France?"))        # retrieval only
    print(session.query("What is the capital of France?").answer)
```

Install `runanywhere[rag]` for RAG support.

**Python API change:** `PoolingMode.MAX` was renamed to `PoolingMode.LAST`. Value `2`
means last-token pooling in the C API. Leaving `EmbedOptions.pooling` unset requests no
override. llama.cpp keeps its native pooling mode when one is defined. The ONNX embedding
provider uses mean pooling. Python accepts only `PoolingMode.MEAN` as an explicit override,
which llama.cpp rejects for models with fixed CLS or LAST pooling.

## Models

Catalog ids (`smollm2-360m`, `qwen2.5-0.5b`, `smolvlm-256m`, `minilm`, `whisper-base`,
`piper-amy`, …) download on first load. Anything the generation verbs accept as
`options.model` also works here.

```python
from runanywhere import DownloadEventKind, ModelFilter

for event in ra.models.download("smollm2-360m"):
    if event.kind == DownloadEventKind.PROGRESS:
        print(f"{event.percent}%")

ra.models.refresh()                   # reconcile the native registry with local model files
ra.models.list(ModelFilter(downloaded=True))
ra.models.load("smollm2-360m")      # pay the load cost now instead of on first generate
ra.models.state()                   # what is resident + disk used/free
```

`ra.models.register` adds a model of your own, to download or already on disk, which then loads
by its id. A registered `path` is used where it is: `models.unregister` leaves the file there.

```python
from runanywhere import ModelCategory, ModelRegistration

ra.models.register(
    ModelRegistration(id="mine", category=ModelCategory.LANGUAGE, path="/models/mine.gguf")
)
```

`models.refresh()` is best-effort and returns `None`; it is a no-op before initialization.
An older native extension without `rac_model_registry_refresh_proto` raises
`SDKException` with `NOT_IMPLEMENTED`. Install `runanywhere[rag]` to enable its
protobuf-backed native registry bridge. Setting `prune_orphans=True` clears download state
for models whose recorded path no longer exists, or still exists but holds no finished artifact
or fails the completeness check; it never deletes files, and warns if the platform adapter lacks
`file_exists`.

## Local OpenAI-compatible server

```bash
# macOS (Apple Silicon)
python3 -m pip install "./bindings/python[server]"
# Windows (use python) and Linux (use the repaired wheel, see Install)
# python3 -m pip install "<repaired wheel>[server]"
runanywhere serve          # http://127.0.0.1:8000
runanywhere models         # list catalog + download state
```

Point any OpenAI client at `http://localhost:8000/v1`. Supports chat/completions (including vision and tools), embeddings, transcriptions, and speech synthesis — all local.

Production defaults restrict clients to catalog model ids, disable server-side image URL fetching (SSRF), and support optional Bearer auth via `--api-key` or `RUNANYWHERE_API_KEY`.

```python
from openai import OpenAI
client = OpenAI(base_url="http://localhost:8000/v1", api_key="not-needed")
print(client.chat.completions.create(model="qwen2.5-0.5b",
    messages=[{"role": "user", "content": "Hi"}]).choices[0].message.content)
```

## CLI

Installing the package also installs a `runanywhere` command with parity to the C++ `rcli`:

```bash
runanywhere run qwen2.5-0.5b "Capital of France?"
runanywhere chat qwen2.5-0.5b
runanywhere stt -i speech.wav
runanywhere tts -t "hello" -o out.wav
runanywhere list --all
runanywhere serve
```

Use `--json` for machine-readable output. For the standalone binary, see the [RunAnywhere CLI](https://github.com/RunanywhereAI/RCLI).

## Errors

```python
from runanywhere import SDKException

try:
    ra.models.load("missing.gguf")
except SDKException as e:
    print(e.code, e.message, e.recovery_suggestion)
```

Verbs raise a typed `SDKException`; nothing returns a result object with a success flag, and
nothing hides an error message in a text field. An option the native bridge cannot carry
raises rather than being silently ignored.

## Notes

- One generation at a time per resident model; a concurrent `generate` raises immediately.
- One model per category is resident; asking for a different id in the same category swaps it.
- Prompts, responses, audio, and images never leave the host during inference.
- Pass `api_key` + an `https://` `base_url` (production) and `initialize` runs the two-phase control-plane
  handshake — authenticate, then flush telemetry. HTTP uses a stdlib-`urllib` transport (no
  libcurl / third-party client), so the wheel stays dependency-free. Without credentials
  `initialize` does no network work, unless you pass `environment=ra.Environment.DEVELOPMENT`:
  that sends usage telemetry without an account, to `base_url` or the URL built into the wheel.
  A wheel built without `STAGING_BASE_URL` has none and sends nothing. Both need the `rag` extra
  (protobuf).

## Support

- Documentation: [docs.runanywhere.ai](https://docs.runanywhere.ai)
- Discord: [discord.gg/N359FBbDVd](https://discord.gg/N359FBbDVd)
- Email: [founders@runanywhere.ai](mailto:founders@runanywhere.ai)

## Contributing

Local build and test instructions: [docs/DEVELOPMENT.md](./docs/DEVELOPMENT.md).

## License

Copyright (c) 2026 RunAnywhere, Inc. See the repository [LICENSE](../../LICENSE). For commercial licensing, contact [founders@runanywhere.ai](mailto:founders@runanywhere.ai).

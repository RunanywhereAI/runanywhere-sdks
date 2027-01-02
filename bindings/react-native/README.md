# RunAnywhere React Native SDK

On-device AI for React Native — run LLMs, speech-to-text, text-to-speech, and voice pipelines locally. Private, offline-capable, production-ready.

<p align="center">
  <a href="https://docs.runanywhere.ai/react-native/introduction"><img src="https://img.shields.io/badge/Docs-docs.runanywhere.ai-000000?style=flat-square" alt="Documentation" /></a>
  <a href="https://discord.gg/N359FBbDVd"><img src="https://img.shields.io/badge/Discord-Join-5865F2?style=flat-square&logo=discord&logoColor=white" alt="Discord" /></a>
  <a href="../../LICENSE"><img src="https://img.shields.io/badge/License-RunAnywhere-blue?style=flat-square" alt="RunAnywhere License" /></a>
</p>

<p align="center">
  <a href="#"><img src="https://img.shields.io/badge/React%20Native-0.83.1+-61DAFB?style=flat-square&logo=react&logoColor=white" alt="React Native 0.83.1+" /></a>
  <a href="#"><img src="https://img.shields.io/badge/Node.js-22.12+-339933?style=flat-square&logo=nodedotjs&logoColor=white" alt="Node.js 22.12+" /></a>
  <a href="#"><img src="https://img.shields.io/badge/iOS-17.5+-000000?style=flat-square&logo=apple&logoColor=white" alt="iOS 17.5+" /></a>
  <a href="#"><img src="https://img.shields.io/badge/Android-API%2024+-3DDC84?style=flat-square&logo=android&logoColor=white" alt="Android API 24+" /></a>
</p>

---

## Requirements

| Component | Minimum | Recommended |
|-----------|---------|-------------|
| **React Native** | 0.83.1+ | 0.85.3 |
| **Node.js** | 22.12+ | 24 LTS |
| **iOS** | 17.5+ | 17.5+ |
| **Android** | API 24 (7.0+) | API 28+ |
| **Xcode** | 26+ | 26+ |
| **RAM** | 3 GB | 6 GB+ for larger models |

Apple Silicon devices and Android phones with 6 GB+ RAM are recommended for 3B+ models.

---

## Installation

Install the core package plus the backends you need. Pin to **0.20.27**:

```bash
npm install @runanywhere/core@0.20.27 @runanywhere/llamacpp@0.20.27 @runanywhere/proto-ts@0.20.27
```

| Package | Purpose |
|---------|---------|
| `@runanywhere/core` | Core SDK — required |
| `@runanywhere/proto-ts` | Shared types and enums, such as `InferenceFramework` |
| `@runanywhere/llamacpp` | LLM / VLM (GGUF via llama.cpp) |
| `@runanywhere/onnx` | STT, TTS, VAD (Whisper, Piper, Silero) |
| `@runanywhere/mlx` | Apple MLX on physical iOS devices |
| `@runanywhere/qhexrt` | Optional Qualcomm Hexagon NPU acceleration (Snapdragon Android) |

**iOS:** run `cd ios && pod install && cd ..` after installing packages.

**Android:** no extra setup — native libraries are bundled and downloaded during the Gradle build.

---

## Quick Start

```typescript
import { RunAnywhere, SDKEnvironment } from '@runanywhere/core';
import { LlamaCPP } from '@runanywhere/llamacpp';
import { InferenceFramework } from '@runanywhere/proto-ts/model_types';

await RunAnywhere.initialize({
  environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
});

await LlamaCPP.register();

await RunAnywhere.models.register({
  id: 'smollm2-360m-q8_0',
  name: 'SmolLM2 360M Q8_0',
  url: 'https://huggingface.co/prithivMLmods/SmolLM2-360M-GGUF/resolve/main/SmolLM2-360M.Q8_0.gguf',
  framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
  memoryRequirementBytes: 386_404_416,
});

// Hermes does not support `for await...of` here, so read the events with next().
const download = RunAnywhere.models.download('smollm2-360m-q8_0')[Symbol.asyncIterator]();
let step = await download.next();
while (!step.done) {
  if (step.value.type === 'failed') throw step.value.error;
  step = await download.next();
}
await RunAnywhere.models.load('smollm2-360m-q8_0');

const result = await RunAnywhere.llm.generate('What is the capital of France?');
console.log(result.text);
```

For streaming tokens, voice (STT/TTS), vision, RAG, and tool calling, see the [documentation](https://docs.runanywhere.ai/react-native/introduction).

### Production initialization

```typescript
await RunAnywhere.initialize({
  apiKey: '<YOUR_API_KEY>',
  baseUrl: '<YOUR_BACKEND_URL>',
  environment: SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
});
```

| Environment | Description |
|-------------|-------------|
| `SDK_ENVIRONMENT_DEVELOPMENT` | Keyless OSS mode, verbose logging |
| `SDK_ENVIRONMENT_PRODUCTION` | Authenticated control plane, telemetry |

---

## Capabilities

The SDK exposes one `RunAnywhere` object with a namespace per capability. Register backend modules (`LlamaCPP`, `ONNX`, `MLX`) before downloading or loading models.

| Capability | Key APIs | Backend package |
|------------|----------|-----------------|
| **LLM** | `llm.generate`, `llm.generateStream` | `@runanywhere/llamacpp`, `@runanywhere/mlx` |
| **VLM** | `vlm.generate`, `vlm.generateStream` | `@runanywhere/llamacpp`, `@runanywhere/mlx` |
| **STT** | `stt.transcribe`, `stt.transcribeStream` | `@runanywhere/onnx` |
| **TTS** | `tts.synthesize`, `tts.synthesizeStream` | `@runanywhere/onnx` |
| **VAD** | `vad.detect`, `vad.detectStream` | `@runanywhere/onnx` |
| **Voice agent** | `voice.createSession` | Core + ONNX + LLM backend |
| **Models** | `models.register`, `models.download`, `models.load`, `models.list` | `@runanywhere/core` |
| **RAG / tools** | `rag.open`, `llm.tools.register` | `@runanywhere/core` |

### Supported model formats

| Format | Use case | Backend |
|--------|----------|---------|
| **GGUF** | LLM, some VLM | LlamaCPP |
| **ONNX / Sherpa archives** | STT, TTS, VAD | ONNX |
| **MLX bundles** | LLM, VLM, speech on Apple silicon | MLX |
| **QHexRT bundles** | NPU-accelerated models on Snapdragon | QHexRT |

`models.download` and `models.load` only accept registered models. Register a model with `models.register` first, as in the Quick Start.

---

## Error Handling

Errors throw `SDKException` with a proto `ErrorCode`:

```typescript
import { SDKException, ErrorCode, isSDKException } from '@runanywhere/core';

try {
  await RunAnywhere.llm.generate('Hello!');
} catch (error) {
  if (isSDKException(error)) {
    console.error(error.code, error.message);
  }
}
```

---

## Documentation & Examples

| Resource | Link |
|----------|------|
| **Docs site** | [docs.runanywhere.ai/react-native/introduction](https://docs.runanywhere.ai/react-native/introduction) |
| **API reference** | [Docs/Documentation.md](Docs/Documentation.md) |
| **Example app** | [bindings/react-native/example/](../../bindings/react-native/example/) |
| **Contributing / building from source** | [Docs/DEVELOPMENT.md](Docs/DEVELOPMENT.md) |

---

## FAQ

**Do I need an internet connection?**  
Only to download models and to send usage telemetry. Inference runs entirely on-device and works offline.

**Is user data sent to the cloud?**  
Prompts, responses, audio and images are not: all inference is local. The SDK sends usage telemetry (model names, timings, token counts, error messages and device details). Without an API key it is sent without an account.

**Can I use custom models?**  
Yes — register any compatible GGUF, ONNX/Sherpa, or MLX bundle via `RunAnywhere.models.register()`.

---

## Support

- **Documentation:** [docs.runanywhere.ai](https://docs.runanywhere.ai)
- **Discord:** [discord.gg/N359FBbDVd](https://discord.gg/N359FBbDVd)
- **GitHub Issues:** [github.com/RunanywhereAI/runanywhere-sdks/issues](https://github.com/RunanywhereAI/runanywhere-sdks/issues)
- **Email:** [founders@runanywhere.ai](mailto:founders@runanywhere.ai)

---

## License

RunAnywhere License. See [LICENSE](../../LICENSE) for details.

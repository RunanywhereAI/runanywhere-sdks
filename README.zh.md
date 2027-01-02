<p align="center">
  <img src="docs/logo.svg" alt="RunAnywhere Logo" width="130"/>
</p>

<h1 align="center">RunAnywhere</h1>

<p align="center">
  <strong>一套 SDK，全端运行（One SDK. Every device.）。</strong><br/>
  在手机、浏览器、桌面端与服务器端本地运行大语言模型（LLM）、视觉理解、语音识别与合成、语音智能体、RAG、向量嵌入及图像生成。<br/>
  默认隐私安全 · 生而离线运行 · 充分释放各类端侧芯片算力。
</p>

<p align="center">
  <a href="https://apps.apple.com/us/app/runanywhere/id6756506307"><img src="https://img.shields.io/badge/App_Store-Download-0D96F6?style=for-the-badge&logo=apple&logoColor=white" alt="Download on App Store" /></a>&nbsp;&nbsp;<a href="https://play.google.com/store/apps/details?id=com.runanywhere.runanywhereai"><img src="https://img.shields.io/badge/Google_Play-Download-34A853?style=for-the-badge&logo=google-play&logoColor=white" alt="Get it on Google Play" /></a>
</p>

<p align="center">
  <a href="https://github.com/RunanywhereAI/runanywhere-sdks/stargazers"><img src="https://img.shields.io/github/stars/RunanywhereAI/runanywhere-sdks?style=flat-square" alt="GitHub Stars" /></a> <a href="LICENSE"><img src="https://img.shields.io/badge/License-RunAnywhere-blue?style=flat-square" alt="RunAnywhere License" /></a> <a href="https://docs.runanywhere.ai"><img src="https://img.shields.io/badge/Docs-docs.runanywhere.ai-000000?style=flat-square" alt="Documentation" /></a> <a href="https://huggingface.co/runanywhere/models"><img src="https://img.shields.io/badge/Models-Hugging%20Face-FFD21E?style=flat-square" alt="Hugging Face Models" /></a> <a href="https://discord.gg/N359FBbDVd"><img src="https://img.shields.io/badge/Discord-Join-5865F2?style=flat-square&logo=discord&logoColor=white" alt="Discord" /></a>
</p>

<p align="center">
  <a href="README.md">English</a> · <b>简体中文</b>
</p>

<br/>

<p align="center">
  <img src="docs/img/architecture.png" alt="RunAnywhere 架构图：基于统一 C++ 核心之上的八大语言 SDK，通过能力注册中心调度至 QHexRT、MLX、llama.cpp、sherpa + ONNX、Core ML 或云端引擎，底层运行于 Hexagon NPU、Apple Neural Engine、Metal、CUDA、WebGPU 或 CPU；RunAnywhere Console 负责模型下发与遥测收集。" width="100%"/>
</p>

<p align="center">
  <sub>八大平台 SDK，共筑于同一套 C++ 核心之上。能力注册中心将每一次调用精准路由至端侧最优推理引擎，并由 Console 在云端统一管理设备集群。</sub>
</p>

---

## 核心构建能力

以下所有能力均可通过八大 SDK 统一的语义化 API 完全在端侧运行。
可通过调用 `RunAnywhere.capabilities()`（v4）探测当前安装包与设备实际可执行的能力——仅在枚举中存在并不代表对应推理引擎已安装。

- **LLM 对话生成**：支持 Llama、Qwen、Gemma、Phi、LFM、SmolLM、DeepSeek 等主流模型，提供 Token 流式输出、多轮对话历史与 LoRA 适配器支持
- **结构化输出（Structured Output）**：支持基于 Schema 校验的 JSON 输出；在引擎支持时启用约束解码（Constrained Decoding，`generateStructured` + 强制模式）
- **工具调用（Tool Calling）**：支持具备稳定调用 ID 的本地函数工具及智能体循环（当引擎/能力报告支持时可并发调用）
- **视觉理解（VLM）**：支持图像理解、实时摄像头画面描述与图片问答
- **计算机操作解析器（CUA）**：将 Fara1.5 风格的操作指令字符串解析为按视口缩放的坐标——并非完整的自主智能体框架
- **语音转文字（STT）**：基于 Whisper 与 Moonshine 的语音识别，支持批量处理与实时帧流输入
- **文字转语音（TTS）**：集成 Piper、Kokoro、Kitten、MeloTTS 与 Magpie 神经网络语音合成
- **语音智能体（Voice Agents）**：在单条流水线中串联 VAD、STT、LLM 与 TTS，配合受 `SpeechHandle` 作用域管控的音频播放（暂未实现唤醒词检测）
- **向量嵌入（Embeddings）**：输出 L2 归一化特征向量用于语义检索与召回
- **本地 RAG（检索增强生成）**：支持本地文档摄取与流式检索增强问答
- **图像生成**：支持基于 Core ML 的 Stable Diffusion 推理，以及 Hexagon NPU 上的局部重绘（Inpainting，受平台/后端能力限制）

业务代码极少需要手动挑选硬件设备。各引擎会自动注册其支持的任务类型，由契合当前设备的最高优先级引擎接管计算：骁龙 Hexagon NPU 上优先使用 **QHexRT**，Apple Silicon 上优先使用 **MLX**，全平台通用 **llama.cpp**（Apple 平台走 Metal、NVIDIA 平台可选 CUDA 源码构建、浏览器端走 WebGPU），语音与向量嵌入采用 **sherpa + ONNX**，图像扩散模型则调度至 **Core ML**。LiteRT 与 ExecuTorch 目前仅为预留框架枚举值，尚未作为运行时集成。

---

## 实景演示

<div align="center">
<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/gifs/text-generation.gif" alt="Text Generation" width="240"/><br/><br/>
      <strong>文本生成</strong><br/>
      <sub>100% 端侧本地 LLM 推理</sub>
    </td>
    <td width="40"></td>
    <td align="center" width="50%">
      <img src="docs/gifs/voice-ai.gif" alt="Voice AI" width="240"/><br/><br/>
      <strong>语音 AI 交互</strong><br/>
      <sub>完全离线的 STT → LLM → TTS 全链路流水线</sub>
    </td>
  </tr>
  <tr><td colspan="3" height="30"></td></tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/gifs/image-generation.gif" alt="Image Generation" width="240"/><br/><br/>
      <strong>图像生成</strong><br/>
      <sub>端侧本地扩散大模型</sub>
    </td>
    <td width="40"></td>
    <td align="center" width="50%">
      <img src="docs/gifs/visual-language-model.gif" alt="Visual Language Model" width="240"/><br/><br/>
      <strong>视觉语言模型（VLM）</strong><br/>
      <sub>端侧本地视觉与语言联合理解</sub>
    </td>
  </tr>
</table>
</div>

---

## 快速开始

最快捷的本地体验方式：克隆仓库、编译安装、加载模型并生成输出：

```bash
git clone https://github.com/RunanywhereAI/runanywhere-sdks.git
cd runanywhere-sdks
# 请参照 bindings/python/README.md 中的 Install 章节完成安装（含代码生成、Sherpa-ONNX 与 wheel 修复）
```

`runanywhere` 目前尚未发布至 PyPI，请参照 [Python SDK README](bindings/python/README.md#install) 从源码构建安装（需 CMake、C++ 工具链、生成 IDL 绑定、Sherpa-ONNX，并在 Windows/Linux 上执行 wheel 修复）。

```python
import runanywhere as ra
from runanywhere import LlmOptions

ra.initialize()
# 首次运行时自动下载模型
print(ra.llm.generate("Explain on-device AI in one sentence.",
                      LlmOptions(model="qwen2.5-0.5b")).text)
```

更喜欢终端命令行？可从 [RunanywhereAI/wally](https://github.com/RunanywhereAI/wally) 安装 CLI 工具——它直接基于本仓库发布的 C++ 桌面端核心套件构建：

```bash
curl -fsSL https://raw.githubusercontent.com/RunanywhereAI/wally/main/install.sh | sh
wally run qwen3 "Explain on-device AI in one sentence."
```

面向移动端、Web 或桌面端应用开发？下方所有平台均提供一致的 API 体验：

<details>
<summary><b>Swift</b> (iOS / macOS)</summary>

<br/>

```swift
import RunAnywhere
import LlamaCPPRuntime

// 1. 初始化
LlamaCPP.register()
try RunAnywhere.initialize()

// 2. 加载模型
var load = RAModelLoadRequest()
load.modelID = "smollm2-360m"
load.category = .language
load.framework = .llamaCpp
_ = await RunAnywhere.loadModel(load)

// 3. 推理生成
var req = RALLMGenerateRequest()
req.prompt = "What is the capital of France?"
let result = try await RunAnywhere.generate(req)
print(result.text) // "Paris is the capital of France."
```

添加 MLX 后端（`import RunAnywhereMLX; MLX.register()`）即可在 Apple Silicon 上启用 Apple 原生 LLM、VLM、STT、TTS 与向量嵌入支持。

通过 Swift Package Manager 安装：

```
https://github.com/RunanywhereAI/runanywhere-swift.git
```

[官方文档](https://docs.runanywhere.ai/swift/introduction) · [源码目录](bindings/swift/)

</details>

<details>
<summary><b>Kotlin</b> (Android)</summary>

<br/>

```kotlin
import ai.runanywhere.proto.v1.ModelCategory
import ai.runanywhere.proto.v1.SDKEnvironment
import com.runanywhere.sdk.llm.llamacpp.LlamaCPP
import com.runanywhere.sdk.public.RunAnywhere
import com.runanywhere.sdk.public.extensions.*
import com.runanywhere.sdk.public.types.RAModelInfo
import com.runanywhere.sdk.public.types.RAModelLoadRequest

// 1. 初始化（在协程作用域内）
LlamaCPP.register()
RunAnywhere.initialize(
    context = this,
    environment = SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
)

// 2. 下载并加载模型
val modelId = "smollm2-360m-instruct-q8_0"
RunAnywhere.downloadModelStream(RAModelInfo(id = modelId)).collect { /* progress */ }
RunAnywhere.loadModel(
    RAModelLoadRequest(model_id = modelId, category = ModelCategory.MODEL_CATEGORY_LANGUAGE),
)

// 3. 推理生成
val result = RunAnywhere.generate("What is the capital of France?")
println(result.text) // "Paris is the capital of France."
```

通过 Gradle (Maven Central) 安装：

```kotlin
dependencies {
    implementation("io.github.sanchitmonga22:runanywhere-sdk:0.20.27")
    implementation("io.github.sanchitmonga22:runanywhere-llamacpp:0.20.27")
    // 可选：STT / TTS / VAD
    // implementation("io.github.sanchitmonga22:runanywhere-onnx:0.20.27")
}
```

[官方文档](https://docs.runanywhere.ai/kotlin/introduction) · [源码目录](bindings/kotlin/)

</details>

<details>
<summary><b>Flutter</b></summary>

<br/>

```dart
import 'package:runanywhere/runanywhere.dart';
import 'package:runanywhere_llamacpp/runanywhere_llamacpp.dart';

// 1. 初始化
LlamaCpp.register();
await RunAnywhere.initialize();

// 2. 下载并加载模型
await RunAnywhere.downloadModel('smollm2-360m');
await RunAnywhere.llm.load('smollm2-360m');

// 3. 推理生成
final response = await RunAnywhere.llm.chat('What is the capital of France?');
print(response); // "Paris is the capital of France."
```

通过 pub.dev 安装：

```yaml
dependencies:
  runanywhere: ^0.20.27
  runanywhere_llamacpp: ^0.20.27  # LLM/VLM 文本生成
  # runanywhere_onnx: ^0.20.27    # STT、TTS、VAD、语音智能体
  # runanywhere_mlx: ^0.20.27     # Apple 原生 LLM/VLM/STT/TTS/向量嵌入
  # 高通骁龙 Hexagon NPU：`runanywhere_qhexrt` 单独发布在更早的版本分支上；
  # 公开 pub.dev 版本与不在本仓库中的原生产物详情请参阅 bindings/flutter/packages/runanywhere_qhexrt/。
  # 当前代码树中的副本为 bindings/flutter 工作区成员，并直接针对本检出版本的核心库构建。
```

[官方文档](https://docs.runanywhere.ai/flutter/introduction) · [源码目录](bindings/flutter/)

</details>

<details>
<summary><b>React Native</b></summary>

<br/>

```typescript
import { RunAnywhere, SDKEnvironment } from '@runanywhere/core';
import { LlamaCPP } from '@runanywhere/llamacpp';

// 1. 初始化
await RunAnywhere.initialize({ environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT });
LlamaCPP.register();

// 2. 下载并加载模型
await RunAnywhere.downloadModel('smollm2-360m');
await RunAnywhere.loadModel('smollm2-360m');

// 3. 推理生成
const result = await RunAnywhere.generate('What is the capital of France?');
console.log(result.text); // "Paris is the capital of France."
```

通过 npm 安装：

```bash
npm install @runanywhere/core@0.20.27 @runanywhere/llamacpp@0.20.27
# 可选后端：@runanywhere/onnx @runanywhere/mlx @runanywhere/qhexrt
```

[官方文档](https://docs.runanywhere.ai/react-native/introduction) · [源码目录](bindings/react-native/)

</details>

<details>
<summary><b>Web</b> (TypeScript, WASM + WebGPU)</summary>

<br/>

```typescript
import { RunAnywhere, SDKEnvironment } from '@runanywhere/web';
import { LlamaCPP } from '@runanywhere/web-llamacpp';

// 1. 初始化
await RunAnywhere.initialize({ environment: SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT });
await LlamaCPP.register({ acceleration: 'auto' }); // 支持时自动启用 WebGPU，否则回退至 WASM
await RunAnywhere.completeServicesInitialization();

// 2. 加载模型
await RunAnywhere.loadModel({ modelId: 'qwen2.5-0.5b' });

// 3. 推理生成
const result = await RunAnywhere.generate({
  prompt: 'What is the capital of France?',
});
console.log(result.text); // "Paris is the capital of France."
```

通过 npm 安装：

```bash
npm install @runanywhere/web@0.20.27 @runanywhere/web-llamacpp@0.20.27
# 安装 @runanywhere/web-onnx 可在浏览器中启用 STT/TTS/VAD/向量嵌入
```

[源码目录](bindings/web/) · [Web 入门示例应用](https://github.com/RunanywhereAI/web-starter-app)

</details>

<details>
<summary><b>Electron</b> (Windows 优先桌面端)</summary>

<br/>

```js
const { RunAnywhere } = require('@runanywhere/electron');

// 1. 初始化
RunAnywhere.initialize();

// 2. 加载模型（支持目录模型 ID 或本地路径）
const llm = await RunAnywhere.loadLLM('qwen2.5-0.5b');

// 3. 流式生成
for await (const token of llm.generate('What is the capital of France?')) {
  process.stdout.write(token);
}

llm.unload();
RunAnywhere.shutdown();
```

基于 C 核心构建的原生 N-API 插件。推理任务运行在隔离的 Electron Utility 进程中，并通过 MessagePort 向渲染进程流式传输结果。完整支持 LLM、VLM、STT、TTS、向量嵌入、RAG、结构化输出、工具调用及语音流水线，附带预编译的 `win32-x64` 插件；另可通过源码编译可选开启 CUDA 支持。

安装方式：从源码构建（Windows x64 预览版），详细步骤请参阅 [SDK README](bindings/electron/)。

</details>

<details>
<summary><b>Python</b> (Windows / macOS / Linux)</summary>

<br/>

```python
import runanywhere as ra
from runanywhere import LlmOptions

# 1. 一行调用完成 SDK 初始化
ra.initialize()

# 2. 流式输出 Token（自动下载并加载模型）
for event in ra.llm.generate_stream("What is the capital of France?",
                                    LlmOptions(model="qwen2.5-0.5b")):
    if event.is_token:
        print(event.text, end="", flush=True)

# 2b. 或使用异步流式调用
# async for event in ra.llm.agenerate_stream("..."):
#     ...

# 3. 或一次性获取完整结果及性能指标
result = ra.llm.generate("Capital of France? One word.")
print(result.text, result.tokens_per_second)   # "Paris" 41.2
```

按模态划分命名空间（`llm`、`vlm`、`stt`、`tts`、`vad`、`embeddings`、`rag`、`models`），每个阻塞式方法均配对提供 `a` 前缀异步方法，支持结构化输出与工具调用。目前暂未提供预编译 Wheel 包，请按下方说明从源码安装；另支持通过源码编译可选开启 CUDA 加速。

请在本仓库克隆根目录中按照 [Python SDK README](bindings/python/README.md#install) 完成安装（`runanywhere` 尚未上架 PyPI，因此暂无可下载的预编译 Wheel；构建步骤包含 IDL 代码生成、Sherpa-ONNX 以及 Windows/Linux 上的 wheel 修复）。

[源码目录](bindings/python/)

</details>

<details>
<summary><b>wally</b> (终端 CLI)</summary>

<br/>

```console
$ wally models pull qwen3
pulling qwen3-0.6b ▕████████████▏ 100%  639 MB/639 MB  32 MB/s
$ wally run qwen3 "Reply with exactly: RCLI WORKS" --no-think
RCLI WORKS
$ wally serve qwen3        # 在 :8080 端口启动 OpenAI 兼容 API 服务
```

所有命令均支持 `--json` 参数输出结构化结果。

安装（macOS Apple Silicon、Linux x86_64）：

```bash
curl -fsSL https://raw.githubusercontent.com/RunanywhereAI/wally/main/install.sh | sh
```

Windows (x64)：

```powershell
irm https://raw.githubusercontent.com/RunanywhereAI/wally/main/install.ps1 | iex
```

[CLI README](https://github.com/RunanywhereAI/wally)

</details>

---

## 各平台 SDK 概览

| SDK | 支持平台 | 当前状态 | 安装方式 | 文档 |
|-----|-----------|--------|---------|------|
| **Swift** | iOS 17.5+、macOS 14.5+ | 稳定版 (Stable) | Swift Package Manager | [docs.runanywhere.ai/swift](https://docs.runanywhere.ai/swift/introduction) |
| **Kotlin** | Android API 24+ | 稳定版 (Stable) | Gradle (`io.github.sanchitmonga22:runanywhere-sdk`) | [docs.runanywhere.ai/kotlin](https://docs.runanywhere.ai/kotlin/introduction) |
| **Flutter** | iOS、Android | Beta 版 | pub.dev (`runanywhere`) | [docs.runanywhere.ai/flutter](https://docs.runanywhere.ai/flutter/introduction) |
| **React Native** | iOS、Android | Beta 版 | npm (`@runanywhere/core`) | [docs.runanywhere.ai/react-native](https://docs.runanywhere.ai/react-native/introduction) |
| **Web** | Chromium、Safari、Firefox | Beta 版 | npm (`@runanywhere/web`) | [SDK README](bindings/web/) |
| **Electron** | Windows x64 桌面端 | 预览版 (Preview) | [从源码构建](bindings/electron/) | [SDK README](bindings/electron/) |
| **Python** | Windows、macOS、Linux | Alpha 版 | [从源码构建](bindings/python/) (`pip install ./bindings/python`) | [SDK README](bindings/python/) |
| **wally** | macOS、Linux、Windows | 稳定版 (Stable) | 安装脚本 | [wally](https://github.com/RunanywhereAI/wally) |

全部 SDK 均基于同一套 C++ 核心并同步版本号发布，当前版本为 **0.21.2**。请确保核心包与后端插件版本锁定一致。当前已发布的包版本请参阅 [Releases](https://github.com/RunanywhereAI/runanywhere-sdks/releases)。

<!-- TEMP: install pins stay on 0.20.27 until v0.21.2 is on the package registries. -->

---

## 功能支持矩阵

| 功能特性 | Swift | Kotlin | Flutter | RN | Web | Electron | Python | wally |
|---------|:-:|:-:|:-:|:-:|:-:|:-:|:-:|:-:|
| LLM 生成与流式输出 | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| 视觉语言模型 (VLM) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| 计算机操作解析器 (CUA) | Yes | Yes | Yes | Yes | 仅 API | n/a | n/a | n/a |
| 语音转文字 (STT) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| 文字转语音 (TTS) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| 语音活动检测 (VAD) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| 语音智能体流水线 | Yes | Yes | Yes | Yes | Yes | Yes | 占位 (Stub) | Yes |
| 唤醒词检测 | No | No | No | No | No | No | No | No |
| 向量嵌入 (Embeddings) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| RAG（支持流式） | Yes | Yes | Yes | Yes | Yes* | Yes | Yes | n/a |
| 结构化输出 (JSON) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | n/a |
| 工具调用 (Tool calling) | Yes | Yes | Yes | Yes | Yes | Yes | Yes | n/a |
| 图像生成（扩散模型） | Yes | Yes | Yes | Yes | n/a | n/a | 占位 (Stub) | Yes |
| LoRA 适配器 | Yes | Yes | Yes | Yes | Yes | 部分支持 | 占位 (Stub) | Yes |
| 说话人分离（独立模式） | Yes | Yes | 门控受限 | Yes | Yes | n/a | 占位 (Stub) | n/a |
| 音频分段 (Segmentation) | Yes | Yes | 门控受限 | Yes | Yes | n/a | 占位 (Stub) | n/a |
| `capabilities()` 能力探测 | Yes | Yes | Yes | Yes | Yes | 部分支持 | Yes | n/a |
| Hexagon NPU (QHexRT) | n/a | Yes | Yes | Yes | n/a | n/a | n/a | n/a |
| MLX (Apple Silicon) | Yes | n/a | Yes | Yes | n/a | n/a | n/a | Yes |
| OpenAI 兼容服务器 | n/a | n/a | n/a | n/a | n/a | n/a | Yes | Yes |
| 模型下载与进度回调 | Yes | Yes | Yes | Yes | Yes | Yes | Yes | Yes |
| **Connect (局域网主机/客户端)** | Host (macOS) / Client (iOS, iPadOS) | Client | — | — | — | — | — | — |

\* Web 端 RAG 每进程可能仅限一个会话——请检查 `capabilities().rag.multiSession`。
`占位 (Stub)` / `门控受限 (Gated)` / `部分支持 (Partial)` 表示对应方法尚未实现、预检会拦截失败，或仅接入了部分能力；请针对已安装版本调用 `capabilities()` 获取准确状态。

### Connect（受信任局域网共享）

Connect 允许 **macOS Swift 应用** 在本地局域网中托管已加载的大语言模型，使 **iOS、iPadOS 与 Android** 客户端无需重复下载该模型即可自动发现并流式请求推理。Connect 属于**应用级作用域**（随宿主应用进程生命周期启停），而非操作系统守护进程。

| 角色 | 当前已支持 | 本版本暂未支持 |
|------|-----------------|---------------------|
| **主机 (Host)** | macOS（Swift 示例 / SDK） | Windows、Electron、Web、RN、Flutter |
| **客户端 (Client)** | iOS、iPadOS (Swift)、Android (Kotlin) | React Native、Flutter、Web、Electron |

- **服务发现**：Bonjour / NSD 服务类型 `_runanywhere-connect._tcp`
- **传输协议**：局域网分帧 TCP；由 commons 核心统一负责协议版本控制、角色策略、会话计量以及生成校验（`idl/connect.proto`、`rac_connect_*`）
- **生命周期**：由宿主应用选择并加载模型、开启托管并提供推理能力；宿主停止后客户端连接即断开
- **威胁模型**：**仅限受信任局域网（trusted LAN only）**——本版本暂不提供 TLS、配对 PIN 码或双向认证。切勿将 Connect 暴露至不受信任的网络环境中。后续版本计划加入 TLS/配对、Windows 托管或守护进程支持，但这些改动涉及生命周期与安全模型变更，不在当前版本范围内
- **Electron 说明**：`RunAnywhereMain.connect()` 仅用于单个 Electron 应用内部的**本地 MessagePort / Utility 进程 IPC 通信**，与局域网 Connect 无关

Web 端 CUA 目前为“仅 API”状态：脚手架 Prompt 与解析逻辑已随 SDK 提供，但模型库中的 Fara1.5-4B 无法放入 4 GB WASM32 堆内存中，因此 Web 端未预置 CUA 模型。

---

## 推理引擎矩阵

所有 SDK 均是构建在统一纯 C ABI 的 C++ 核心（`runanywhere-commons`）之上的轻量语言绑定。各个引擎按模态向能力注册中心声明自身支持的能力；推理调用时，能够在当前设备上承载该模态的最高优先级引擎会自动胜出——相同业务代码无需任何分支判断即可无缝适配不同底层芯片。

| 推理引擎 | 支持模态 | 运行平台 | 说明 |
|---|---|---|---|
| **QHexRT** | LLM、VLM、STT、TTS、向量嵌入、局部重绘 | 高通骁龙 Hexagon NPU (v75 / v79 / v81) | RunAnywhere 自研 NPU 运行时，[详见下文](#hexagon-npu-加速-qhexrt) |
| **MLX** | LLM、VLM、STT、TTS、向量嵌入 | Apple Silicon | 基于 mlx-swift 的 Apple 原生推理，支持 safetensors 模型 |
| **llama.cpp** | LLM、VLM | 全平台：Apple 上走 Metal，Windows/Linux 可选 CUDA，浏览器走 WebGPU + WASM，CPU 支持 NEON/AVX | GGUF 格式模型 |
| **sherpa + ONNX** | STT、TTS、VAD、向量嵌入 | 全平台 | sherpa-onnx 负责语音处理，ONNX Runtime 负责向量嵌入与 RAG |
| **Core ML** | 图像生成（扩散模型） | iOS、macOS | Core ML 自动在 CPU、GPU 与 Apple Neural Engine 之间调度各计算层 |
| **Platform** | Apple Foundation Models、系统 TTS | iOS、macOS、Android | 在统一 API 之下调用操作系统原生能力 |
| **Cloud** | 混合式 STT | 全平台 | 可选的基于置信度级联路由至云端托管服务商 |

**MetalRT** 是 RunAnywhere 专为 Apple Silicon 打造的闭源高性能 GPU 推理引擎，强力驱动了 macOS 端侧语音助手 [RCLI](https://github.com/RunanywhereAI/RCLI)，提供本地 RAG 与 40+ 项系统级操作，延迟低于 200 毫秒。已签名的二进制分发包托管于 [metalrt-binaries](https://github.com/RunanywhereAI/metalrt-binaries)。

---

## Hexagon NPU 加速 (QHexRT)

QHexRT 是 RunAnywhere 专为高通 Hexagon NPU 打造的推理运行时。它可直接在骁龙 NPU（Hexagon v75 / v79 / v81）上高效运行 LLM、视觉、语音识别与语音合成模型，作为内置加速器随 SDK 分发：应用层只需照常调用 `loadModel` 和 `generate`，在受支持的设备上即可自动调用 NPU 加速。

- 在 NPU 上全链路运行 LLM、VLM、语音转文字与文字转语音——包括多数其他运行时仍需回退至 CPU 的 TTS 任务。
- 在 NPU 上运行混合专家（MoE）与混合注意力模型（Phi-tiny-MoE、Qwen3.5），以及在 Hexagon v81 上最高运行至 27B 规模的 1-bit Bonsai 系列模型（Bonsai-27B）。
- 支持运行 NVIDIA Cosmos3-Edge 与多语言 Magpie-TTS，同样支持在 NPU 上执行向量嵌入与图像局部重绘（LaMa）。
- 混合流式语音智能体架构：LLM 运行于 NPU，STT 与 TTS 运行于 CPU，实现逐句流式语音播放。
- 极速预填充（Prefill）与超低首字延迟（TTFT），支持突破静态编译窗口限制的长上下文扩展。
- 预构建模型包统一发布在 [Hugging Face](https://huggingface.co/runanywhere/models)，SDK 会自动下载与当前设备芯片规格匹配的版本。

三星 Galaxy S25（骁龙 8 Elite，Hexagon v79）实测性能：

| 模型 | 任务 | 参数量 | 解码速度 | 首字延迟 (TTFT) |
|---|---|---|---|---|
| LFM2.5-230M | LLM | 0.23 B | 164 tok/s | 32 ms |
| Qwen3-0.6B | LLM | 0.6 B | 33 tok/s (预填充最高达 3,692 tok/s) | 127 ms |
| Llama-3.2-1B | LLM | 1.2 B | 16.3 tok/s | 56 ms |
| Phi-tiny-MoE | MoE LLM | 3.8 B (激活 1.1 B) | 5-7 tok/s | ~2.5 s |
| InternVL3.5-1B | VLM | 1 B | 37 tok/s | 290 ms |
| Whisper base | ASR | 74 M | ~5x 实时倍速 | n/a |
| MeloTTS-EN | TTS | n/a | ~4.5x 实时倍速 | n/a |

已在 Kotlin、Flutter 与 React Native SDK 中提供支持。仅限高通骁龙平台（Android arm64）。

---

## OpenAI 兼容服务端

Python SDK 与 `wally` 均将本地运行时暴露为可直接无缝替换的 OpenAI 标准 API，因此任何兼容 OpenAI 客户端的工具均可直接调用本机运行的本地模型：

```bash
# 请先参照 bindings/python/README.md#install 完成前置构建（Windows 与 Linux 需使用修复后的 wheel）
# macOS (Apple Silicon):
python3 -m pip install "./bindings/python[server]"
# Windows（使用 python）与 Linux:
# python3 -m pip install "<repaired wheel>[server]"
runanywhere serve        # http://127.0.0.1:8000
```

```python
from openai import OpenAI

client = OpenAI(base_url="http://localhost:8000/v1", api_key="not-needed")
reply = client.chat.completions.create(
    model="qwen2.5-0.5b",
    messages=[{"role": "user", "content": "Hello from the edge."}],
)
```

支持端点：`/v1/chat/completions`（流式与非流式，支持文本与视觉输入）、`/v1/completions`、`/v1/embeddings`、`/v1/audio/transcriptions`、`/v1/audio/speech` 以及 `/v1/models`。`wally serve` 专注纯文本 LLM 服务：在 8080 端口部署单个模型，提供 `/v1/chat/completions` 与 `/v1/models` 接口。

---

## RunAnywhere Console（控制台）

Console 是面向端侧 AI 设备集群的控制平面。各终端 SDK 使用 API 密钥鉴权后上报设备硬件画像、拉取下发的指定模型，并按模态汇总遥测数据：

- **OTA 远程部署模型**：将模型目录中的模型或自定义模型分配给特定 API 密钥，设备将在下次同步时自动拉取——无需重新发布应用版本即可热更新模型。
- **设备集群监控**：全面掌握每台注册设备的芯片型号、内存容量及 NPU 算力支持情况。
- **多维度统计分析**：跨设备集群统计各模态的用量、推理延迟与错误率。
- **基准对比评测**：将端侧本地模型与云端托管模型进行横向量化对比。

Console 为完全可选组件：无论是否配置 API 密钥，模型推理均在端侧设备上完成并可完全离线运行。未配置密钥时，各 SDK 默认以开发模式启动并在无需账号的情况下上报匿名使用遥测数据（仅含模型名称、耗时、Token 计数、错误信息与设备详情，绝不包含提示词、回复内容、音频或图像）。Electron 在 `environment: 'production'` 下不配置密钥则不会发送任何数据；React Native 仅传入 URL 即视为生产环境，未配置密钥将直接拒绝启动。Python SDK 仅当传入 `environment=Environment.DEVELOPMENT` 时才发送遥测（默认不配置密钥不发送），且全部遥测功能均需安装 `rag` 可选依赖（protobuf）。若从源码构建且未配置后端 URL，未配密钥时同样不会发送任何遥测数据。

---

## 支持模型列表

### Hexagon NPU (QHexRT)

预构建模型包均托管于 [Hugging Face](https://huggingface.co/runanywhere/models)，SDK 会自动匹配并下载适用于当前设备的版本。

| 模型 | 任务 | 参数量 | 模型包链接 |
|---|---|---|---|
| Llama-3.2-1B | LLM | 1.2 B | [llama3_2_1b_HNPU](https://huggingface.co/runanywhere/llama3_2_1b_HNPU) |
| LFM2.5-230M / 350M | LLM | 0.23 / 0.35 B | [lfm2_5_230m_HNPU](https://huggingface.co/runanywhere/lfm2_5_230m_HNPU) · [lfm2_5_350m_HNPU](https://huggingface.co/runanywhere/lfm2_5_350m_HNPU) |
| LFM2.5-2.6B | LLM | 2.6 B | [lfm2_5_2_6b_HNPU](https://huggingface.co/runanywhere/lfm2_5_2_6b_HNPU) |
| Qwen3.5-0.8B / 2B / 4B | LLM | 0.8-4 B | [qwen3_5_0_8b_HNPU](https://huggingface.co/runanywhere/qwen3_5_0_8b_HNPU) · [2b](https://huggingface.co/runanywhere/qwen3_5_2b_HNPU) · [4b](https://huggingface.co/runanywhere/qwen3_5_4b_HNPU) |
| Bonsai 1-bit family | LLM | 1.7 / 4 / 8 / 27 B | 1-bit 与三值量化构建版本；Bonsai-27B 运行于 Hexagon v81 |
| Gemma-4-E2B / E4B | LLM + VLM | ~2 / 4 B | [gemma4_e2b_HNPU](https://huggingface.co/runanywhere/gemma4_e2b_HNPU) · [gemma4_e4b_HNPU](https://huggingface.co/runanywhere/gemma4_e4b_HNPU) |
| Phi-tiny-MoE | MoE LLM | 3.8 B | [phi_tiny_moe_HNPU](https://huggingface.co/runanywhere/phi_tiny_moe_HNPU) |
| DeepSeek-R1-Distill-Qwen | LLM | 1.5 / 7 B | [1.5b](https://huggingface.co/runanywhere/deepseek_r1_distill_qwen_1_5b_HNPU) · [7b](https://huggingface.co/runanywhere/deepseek_r1_distill_qwen_7b_HNPU) |
| Cosmos3-Edge | LLM | 端侧版 | NVIDIA 模型家族，支持 Hexagon v79 |
| Qwen3-VL-2B | VLM | 2 B | [qwen3_vl_HNPU](https://huggingface.co/runanywhere/qwen3_vl_HNPU) |
| InternVL3.5-1B | VLM | 1 B | [internvl3_5_1b_HNPU](https://huggingface.co/runanywhere/internvl3_5_1b_HNPU) |
| Whisper base / small | ASR | 74 / 244 M | [whisper_base_HNPU](https://huggingface.co/runanywhere/whisper_base_HNPU) · [whisper_small_HNPU](https://huggingface.co/runanywhere/whisper_small_HNPU) |
| Moonshine tiny / base | ASR | n/a | [moonshine_base_HNPU](https://huggingface.co/runanywhere/moonshine_base_HNPU) |
| MeloTTS-EN | TTS | n/a | [melotts_en_HNPU](https://huggingface.co/runanywhere/melotts_en_HNPU) |
| Magpie-TTS Multilingual | TTS | 357 M | [magpie_tts_357m_HNPU](https://huggingface.co/runanywhere/magpie_tts_357m_HNPU) |
| Kitten TTS mini / micro | TTS | n/a | Hexagon v75 |
| EmbeddingGemma-300M | Embeddings | 300 M | [embeddinggemma_300m_HNPU](https://huggingface.co/runanywhere/embeddinggemma_300m_HNPU) |

[在 Hugging Face 浏览全部模型](https://huggingface.co/runanywhere/models)

### 跨平台通用模型

| 类型 | 支持模型 | 推理引擎 |
|---|---|---|
| LLM | SmolLM2、Qwen 3 / 2.5、Llama 3.2、LFM2、Mistral 7B (GGUF) | llama.cpp |
| LLM / VLM (Apple) | Qwen3、SmolVLM2 及其他 mlx-community safetensors 模型 | MLX |
| VLM | SmolVLM2、LFM2-VL、Qwen2-VL (GGUF + mmproj) | llama.cpp |
| 语音转文字 (STT) | Whisper Tiny / Base、Moonshine | sherpa + ONNX |
| 文字转语音 (TTS) | Piper 音色库、Kokoro、Kitten TTS | sherpa + ONNX |
| 语音活动检测 (VAD) | Silero VAD | sherpa + ONNX |
| 向量嵌入 (Embeddings) | MiniLM、EmbeddingGemma | ONNX Runtime |
| 图像生成 | Stable Diffusion | Core ML |

目录之外的任意模型均支持直接从 Hugging Face 或任意直链 URL 拉取加载；C++ 核心会自动从模型产物中推断格式、推理框架与所属模态类别。

---

## 示例应用

各平台均配有基于 SDK 构建的完整终端助手应用。iOS、Android、Web 与 Electron 应用已拆分为独立仓库维护；Flutter 与 React Native 示例应用目前仍在当前代码树中。

| 平台 | 源码仓库 | 获取体验 |
|----------|--------|--------|
| iOS | [RunanywhereAI/runanywhere-ios](https://github.com/RunanywhereAI/runanywhere-ios) | [App Store](https://apps.apple.com/us/app/runanywhere/id6756506307) |
| Android | [RunanywhereAI/runanywhere-android](https://github.com/RunanywhereAI/runanywhere-android) | [Google Play](https://play.google.com/store/apps/details?id=com.runanywhere.runanywhereai) |
| Web | [RunanywhereAI/runanywhere-web](https://github.com/RunanywhereAI/runanywhere-web) | 从源码构建 |
| Electron | [RunanywhereAI/runanywhere-electron](https://github.com/RunanywhereAI/runanywhere-electron) | 从源码构建（Windows） |
| React Native | [bindings/react-native/example](bindings/react-native/example/) | 从源码构建 |
| Flutter | [bindings/flutter/example](bindings/flutter/example/) | 从源码构建 |

Android、Flutter 与 React Native 示例应用均内置 NPU 专区，可自动检测设备 Hexagon NPU 架构并在 NPU 上直接运行 LLM、视觉、语音识别与语音合成。

**极简测试示例（Minimal examples）**：供 SDK 贡献者进行端到端改动验证的库内轻量验证工程。每套示例均直接链接本地源码构建 SDK，修改代码后无需发布版本即可即时生效验证：

| SDK | 验证工程路径 | 运行命令 |
|-----|---------|--------|
| Swift | [bindings/swift/example](bindings/swift/example/) | `./run example ios run` |
| Kotlin | [bindings/kotlin/example](bindings/kotlin/example/) | `./run example android install` |
| Web | [bindings/web/example](bindings/web/example/) | `./run example web dev` |

**入门模板（Starters）**，可直接复制起步的极简工程模板：
[Swift](https://github.com/RunanywhereAI/swift-starter-example) ·
[Kotlin](https://github.com/RunanywhereAI/kotlin-starter-example) ·
[Flutter](https://github.com/RunanywhereAI/flutter-starter-example) ·
[React Native](https://github.com/RunanywhereAI/react-native-starter-app) ·
[Web](https://github.com/RunanywhereAI/web-starter-app)

基于该技术栈构建的实战项目：

- [RCLI](https://github.com/RunanywhereAI/RCLI)：由 MetalRT 强力驱动的 macOS 端侧语音助手，集成本地 RAG 与 40+ 系统级快捷动作

---

## 仓库目录结构

核心业务逻辑统一沉淀于 C++ 核心层，一次修复即可惠及全部八大语言 SDK：

```
runanywhere-sdks/
├── core/                           # 基于纯 C ABI 的共享 C/C++ 核心 — 承载全部业务逻辑
│
├── bindings/                       # 基于 core/ 封装的轻量级多语言绑定层
│   ├── swift/                      # iOS/macOS SDK (XCFramework) + example/
│   ├── kotlin/                     # Android SDK (JNI) + example/
│   ├── flutter/                    # Flutter SDK (Dart FFI) + example/
│   ├── react-native/               # React Native SDK (Nitro/JSI) + example/
│   ├── web/                        # Web SDK (WebAssembly / WebGPU) + example/
│   ├── electron/                   # Electron SDK (N-API addon) + example/
│   ├── python/                     # Python SDK (pybind11) + example/
│   ├── proto-ts/                   # @runanywhere/proto-ts，IDL 的 TypeScript 绑定
│   └── shared-apple/               # RN 与 Flutter 绑定共享的 Apple 传输层代码
│                                   # （iOS/Android/Web/Electron 完整应用托管在各自独立仓库中）
│
├── engines/                        # llamacpp, mlx, sherpa, onnx, neurt, qhexrt, cloud
├── runtimes/                       # cpu, coreml, onnxrt 计算后端适配器
├── idl/                            # Protobuf 模式定义与各语言代码生成脚本
└── docs/                           # 项目文档
```

---

## 环境与系统要求

| 平台 | 最低要求 |
|----------|---------|
| iOS | 17.5+ |
| macOS | 14.5+ |
| Android | API 24 (7.0)，推荐 arm64 架构 |
| Web | Chrome 96+ / Edge 96+；WebGPU 需 Chrome 120+ |
| React Native | 0.83.1+，推荐 0.85+（Node.js 22.12+） |
| Flutter | 3.44+（Dart 3.12+） |
| Electron | Windows x64（预览版） |
| Python | Windows、macOS、Linux 上的 Python 3.9+（推荐 3.12+） |
| wally | macOS arm64、Linux x86_64、Windows x86_64 |

Hexagon NPU：搭载 Hexagon v75 / v79 / v81 的骁龙芯片，Android arm64。
MLX：Apple Silicon 物理真机设备。
内存要求：最低 2 GB，运行更大规模模型推荐 4 GB 及以上。

---

## 参与贡献

欢迎任何形式的社区贡献！环境搭建与代码规范请参阅[贡献指南 (CONTRIBUTING.md)](CONTRIBUTING.md)。

```bash
git clone https://github.com/RunanywhereAI/runanywhere-sdks.git
cd runanywhere-sdks

# 环境诊断与初始化助手
./run doctor
./run setup

# 将原生 XCFramework 构建至 bindings/swift/Binaries/ 目录
# 本地 Swift 开发必需此步骤
./bindings/swift/scripts/build-core-xcframework.sh

# 通过极简 Swift 测试工程验证流式文本生成
cd bindings/swift/example
RUNANYWHERE_USE_LOCAL_NATIVES=1 swift run
```

---

## 社区交流

- 官方文档：[docs.runanywhere.ai](https://docs.runanywhere.ai)
- Discord 频道：[加入社区](https://discord.gg/N359FBbDVd)
- 问题反馈：[GitHub Issues](https://github.com/RunanywhereAI/runanywhere-sdks/issues)
- 联系邮箱：founders@runanywhere.ai
- X (Twitter)：[@RunanywhereAI](https://twitter.com/RunanywhereAI)

---

## 开源许可证

本项目基于 RunAnywhere License 授权（基于 Apache 2.0 协议，并附带额外的商业使用条款）。
详情请参阅 [LICENSE](LICENSE) 文件。

---

> **翻译说明（Translation Disclaimer）**
> 本文档由社区志愿者（[@JasonYeYuhe](https://github.com/JasonYeYuhe)）人工翻译并维护，旨在降低中文开发者的阅读门槛。最后同步日期：2027年1月2日。若译文与英文原版存在任何出入或滞后，请以 [英文原版 (README.md)](README.md) 为准。欢迎通过 PR 协助改进译文！

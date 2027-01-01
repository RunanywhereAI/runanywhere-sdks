/**
 * ModelCatalogBootstrap - curated model catalog seeding.
 *
 * Mirrors iOS `ModelCatalogBootstrap.swift` (and Android
 * `ModelBootstrap.seedCuratedCatalog`). Uses the canonical SDK methods
 * (`RunAnywhere.models.register(...)` / `RunAnywhere.lora.catalog.register(...)`
 * + `registerLoraArtifact` — the RN SDK has no `lora.catalog.registerArtifact`
 * convenience the way Swift/Kotlin do, see `utils/loraArtifacts.ts`).
 * Safe to re-run on every cold
 * launch — commons merges runtime fields on re-registration.
 *
 * Layout convention (mirrors the iOS catalog): top-level sections are
 * framework x modality, and inside a section rows are grouped by MODEL FAMILY,
 * smallest to largest parameter count. ONE quantization per model.
 */

import { Platform } from 'react-native';
import { RunAnywhere, SDKException } from '@runanywhere/core';
import { QHexRT } from '@runanywhere/qhexrt';
import type { NpuCapability } from '@runanywhere/proto-ts/hardware_profile';
import { ErrorCode } from '@runanywhere/proto-ts/errors';
import {
  ModelCategory,
  InferenceFramework,
} from '@runanywhere/proto-ts/model_types';
import { LoraAdapterCatalogEntry } from '@runanywhere/proto-ts/lora_options';
import { logDiagnostic } from '../utils/diagnostics';
import { registerLoraArtifact } from '../utils/loraArtifacts';
import {
  NPU_BUNDLES,
  isNpuBundleEligible,
  publishNpuCatalogAcceptance,
  toNpuModelRegistration,
} from './NpuModelCatalog';
import { PORTABLE_NVIDIA_EMBEDDING_MODELS } from './EmbeddingCatalogPolicy';

// One registration builder covers url, archive, and multi-file catalog rows.
const registerModel = RunAnywhere.models.register;

export type BackendRegistrationState = {
  llamaRegistered: boolean;
  onnxRegistered: boolean;
  mlxRegistered: boolean;
  qhexrtRegistered: boolean;
};

let qhexrtBackendRegistered = false;
const RAC_ERROR_NOT_FOUND = -ErrorCode.ERROR_CODE_NOT_FOUND;

/**
 * Register the curated model catalog for every successfully-registered
 * backend. Matches iOS `ModelCatalogBootstrap.registerAll()`.
 */
export async function registerAll(
  backendState: BackendRegistrationState
): Promise<void> {
  const { llamaRegistered, onnxRegistered, mlxRegistered, qhexrtRegistered } =
    backendState;
  // =========================================================================
  // LLM (llama.cpp) — grouped by model family, small → large inside a family
  // =========================================================================
  if (llamaRegistered) {
    await Promise.all([
      // SmolLM (HuggingFace)
      registerModel({
        id: 'smollm2-360m-q8_0',
        name: 'SmolLM2 360M Q8_0',
        url: 'https://huggingface.co/prithivMLmods/SmolLM2-360M-GGUF/resolve/main/SmolLM2-360M.Q8_0.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 386_404_416,
      }),
      // Qwen 2.5 (Alibaba)
      registerModel({
        id: 'qwen2.5-0.5b-instruct-q6_k',
        name: 'Qwen 2.5 0.5B Instruct Q6_K',
        url: 'https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/qwen2.5-0.5b-instruct-q6_k.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 650_379_104,
        // Base model of the seeded abliterated adapter
        // (qwen2.5-0.5b-abliterated-lora-f16.gguf) — matches iOS/Android.
        supportsLora: true,
      }),
      registerModel({
        id: 'qwen2.5-1.5b-instruct-q4_k_m',
        name: 'Qwen 2.5 1.5B Instruct Q4_K_M',
        url: 'https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // Q4_K_M artifact is ~1.1 GB; keep the catalog estimate close to the
        // real transfer size for UI/storage planning.
        memoryRequirementBytes: 1_117_320_736,
      }),
      // Qwen3 (Alibaba) — thinking-capable
      registerModel({
        id: 'qwen3-0.6b-q4_k_m',
        name: 'Qwen3 0.6B Q4_K_M',
        url: 'https://huggingface.co/unsloth/Qwen3-0.6B-GGUF/resolve/main/Qwen3-0.6B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // Actual Qwen3-0.6B-Q4_K_M.gguf Content-Length for catalog display.
        memoryRequirementBytes: 396_705_472,
        supportsThinking: true,
      }),
      registerModel({
        id: 'qwen3-1.7b-q4_k_m',
        name: 'Qwen3 1.7B Q4_K_M',
        url: 'https://huggingface.co/unsloth/Qwen3-1.7B-GGUF/resolve/main/Qwen3-1.7B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 1_107_409_472,
        supportsThinking: true,
      }),
      registerModel({
        id: 'qwen3-4b-q4_k_m',
        name: 'Qwen3 4B Q4_K_M',
        url: 'https://huggingface.co/unsloth/Qwen3-4B-GGUF/resolve/main/Qwen3-4B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 2_497_281_312,
        supportsThinking: true,
      }),
      // Qwen3.5 (Apache-2.0): thinks first, and can be told not to
      registerModel({
        id: 'qwen3.5-0.8b-q4_0',
        name: 'Qwen3.5 0.8B Q4_0',
        url: 'https://huggingface.co/ggml-org/Qwen3.5-0.8B-GGUF/resolve/1c0b5292de5ccd62235595d1557c0d70d46c3d9d/Qwen3.5-0.8B-Q4_0.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 563_036_064,
        memoryRequirementBytes: 950_000_000,
        // With thinking on it often runs to the token limit; with thinking off it answers.
        supportsThinking: true,
      }),
      registerModel({
        id: 'qwen3.5-2b-q4_k_m',
        name: 'Qwen3.5 2B Q4_K_M',
        url: 'https://huggingface.co/unsloth/Qwen3.5-2B-GGUF/resolve/f6d5376be1edb4d416d56da11e5397a961aca8ae/Qwen3.5-2B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 1_280_835_840,
        memoryRequirementBytes: 1_700_000_000,
        supportsThinking: true,
      }),
      registerModel({
        id: 'qwen3.5-4b-q4_k_m',
        name: 'Qwen3.5 4B Q4_K_M',
        url: 'https://huggingface.co/ggml-org/Qwen3.5-4B-GGUF/resolve/8d43d974efc48399cb58957ad49c8b26bf5a109c/Qwen3.5-4B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 3_032_091_584,
        memoryRequirementBytes: 3_600_000_000,
        supportsThinking: true,
      }),
      // LFM2 / LFM2.5 (Liquid AI)
      // LFM2.5-230M on the CPU. Q4_K_M, not the fractionally smaller Q4_0
      // (153 MB vs 149 MB): 4 MB buys K-quant mixed precision on the
      // attention/embedding tensors, and Q4_K_M is the quantization every other
      // GGUF row in this catalog uses.
      registerModel({
        id: 'lfm2.5-230m-q4_k_m',
        name: 'LiquidAI LFM2.5 230M Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-230M-GGUF/resolve/main/LFM2.5-230M-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // 153,406,304 B of weights (the exact artifact Content-Length) — KV
        // cache and runtime overhead sit on top of this at load time. Every
        // other llama.cpp row here states exact artifact bytes rather than the
        // rounded weights+overhead estimate the iOS catalog uses, so this row
        // follows the local convention.
        memoryRequirementBytes: 153_406_304,
      }),
      // ONE quantization per model. The Q8_0 sibling of this row was removed
      // deliberately: two quants of the same 350M model differ only in bytes
      // (229 MB vs 379 MB), so the second row costs a catalog slot and a
      // "which one do I pick?" decision without adding a capability.
      registerModel({
        id: 'lfm2-350m-q4_k_m',
        name: 'LiquidAI LFM2 350M Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2-350M-GGUF/resolve/main/LFM2-350M-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 229_309_376,
      }),
      // LFM2.5 and LFM3 use the LFM Open License v1.0: commercial use is free only
      // for companies under $10M annual revenue.
      registerModel({
        id: 'lfm2.5-350m-q4_k_m',
        name: 'LiquidAI LFM2.5 350M Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-350M-GGUF/resolve/657e078c94084481950a2d555a941481f715536b/LFM2.5-350M-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 229_312_224,
        memoryRequirementBytes: 500_000_000,
      }),
      registerModel({
        id: 'lfm2.5-1.2b-instruct-q4_k_m',
        name: 'LiquidAI LFM2.5 1.2B Instruct Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-1.2B-Instruct-GGUF/resolve/main/LFM2.5-1.2B-Instruct-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 730_895_168,
      }),
      registerModel({
        id: 'lfm2.5-1.2b-thinking-q4_k_m',
        name: 'LiquidAI LFM2.5 1.2B Thinking Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-1.2B-Thinking-GGUF/resolve/b71945805f7d4d87dabd73e26098d44bcad6c35f/LFM2.5-1.2B-Thinking-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 730_899_072,
        memoryRequirementBytes: 1_000_000_000,
        // Reasons before most answers, and has no switch to turn that off.
      }),
      registerModel({
        id: 'lfm2.5-1.2b-jp-202606-q4_k_m',
        name: 'LiquidAI LFM2.5 1.2B Japanese Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-1.2B-JP-202606-GGUF/resolve/448ba3f7d408c2f5c32cec8038612f7c1ed9f054/LFM2.5-1.2B-JP-202606-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 730_894_624,
        memoryRequirementBytes: 1_000_000_000,
      }),
      registerModel({
        id: 'lfm2.5-2.6b-q4_k_m',
        name: 'LiquidAI LFM2.5 2.6B Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-2.6B-GGUF/resolve/e7caca5d835a3901a8e0d63e94009429bafafdfc/LFM2.5-2.6B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 1_674_455_040,
        memoryRequirementBytes: 2_000_000_000,
        // Reasons before most answers, and has no switch to turn that off.
      }),
      registerModel({
        id: 'lfm3-1.7b-q4_k_m',
        name: 'LiquidAI LFM3 1.7B Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM3-1.7B-GGUF/resolve/cd0c74c575b5c416f3011b5b4c298077f26ca8c2/LFM3-1.7B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 1_099_627_808,
        memoryRequirementBytes: 1_400_000_000,
        // Reasons before most answers unless the request turns it off.
        supportsThinking: true,
      }),
      // Same ONE-quantization-per-model rule as the 350M row above: the Q8_0
      // sibling (1.25 GB against this row's 731 MB) was the same model at a
      // different size, so it was dropped rather than kept as a second pick.
      registerModel({
        id: 'lfm2-1.2b-tool-q4_k_m',
        name: 'LiquidAI LFM2 1.2B Tool Q4_K_M',
        url: 'https://huggingface.co/LiquidAI/LFM2-1.2B-Tool-GGUF/resolve/main/LFM2-1.2B-Tool-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 730_894_048,
      }),
      // Llama (Meta)
      registerModel({
        id: 'llama-3.2-3b-instruct-q4_k_m',
        name: 'Llama 3.2 3B Instruct Q4_K_M (Tool Calling)',
        url: 'https://huggingface.co/bartowski/Llama-3.2-3B-Instruct-GGUF/resolve/main/Llama-3.2-3B-Instruct-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 2_019_377_696,
      }),
      registerModel({
        id: 'llama-2-7b-chat-q4_k_m',
        name: 'Llama 2 7B Chat Q4_K_M',
        url: 'https://huggingface.co/TheBloke/Llama-2-7B-Chat-GGUF/resolve/main/llama-2-7b-chat.Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // Exact artifact Content-Length for catalog display/storage planning.
        memoryRequirementBytes: 4_081_004_224,
      }),
      // Mistral
      registerModel({
        id: 'mistral-7b-instruct-q4_k_m',
        name: 'Mistral 7B Instruct Q4_K_M',
        url: 'https://huggingface.co/TheBloke/Mistral-7B-Instruct-v0.1-GGUF/resolve/main/mistral-7b-instruct-v0.1.Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 4_368_438_944,
      }),
      // Gemma (Google)
      // Gemma 4 is Apache 2.0. Preserve the license and applicable attribution
      // notices if downloaded artifacts are redistributed. Phone-scale rows
      // only (E2B/E4B); larger Gemma 4 variants are desktop-scale.
      registerModel({
        id: 'gemma-4-e2b-it-q4_k_m',
        name: 'Gemma 4 E2B IT Q4_K_M',
        url: 'https://huggingface.co/unsloth/gemma-4-E2B-it-GGUF/resolve/main/gemma-4-E2B-it-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // 3,106,738,272 B of weights plus a 4K-context KV/runtime allowance.
        memoryRequirementBytes: 3_400_000_000,
      }),
      registerModel({
        id: 'gemma-4-e4b-it-q4_k_m',
        name: 'Gemma 4 E4B IT Q4_K_M',
        url: 'https://huggingface.co/unsloth/gemma-4-E4B-it-GGUF/resolve/main/gemma-4-E4B-it-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // 4,977,171,584 B of weights plus a 4K-context KV/runtime allowance.
        memoryRequirementBytes: 5_700_000_000,
      }),
      // Nemotron (NVIDIA) chat models
      registerModel({
        id: 'nemotron-3-nano-4b-q4_k_m',
        name: 'NVIDIA Nemotron 3 Nano 4B Q4_K_M',
        url: 'https://huggingface.co/nvidia/NVIDIA-Nemotron-3-Nano-4B-GGUF/resolve/ba223d14e45525f7fae81db77ea8cabeb2fc6c25/NVIDIA-Nemotron3-Nano-4B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // 2,837,072,864 B of weights plus a 4K-context KV/runtime allowance.
        memoryRequirementBytes: 3_400_000_000,
      }),
      registerModel({
        id: 'nemotron-3.5-bolt-e2b-q4_k_m',
        name: 'NVIDIA Nemotron 3.5 Bolt E2B Q4_K_M',
        url: 'https://huggingface.co/nvidia/NVIDIA-Nemotron-3.5-Bolt-E2B-2GB/resolve/2d9e14bfc11f514814d65fd3c1f7126ded6cc524/Nemotron-3.5-Bolt-E2B-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // 4,094,252,352 B of weights plus a 4K-context KV/runtime allowance.
        memoryRequirementBytes: 4_700_000_000,
      }),
      // Granite (IBM)
      // Apache 2.0. Phone-scale row only (3B) — the 8B/30B Granite 4.1 rows are
      // desktop-scale and this app has no desktop RN target.
      registerModel({
        id: 'granite-4.1-3b-q4_k_m',
        name: 'IBM Granite 4.1 3B Q4_K_M',
        url: 'https://huggingface.co/unsloth/granite-4.1-3b-GGUF/resolve/main/granite-4.1-3b-Q4_K_M.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        // 2,099,502,400 B of weights plus a 4K-context KV/runtime allowance.
        memoryRequirementBytes: 2_400_000_000,
      }),
      // Bonsai (PrismML)
      // PrismML Bonsai-27B at 1.125-bit (Q1_0, qwen3_5 GatedDeltaNet). The
      // canonical-first RunAnywhere llama.cpp fork preserves this support beside
      // its Maple compatibility delta.
      registerModel({
        id: 'bonsai-27b-q1_0',
        name: 'Bonsai-27B 1-bit Q1_0 (CPU)',
        url: 'https://huggingface.co/prism-ml/Bonsai-27B-gguf/resolve/main/Bonsai-27B-Q1_0.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        memoryRequirementBytes: 3_803_452_480,
        supportsThinking: true,
      }),
      // EmbeddingGemma 2 (Google, Apache-2.0), 768 dimensions. The engine adds its search prefixes.
      registerModel({
        id: 'embeddinggemma-2-q4_k_xl',
        name: 'EmbeddingGemma 2 Q4_K_XL',
        url: 'https://huggingface.co/unsloth/embeddinggemma-2-GGUF/resolve/031f0d4b35536f69ab3509d4893c923264fcf253/embeddinggemma-2-UD-Q4_K_XL.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
        downloadSizeBytes: 175_673_856,
        memoryRequirementBytes: 450_000_000,
      }),
      // Bonsai 2 (PrismML, Apache-2.0): Qwen3.5 with ternary weights
      registerModel({
        id: 'ternary-bonsai-2-2b-q2_0',
        name: 'Bonsai 2 2B Q2_0',
        url: 'https://huggingface.co/prism-ml/Ternary-Bonsai-2-2B-gguf/resolve/a6032a5089ac27e96be3a80c7b42d1ad0bd89887/Ternary-Bonsai-2-2B-Q2_0.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 546_689_504,
        memoryRequirementBytes: 950_000_000,
        supportsThinking: true,
      }),
      registerModel({
        id: 'ternary-bonsai-2-4b-q2_0',
        name: 'Bonsai 2 4B Q2_0',
        url: 'https://huggingface.co/prism-ml/Ternary-Bonsai-2-4B-gguf/resolve/50ebba61be85e5be07e8083db468ace0fc1bac43/Ternary-Bonsai-2-4B-Q2_0.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 1_212_103_520,
        memoryRequirementBytes: 1_700_000_000,
        supportsThinking: true,
      }),
      registerModel({
        id: 'ternary-bonsai-2-9b-q2_0',
        name: 'Bonsai 2 9B Q2_0',
        url: 'https://huggingface.co/prism-ml/Ternary-Bonsai-2-9B-gguf/resolve/82265ccc78ddaac4700286a35e9badcc32376dd9/Ternary-Bonsai-2-9B-Q2_0.gguf',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        downloadSizeBytes: 2_556_640_128,
        memoryRequirementBytes: 3_200_000_000,
        supportsThinking: true,
      }),
      // Nemotron (NVIDIA) — portable llama.cpp GGUFs shared with the other
      // example apps. These three rows are EMBEDDING-modality (see
      // EmbeddingCatalogPolicy.ts); they stay with the llama.cpp rows to mirror
      // the iOS catalog, which registers them in its llama.cpp section too.
      ...PORTABLE_NVIDIA_EMBEDDING_MODELS.map((model) => registerModel(model)),
    ]);
  } else {
    logDiagnostic('[App] Skipping LlamaCPP models - backend not available');
  }

  // =========================================================================
  // MLX (Apple Metal) — representative Apple catalog aligned with the iOS
  // example, grouped by model family
  // =========================================================================
  if (mlxRegistered) {
    await Promise.all([
      // Qwen (Alibaba) — Qwen2-VL vision, then the Qwen3 0.6B trio
      // (LLM / ASR / embedding)
      registerModel({
        id: 'mlx-qwen2-vl-2b-instruct-4bit',
        name: 'MLX Qwen2-VL 2B Instruct 4bit',
        url: 'https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        memoryRequirementBytes: 2_200_000_000,
      }),
      registerModel({
        id: 'mlx-qwen3-0.6b-4bit',
        name: 'MLX Qwen3 0.6B 4bit',
        url: 'https://huggingface.co/mlx-community/Qwen3-0.6B-4bit',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        memoryRequirementBytes: 650_000_000,
        supportsThinking: true,
      }),
      registerModel({
        id: 'mlx-qwen3-asr-0.6b-8bit',
        name: 'MLX Qwen3-ASR 0.6B 8bit',
        files: [
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/chat_template.json',
            filename: 'chat_template.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/config.json',
            filename: 'config.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/generation_config.json',
            filename: 'generation_config.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/merges.txt',
            filename: 'merges.txt',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/model.safetensors',
            filename: 'model.safetensors',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/model.safetensors.index.json',
            filename: 'model.safetensors.index.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/preprocessor_config.json',
            filename: 'preprocessor_config.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/tokenizer_config.json',
            filename: 'tokenizer_config.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/vocab.json',
            filename: 'vocab.json',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
        memoryRequirementBytes: 1_010_773_761,
      }),
      registerModel({
        id: 'mlx-qwen3-embedding-0.6b-4bit-dwq',
        name: 'MLX Qwen3 Embedding 0.6B 4bit DWQ',
        url: 'https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
        memoryRequirementBytes: 350_000_000,
      }),
      // LFM2.5 (Liquid AI)
      // A PLAIN REPO ref, not a `/4bit` subfolder ref like
      // `hf.co/LiquidAI/LFM2.5-2.6B-MLX/4bit`. LiquidAI publishes one precision
      // per repo here — the 4-bit weights sit at the repo ROOT alongside
      // config.json and tokenizer.json — so appending a precision segment would
      // 404.
      registerModel({
        id: 'mlx-lfm2.5-230m-4bit',
        name: 'MLX LFM2.5 230M 4bit',
        url: 'https://huggingface.co/LiquidAI/LFM2.5-230M-MLX-4bit',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        // 150,867,598 B for the whole repo (146 MB of that is
        // model.safetensors) plus KV cache and Metal runtime overhead.
        memoryRequirementBytes: 200_000_000,
      }),
      // Bonsai (PrismML)
      // PrismML Bonsai-27B 1-bit MLX (~5.1 GB). Experimental due to its size;
      // requires the paired RunAnywhere MLX/MLX Swift tags.
      registerModel({
        id: 'mlx-bonsai-27b-1bit',
        name: 'MLX Bonsai-27B 1-bit',
        url: 'https://huggingface.co/prism-ml/Bonsai-27B-mlx-1bit',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        memoryRequirementBytes: 5_129_115_752,
        supportsThinking: true,
      }),
      // Kokoro (hexgrad) — TTS
      registerModel({
        id: 'mlx-kokoro-82m-6bit',
        name: 'MLX Kokoro 82M 6bit',
        url: 'https://huggingface.co/mlx-community/Kokoro-82M-6bit',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_MLX,
        category: ModelCategory.MODEL_CATEGORY_SPEECH_SYNTHESIS,
        memoryRequirementBytes: 309_640_166,
      }),
    ]);
  } else {
    logDiagnostic('[App] Skipping MLX models - backend not available');
  }

  // =========================================================================
  // VLM (multimodal, llama.cpp) — grouped by model family
  // =========================================================================
  if (llamaRegistered) {
    await Promise.all([
      // SmolVLM (HuggingFace)
      // SmolVLM 500M - Ultra-lightweight VLM for mobile (~500MB total)
      registerModel({
        id: 'smolvlm-500m-instruct-q8_0',
        name: 'SmolVLM 500M Instruct',
        archiveUrl: 'https://github.com/RunanywhereAI/sherpa-onnx/releases/download/runanywhere-vlm-models-v1/smolvlm-500m-instruct-q8_0.tar.gz',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        memoryRequirementBytes: 600_000_000,
      }),
      // Qwen (Alibaba)
      // Qwen2-VL 2B - Small but capable VLM (~1.6GB total)
      // Uses multi-file download: main model (986MB) + mmproj (710MB)
      registerModel({
        id: 'qwen2-vl-2b-instruct-q4_k_m',
        name: 'Qwen2-VL 2B Instruct',
        files: [
          {
            url: 'https://huggingface.co/ggml-org/Qwen2-VL-2B-Instruct-GGUF/resolve/main/Qwen2-VL-2B-Instruct-Q4_K_M.gguf',
            filename: 'Qwen2-VL-2B-Instruct-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/ggml-org/Qwen2-VL-2B-Instruct-GGUF/resolve/main/mmproj-Qwen2-VL-2B-Instruct-Q8_0.gguf',
            filename: 'mmproj-Qwen2-VL-2B-Instruct-Q8_0.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (986 MB) + mmproj (710 MB).
        memoryRequirementBytes: 1_695_930_304,
      }),
      // Qwen3-VL (Apache-2.0), files published by Qwen
      registerModel({
        id: 'qwen3-vl-2b-instruct-q4_k_m',
        name: 'Qwen3-VL 2B Instruct Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/Qwen/Qwen3-VL-2B-Instruct-GGUF/resolve/52d6c8ffea26cc873ac5ad116f8631268d7eb503/Qwen3VL-2B-Instruct-Q4_K_M.gguf',
            filename: 'Qwen3VL-2B-Instruct-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/Qwen/Qwen3-VL-2B-Instruct-GGUF/resolve/52d6c8ffea26cc873ac5ad116f8631268d7eb503/mmproj-Qwen3VL-2B-Instruct-Q8_0.gguf',
            filename: 'mmproj-Qwen3VL-2B-Instruct-Q8_0.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (1107 MB) + mmproj (445 MB).
        downloadSizeBytes: 1_552_463_168,
        memoryRequirementBytes: 2_400_000_000,
      }),
      registerModel({
        id: 'qwen3-vl-4b-instruct-q4_k_m',
        name: 'Qwen3-VL 4B Instruct Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/Qwen/Qwen3-VL-4B-Instruct-GGUF/resolve/1cd86afb9a95c410a6038ab3b40d8b578c892266/Qwen3VL-4B-Instruct-Q4_K_M.gguf',
            filename: 'Qwen3VL-4B-Instruct-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/Qwen/Qwen3-VL-4B-Instruct-GGUF/resolve/1cd86afb9a95c410a6038ab3b40d8b578c892266/mmproj-Qwen3VL-4B-Instruct-Q8_0.gguf',
            filename: 'mmproj-Qwen3VL-4B-Instruct-Q8_0.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (2497 MB) + mmproj (453 MB).
        downloadSizeBytes: 2_951_255_968,
        memoryRequirementBytes: 4_000_000_000,
      }),
      registerModel({
        id: 'qwen3.5-0.8b-vl-q4_0',
        name: 'Qwen3.5 0.8B with images Q4_0',
        files: [
          {
            url: 'https://huggingface.co/ggml-org/Qwen3.5-0.8B-GGUF/resolve/1c0b5292de5ccd62235595d1557c0d70d46c3d9d/Qwen3.5-0.8B-Q4_0.gguf',
            filename: 'Qwen3.5-0.8B-Q4_0.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/ggml-org/Qwen3.5-0.8B-GGUF/resolve/1c0b5292de5ccd62235595d1557c0d70d46c3d9d/mmproj-Qwen3.5-0.8B-BF16.gguf',
            filename: 'mmproj-Qwen3.5-0.8B-BF16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (563 MB) + mmproj (207 MB).
        downloadSizeBytes: 770_382_400,
        memoryRequirementBytes: 1_250_000_000,
      }),
      registerModel({
        id: 'ternary-bonsai-2-2b-vl-q2_0',
        name: 'Bonsai 2 2B with images Q2_0',
        files: [
          {
            url: 'https://huggingface.co/prism-ml/Ternary-Bonsai-2-2B-gguf/resolve/a6032a5089ac27e96be3a80c7b42d1ad0bd89887/Ternary-Bonsai-2-2B-Q2_0.gguf',
            filename: 'Ternary-Bonsai-2-2B-Q2_0.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/prism-ml/Ternary-Bonsai-2-2B-gguf/resolve/a6032a5089ac27e96be3a80c7b42d1ad0bd89887/Ternary-Bonsai-2-2B-mmproj-BF16.gguf',
            filename: 'Ternary-Bonsai-2-2B-mmproj-BF16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (547 MB) + mmproj (671 MB).
        downloadSizeBytes: 1_218_062_336,
        memoryRequirementBytes: 1_700_000_000,
      }),
      // LFM2-VL (Liquid AI)
      // LFM2-VL 450M - LiquidAI's compact VLM, ideal for mobile (~600MB total)
      registerModel({
        id: 'lfm2-vl-450m-q8_0',
        name: 'LFM2-VL 450M',
        files: [
          {
            url: 'https://huggingface.co/runanywhere/LFM2-VL-450M-GGUF/resolve/main/LFM2-VL-450M-Q8_0.gguf',
            filename: 'LFM2-VL-450M-Q8_0.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/runanywhere/LFM2-VL-450M-GGUF/resolve/main/mmproj-LFM2-VL-450M-Q8_0.gguf',
            filename: 'mmproj-LFM2-VL-450M-Q8_0.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (379 MB) + mmproj (104 MB).
        memoryRequirementBytes: 483_105_280,
      }),
      // LFM2.5-VL (Liquid AI), same license as the LFM2.5 text rows
      registerModel({
        id: 'lfm2.5-vl-450m-q4_k_m',
        name: 'LiquidAI LFM2.5-VL 450M Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/LiquidAI/LFM2.5-VL-450M-GGUF/resolve/1abed04b6fe71314d8c446a1371c03d7c332266d/LFM2.5-VL-450M-Q4_K_M.gguf',
            filename: 'LFM2.5-VL-450M-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/LiquidAI/LFM2.5-VL-450M-GGUF/resolve/1abed04b6fe71314d8c446a1371c03d7c332266d/mmproj-LFM2.5-VL-450m-BF16.gguf',
            filename: 'mmproj-LFM2.5-VL-450m-BF16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (229 MB) + mmproj (190 MB).
        downloadSizeBytes: 419_619_232,
        memoryRequirementBytes: 700_000_000,
      }),
      registerModel({
        id: 'lfm2.5-vl-1.6b-q4_k_m',
        name: 'LiquidAI LFM2.5-VL 1.6B Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/LiquidAI/LFM2.5-VL-1.6B-GGUF/resolve/36fc16bc95133424921bcc3da009e83b2f23ffb5/LFM2.5-VL-1.6B-Q4_K_M.gguf',
            filename: 'LFM2.5-VL-1.6B-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/LiquidAI/LFM2.5-VL-1.6B-GGUF/resolve/36fc16bc95133424921bcc3da009e83b2f23ffb5/mmproj-LFM2.5-VL-1.6b-BF16.gguf',
            filename: 'mmproj-LFM2.5-VL-1.6b-BF16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (730 MB) + mmproj (855 MB).
        downloadSizeBytes: 1_586_659_584,
        memoryRequirementBytes: 1_900_000_000,
      }),
      registerModel({
        id: 'lfm2.5-vl-3b-q4_k_m',
        name: 'LiquidAI LFM2.5-VL 3B Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/LiquidAI/LFM2.5-VL-3B-GGUF/resolve/6f730e9a2c454e8af9adc29db58e638e01e5957f/LFM2.5-VL-3B-Q4_K_M.gguf',
            filename: 'LFM2.5-VL-3B-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/LiquidAI/LFM2.5-VL-3B-GGUF/resolve/6f730e9a2c454e8af9adc29db58e638e01e5957f/mmproj-LFM2.5-VL-3B-BF16.gguf',
            filename: 'mmproj-LFM2.5-VL-3B-BF16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (1.67 GB) + mmproj (856 MB).
        downloadSizeBytes: 2_530_218_496,
        memoryRequirementBytes: 2_900_000_000,
      }),
      registerModel({
        id: 'lfm3-vl-2b-q4_k_m',
        name: 'LiquidAI LFM3-VL 2B Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/LiquidAI/LFM3-VL-2B-GGUF/resolve/1add221a5ea6c047fcf1eaaf2d247939d7cf8849/LFM3-VL-2B-Q4_K_M.gguf',
            filename: 'LFM3-VL-2B-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/LiquidAI/LFM3-VL-2B-GGUF/resolve/1add221a5ea6c047fcf1eaaf2d247939d7cf8849/mmproj-LFM3-VL-2B-BF16.gguf',
            filename: 'mmproj-LFM3-VL-2B-BF16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Sum of file Content-Lengths: main (1.10 GB) + mmproj (379 MB).
        downloadSizeBytes: 1_478_623_840,
        memoryRequirementBytes: 1_900_000_000,
      }),
      // Fara (Microsoft)
      // Fara1.5-4B - Microsoft Qwen3.5-VL computer-use agent VLM (~3300MB total)
      // Uses multi-file download: main model + mmproj vision projector.
      registerModel({
        id: 'fara1.5-4b-q4_k_m',
        name: 'Fara1.5 4B Computer-Use Agent Q4_K_M',
        files: [
          {
            url: 'https://huggingface.co/runanywhere/Fara1.5-4B-GGUF/resolve/main/Fara1.5-4B-Q4_K_M.gguf',
            filename: 'Fara1.5-4B-Q4_K_M.gguf',
            required: true,
          },
          {
            url: 'https://huggingface.co/runanywhere/Fara1.5-4B-GGUF/resolve/main/mmproj-Fara1.5-4B-f16.gguf',
            filename: 'mmproj-Fara1.5-4B-f16.gguf',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_LLAMA_CPP,
        category: ModelCategory.MODEL_CATEGORY_MULTIMODAL,
        // Approximate total: primary Q4_K_M text model + f16 mmproj projector.
        memoryRequirementBytes: 3_300_000_000,
        // Declares the model drivable through `RunAnywhere.cua`.
        cuaProfile: RunAnywhere.cua.faraProfile,
      }),
    ]);
  }

  // =========================================================================
  // STT (Sherpa-ONNX)
  // =========================================================================
  if (onnxRegistered) {
    await Promise.all([
      // Whisper (OpenAI)
      // Sherpa-ONNX speech models — served by the Sherpa engine plugin
      registerModel({
        id: 'sherpa-onnx-whisper-tiny.en',
        name: 'Sherpa Whisper Tiny (ONNX)',
        archiveUrl: 'https://github.com/RunanywhereAI/sherpa-onnx/releases/download/runanywhere-models-v1/sherpa-onnx-whisper-tiny.en.tar.gz',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
        category: ModelCategory.MODEL_CATEGORY_SPEECH_RECOGNITION,
        memoryRequirementBytes: 75_000_000,
      }),
    ]);
  }

  // =========================================================================
  // TTS (Sherpa-ONNX Piper VITS)
  // =========================================================================
  if (onnxRegistered) {
    await Promise.all([
      // Piper VITS (rhasspy)
      registerModel({
        id: 'vits-piper-en_US-lessac-medium',
        name: 'Piper TTS (US English - Medium)',
        archiveUrl: 'https://github.com/RunanywhereAI/sherpa-onnx/releases/download/runanywhere-models-v1/vits-piper-en_US-lessac-medium.tar.gz',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
        category: ModelCategory.MODEL_CATEGORY_SPEECH_SYNTHESIS,
        memoryRequirementBytes: 65_000_000,
      }),
      registerModel({
        id: 'vits-piper-en_GB-alba-medium',
        name: 'Piper TTS (British English)',
        archiveUrl: 'https://github.com/RunanywhereAI/sherpa-onnx/releases/download/runanywhere-models-v1/vits-piper-en_GB-alba-medium.tar.gz',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
        category: ModelCategory.MODEL_CATEGORY_SPEECH_SYNTHESIS,
        memoryRequirementBytes: 65_000_000,
      }),
      // Supertone (Supertonic TTS)
      // Supertone/supertonic-3 ships fp32 ONNX weights that sherpa-onnx's Supertonic
      // provider cannot load directly — it expects INT8-quantized *.int8.onnx weights
      // plus a converted voice.bin/unicode_indexer.bin. This row points at
      // csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11, the pre-converted
      // export sherpa-onnx's own examples use, pinned to its exact commit. sherpa-onnx
      // added Supertonic 3 support in v1.13.2, which the pins in core/VERSIONS satisfy.
      registerModel({
        id: 'sherpa-supertonic-3-tts-int8',
        name: 'Supertonic 3 TTS INT8 (Sherpa-ONNX)',
        files: [
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/duration_predictor.int8.onnx',
            filename: 'duration_predictor.int8.onnx',
            required: true,
          },
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/text_encoder.int8.onnx',
            filename: 'text_encoder.int8.onnx',
            required: true,
          },
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/vector_estimator.int8.onnx',
            filename: 'vector_estimator.int8.onnx',
            required: true,
          },
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/vocoder.int8.onnx',
            filename: 'vocoder.int8.onnx',
            required: true,
          },
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/tts.json',
            filename: 'tts.json',
            required: true,
          },
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/unicode_indexer.bin',
            filename: 'unicode_indexer.bin',
            required: true,
          },
          {
            url: 'https://huggingface.co/csukuangfj2/sherpa-onnx-supertonic-3-tts-int8-2026-05-11/resolve/cca5a0e6c96e1d2c720986bf7e75fcc81dee3ae4/voice.bin',
            filename: 'voice.bin',
            required: true,
          },
        ],
        framework: InferenceFramework.INFERENCE_FRAMEWORK_SHERPA,
        category: ModelCategory.MODEL_CATEGORY_SPEECH_SYNTHESIS,
        // Sum of file Content-Lengths.
        downloadSizeBytes: 145_295_768,
      }),
    ]);
  }

  // =========================================================================
  // VAD (Silero, ONNX)
  // =========================================================================
  if (onnxRegistered) {
    // Silero VAD — one-per-modality minimum for voice-agent parity with
    // iOS. Small .onnx file served directly from the upstream repo.
    await registerModel({
      id: 'silero-vad',
      name: 'Silero VAD',
      url: 'https://github.com/snakers4/silero-vad/raw/master/src/silero_vad/data/silero_vad.onnx',
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      category: ModelCategory.MODEL_CATEGORY_VOICE_ACTIVITY_DETECTION,
      // Actual silero_vad.onnx Content-Length for catalog display/storage
      // planning; the SDK keeps downloadSizeBytes separate.
      memoryRequirementBytes: 2_327_524,
    });
  }

  // =========================================================================
  // Embeddings (ONNX)
  // =========================================================================
  if (onnxRegistered) {
    // MiniLM (sentence-transformers)
    // Embedding model for RAG (multi-file: model.onnx + vocab.txt co-located)
    // Identical to iOS: RunAnywhere.registerMultiFileModel(id:name:files:framework:modality:memoryRequirement:)
    await registerModel({
      id: 'all-minilm-l6-v2',
      name: 'All MiniLM L6 v2 (Embedding)',
      files: [
        {
          url: 'https://huggingface.co/Xenova/all-MiniLM-L6-v2/resolve/main/onnx/model.onnx',
          filename: 'model.onnx',
          required: true,
        },
        {
          url: 'https://huggingface.co/Xenova/all-MiniLM-L6-v2/resolve/main/vocab.txt',
          filename: 'vocab.txt',
          required: true,
        },
      ],
      framework: InferenceFramework.INFERENCE_FRAMEWORK_ONNX,
      category: ModelCategory.MODEL_CATEGORY_EMBEDDING,
      // Sum of file Content-Lengths: model.onnx (90 MB) + vocab.txt (232 KB).
      memoryRequirementBytes: 90_619_114,
    });
  }

  // =========================================================================
  // LoRA adapters — mirrors iOS registerLoraAdapters() / Android seedLora.
  // =========================================================================
  if (llamaRegistered) {
    await registerLoraAdapters();
  }

  // =========================================================================
  // Diffusion (CoreML / Apple platform backend) — image generation
  // Apple-only: the DIFFUSION primitive is served exclusively by the CoreML
  // Stable-Diffusion backend, so register only on iOS/macOS. Mirrors the
  // built-in commons diffusion registry entry
  // (diffusion_model_registry.cpp MODEL_SD15_COREML). registerModel is safe to
  // re-run — commons merges runtime fields on re-registration. Wrapped so a
  // registration hiccup never blocks the rest of catalog bootstrap.
  // =========================================================================
  if (Platform.OS === 'ios' || Platform.OS === 'macos') {
    try {
      await registerModel({
        id: 'stable-diffusion-v1-5-coreml',
        name: 'Stable Diffusion 1.5',
        url: 'https://huggingface.co/apple/coreml-stable-diffusion-v1-5-palettized',
        framework: InferenceFramework.INFERENCE_FRAMEWORK_COREML,
        category: ModelCategory.MODEL_CATEGORY_IMAGE_GENERATION,
        memoryRequirementBytes: 1_200_000_000,
      });
    } catch (error) {
      logDiagnostic(
        `[App] Skipping CoreML diffusion model registration: ${String(error)}`
      );
    }
  }

  // =========================================================================
  // QHexRT (Hexagon NPU) examples — app-owned logical or pinned references
  // =========================================================================
  qhexrtBackendRegistered = qhexrtRegistered;
  const npuCapability = await npuCatalogCapability();
  if (npuCapability) {
    const result = await registerNpuBundles(npuCapability);
    publishNpuCatalogAcceptance(result.registeredIds);
  } else {
    publishNpuCatalogAcceptance([]);
    logDiagnostic(
      '[App] Skipping QHexRT catalog - native backend/device unsupported'
    );
  }

  logDiagnostic('[App] All models registered');
}

async function registerLoraAdapters(): Promise<void> {
  const id = 'abliterated-lora';
  const name = 'Abliterated LoRA (F16)';
  try {
    // `LoraAdapterCatalogEntry` no longer carries url/filename/size/
    // description metadata (idl/lora_options.proto: "everything generic
    // about the artifact ... lives on the ModelInfo record for this
    // adapter") — register the catalog entry (compatibility/scale only)
    // and the downloadable artifact (url/size) separately.
    await RunAnywhere.lora.catalog.register(
      LoraAdapterCatalogEntry.fromPartial({
        id,
        name,
        compatibleModels: ['qwen2.5-0.5b-instruct-q6_k'],
        defaultScale: 1.0,
      })
    );
    await registerLoraArtifact({
      catalogEntryId: id,
      name,
      url: 'https://huggingface.co/Void2377/qwen-lora-gguf/resolve/main/qwen2.5-0.5b-abliterated-lora-f16.gguf',
      sizeBytes: 17_620_224,
    });
  } catch (error) {
    logDiagnostic(`[App] Failed to register LoRA adapter: ${String(error)}`);
  }
}

type NpuSeedResult = Readonly<{
  registeredIds: ReadonlySet<string>;
  registered: number;
  failed: number;
}>;

/**
 * Return the supported device capability only while the QHexRT backend is ready.
 * Missing registration or a failed optional-backend probe yields null so catalog
 * seeding can skip NPU rows without aborting the other backend catalogs.
 */
async function npuCatalogCapability(): Promise<NpuCapability | null> {
  if (!qhexrtBackendRegistered) return null;

  try {
    const [registered, capability] = await Promise.all([
      QHexRT.isRegistered(),
      QHexRT.probeNpu(),
    ]);
    return registered && capability.supported ? capability : null;
  } catch (error) {
    logDiagnostic(`[App] QHexRT readiness check failed: ${String(error)}`);
    return null;
  }
}

/** Register app-selected dedicated HNPU artifact URLs through the core SDK. */
async function registerNpuBundles(
  capability: NpuCapability
): Promise<NpuSeedResult> {
  const registeredIds = new Set<string>();
  let registered = 0;
  let failed = 0;
  let skipped = 0;

  for (const bundle of NPU_BUNDLES) {
    if (!isNpuBundleEligible(bundle, capability)) {
      skipped += 1;
      continue;
    }
    try {
      const saved = await RunAnywhere.models.register(
        toNpuModelRegistration(bundle)
      );
      registered += 1;
      registeredIds.add(saved.id);
    } catch (error) {
      if (isMissingNpuManifest(error)) {
        skipped += 1;
        logDiagnostic(
          `[App] Skipping NPU bundle ${bundle.id}: ${String(error)}`
        );
      } else {
        failed += 1;
        logDiagnostic(
          `[App] Failed to register NPU bundle ${bundle.id}: ${String(error)}`
        );
      }
    }
  }

  logDiagnostic(
    `[App] QHexRT examples registered: ok=${registered} failed=${failed} skipped=${skipped}`
  );
  return {
    registeredIds,
    registered,
    failed,
  };
}

/**
 * Re-register the app's explicit QHexRT URLs after token/config changes. A
 * generic registry refresh is only meaningful when QHexRT is registered on a
 * supported device.
 */
export async function refreshNpuCatalog(): Promise<boolean> {
  const capability = await npuCatalogCapability();
  if (!capability) {
    publishNpuCatalogAcceptance([]);
    logDiagnostic(
      '[App] Skipping QHexRT catalog refresh - native backend/device unsupported'
    );
    return false;
  }

  const result = await registerNpuBundles(capability);
  // Publish after re-seeding so retained pickers reload a completed catalog
  // snapshot rather than observing an intermediate registration pass.
  publishNpuCatalogAcceptance(result.registeredIds);
  logDiagnostic(
    `[App] QHexRT catalog refresh completed: rows=${result.registered}`
  );
  return result.registered > 0;
}

/**
 * Identify the typed native not-found error used to skip unavailable manifests.
 * Authentication, network, and untyped failures remain registration failures.
 */
function isMissingNpuManifest(error: unknown): boolean {
  return error instanceof SDKException && error.cAbiCode === RAC_ERROR_NOT_FOUND;
}

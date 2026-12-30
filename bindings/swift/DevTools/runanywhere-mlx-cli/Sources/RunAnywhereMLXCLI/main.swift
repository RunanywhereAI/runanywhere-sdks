import Foundation
import Darwin
import MLXRuntime
import RunAnywhere

private struct CatalogFile {
    let url: String
    let filename: String
    let isRequired: Bool
    let sizeBytes: Int64?

    init(
        _ url: String,
        _ filename: String,
        required: Bool = true,
        sizeBytes: Int64? = nil
    ) {
        self.url = url
        self.filename = filename
        self.isRequired = required
        self.sizeBytes = sizeBytes
    }
}

private struct CatalogEntry {
    let id: String
    let alias: String
    let name: String
    let category: ModelCategory
    let framework: InferenceFramework
    let files: [CatalogFile]
    let memoryRequirement: Int64
    let contextLength: Int?
    let supportsThinking: Bool
}

private enum MLXCatalog {
    private static let maplePreviewBaseURL =
        "https://huggingface.co/deepgrove/maple-preview-2bit-mlx/resolve/d0a7314d6bf14c880201b599d7a701cfbc8717e6"

    static let maplePreview = CatalogEntry(
        id: "mlx-maple-preview-2bit",
        alias: "mlx-maple-preview",
        name: "DeepGrove Maple Preview 2-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init(
                "\(maplePreviewBaseURL)/added_tokens.json",
                "added_tokens.json",
                sizeBytes: 707
            ),
            .init(
                "\(maplePreviewBaseURL)/chat_template.jinja",
                "chat_template.jinja",
                sizeBytes: 3_292
            ),
            .init("\(maplePreviewBaseURL)/config.json", "config.json", sizeBytes: 2_710),
            .init("\(maplePreviewBaseURL)/merges.txt", "merges.txt", sizeBytes: 1_671_853),
            .init(
                "\(maplePreviewBaseURL)/model-00001-of-00003.safetensors",
                "model-00001-of-00003.safetensors",
                sizeBytes: 2_162_084_350
            ),
            .init(
                "\(maplePreviewBaseURL)/model-00002-of-00003.safetensors",
                "model-00002-of-00003.safetensors",
                sizeBytes: 2_187_444_586
            ),
            .init(
                "\(maplePreviewBaseURL)/model-00003-of-00003.safetensors",
                "model-00003-of-00003.safetensors",
                sizeBytes: 958_711_742
            ),
            .init(
                "\(maplePreviewBaseURL)/model-flashhead.safetensors",
                "model-flashhead.safetensors",
                sizeBytes: 6_087_456
            ),
            .init(
                "\(maplePreviewBaseURL)/model.safetensors.index.json",
                "model.safetensors.index.json",
                sizeBytes: 40_054
            ),
            .init(
                "\(maplePreviewBaseURL)/special_tokens_map.json",
                "special_tokens_map.json",
                sizeBytes: 613
            ),
            .init("\(maplePreviewBaseURL)/tokenizer.json", "tokenizer.json", sizeBytes: 11_422_654),
            .init(
                "\(maplePreviewBaseURL)/tokenizer_config.json",
                "tokenizer_config.json",
                sizeBytes: 5_432
            ),
            .init("\(maplePreviewBaseURL)/vocab.json", "vocab.json", sizeBytes: 2_776_833),
        ],
        memoryRequirement: 5_330_252_282,
        contextLength: 128_000,
        supportsThinking: true
    )

    private static let bonsai17BBaseURL =
        "https://huggingface.co/prism-ml/Bonsai-1.7B-mlx-1bit/resolve/fac480d016cf265838ad087f9f3f2abac4a2c1a5"

    static let bonsai17B = CatalogEntry(
        id: "mlx-bonsai-1.7b-1bit",
        alias: "mlx-bonsai-1.7b",
        name: "PrismML Bonsai 1.7B 1-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init("\(bonsai17BBaseURL)/added_tokens.json", "added_tokens.json", sizeBytes: 707),
            .init("\(bonsai17BBaseURL)/chat_template.jinja", "chat_template.jinja", sizeBytes: 4_063),
            .init("\(bonsai17BBaseURL)/config.json", "config.json", sizeBytes: 2_939),
            .init("\(bonsai17BBaseURL)/generation_config.json", "generation_config.json", sizeBytes: 313),
            .init("\(bonsai17BBaseURL)/merges.txt", "merges.txt", sizeBytes: 1_671_853),
            .init("\(bonsai17BBaseURL)/model.safetensors", "model.safetensors", sizeBytes: 269_060_904),
            .init("\(bonsai17BBaseURL)/model.safetensors.index.json", "model.safetensors.index.json", sizeBytes: 49_731),
            .init("\(bonsai17BBaseURL)/special_tokens_map.json", "special_tokens_map.json", sizeBytes: 613),
            .init("\(bonsai17BBaseURL)/tokenizer.json", "tokenizer.json", sizeBytes: 11_422_650),
            .init("\(bonsai17BBaseURL)/tokenizer_config.json", "tokenizer_config.json", sizeBytes: 348),
            .init("\(bonsai17BBaseURL)/vocab.json", "vocab.json", sizeBytes: 2_776_833),
        ],
        memoryRequirement: 284_990_954,
        contextLength: 4_096,
        supportsThinking: true
    )

    private static let ternaryBonsai17BBaseURL =
        "https://huggingface.co/prism-ml/Ternary-Bonsai-1.7B-mlx-2bit/resolve/5f3e306330f636cfc6c6241b4850fae6711c5985"

    static let ternaryBonsai17B = CatalogEntry(
        id: "mlx-ternary-bonsai-1.7b-2bit",
        alias: "mlx-ternary-bonsai-1.7b",
        name: "PrismML Ternary-Bonsai 1.7B 2-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init("\(ternaryBonsai17BBaseURL)/chat_template.jinja", "chat_template.jinja", sizeBytes: 4_063),
            .init("\(ternaryBonsai17BBaseURL)/config.json", "config.json", sizeBytes: 2_939),
            .init("\(ternaryBonsai17BBaseURL)/model.safetensors", "model.safetensors", sizeBytes: 484_049_216),
            .init("\(ternaryBonsai17BBaseURL)/model.safetensors.index.json", "model.safetensors.index.json", sizeBytes: 49_731),
            .init("\(ternaryBonsai17BBaseURL)/tokenizer.json", "tokenizer.json", sizeBytes: 11_422_650),
            .init("\(ternaryBonsai17BBaseURL)/tokenizer_config.json", "tokenizer_config.json", sizeBytes: 348),
        ],
        memoryRequirement: 495_528_947,
        contextLength: 4_096,
        supportsThinking: true
    )

    static let qwen3LLM = CatalogEntry(
        id: "mlx-qwen3-0.6b-4bit",
        alias: "mlx-qwen3",
        name: "Qwen3 0.6B 4-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/added_tokens.json", "added_tokens.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-0.6B-4bit/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 351_383_618,
        contextLength: 4_096,
        supportsThinking: true
    )

    private static let nemotronNano8BBaseURL =
        "https://huggingface.co/bourn23/nvidia-llama-3.1-nemotron-nano-8b-v1-mlx-4bit/resolve/00378e66048eadf358aad0f66c09e5c3750f8243"

    static let nemotronNano8BLLM = CatalogEntry(
        id: "mlx-llama-3.1-nemotron-nano-8b-v1-4bit",
        alias: "mlx-nemotron-nano",
        name: "NVIDIA Llama 3.1 Nemotron Nano 8B 4-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init(
                "\(nemotronNano8BBaseURL)/chat_template.jinja",
                "chat_template.jinja",
                sizeBytes: 2_004
            ),
            .init("\(nemotronNano8BBaseURL)/config.json", "config.json", sizeBytes: 1_170),
            .init(
                "\(nemotronNano8BBaseURL)/generation_config.json",
                "generation_config.json",
                sizeBytes: 185
            ),
            .init(
                "\(nemotronNano8BBaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 4_517_489_554
            ),
            .init(
                "\(nemotronNano8BBaseURL)/model.safetensors.index.json",
                "model.safetensors.index.json",
                sizeBytes: 52_421
            ),
            .init(
                "\(nemotronNano8BBaseURL)/special_tokens_map.json",
                "special_tokens_map.json",
                sizeBytes: 296
            ),
            .init(
                "\(nemotronNano8BBaseURL)/tokenizer.json",
                "tokenizer.json",
                sizeBytes: 17_209_920
            ),
            .init(
                "\(nemotronNano8BBaseURL)/tokenizer_config.json",
                "tokenizer_config.json",
                sizeBytes: 50_525
            ),
        ],
        memoryRequirement: 4_534_806_075,
        contextLength: 131_072,
        supportsThinking: false
    )

    private static let nemotronMini4BBaseURL =
        "https://huggingface.co/mlx-community/Nemotron-Mini-4B-Instruct-4bit-mlx/resolve/b5784198153d2d71afcc97d4cc38c049abced8cd"

    static let nemotronMini4BLLM = CatalogEntry(
        id: "mlx-nemotron-mini-4b-instruct-4bit",
        alias: "mlx-nemotron-mini",
        name: "NVIDIA Nemotron Mini 4B Instruct 4-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init(
                "\(nemotronMini4BBaseURL)/chat_template.jinja",
                "chat_template.jinja",
                sizeBytes: 876
            ),
            .init("\(nemotronMini4BBaseURL)/config.json", "config.json", sizeBytes: 849),
            .init(
                "\(nemotronMini4BBaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 2_357_816_399
            ),
            .init(
                "\(nemotronMini4BBaseURL)/model.safetensors.index.json",
                "model.safetensors.index.json",
                sizeBytes: 50_559
            ),
            .init(
                "\(nemotronMini4BBaseURL)/tokenizer.json",
                "tokenizer.json",
                sizeBytes: 34_810_091
            ),
            .init(
                "\(nemotronMini4BBaseURL)/tokenizer_config.json",
                "tokenizer_config.json",
                sizeBytes: 329
            ),
        ],
        memoryRequirement: 2_392_679_103,
        contextLength: 4_096,
        supportsThinking: false
    )

    static let llamaLLM = CatalogEntry(
        id: "mlx-llama-3.2-1b-instruct-4bit",
        alias: "mlx-llama3.2",
        name: "Llama 3.2 1B Instruct 4-bit (MLX)",
        category: .language,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Llama-3.2-1B-Instruct-4bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Llama-3.2-1B-Instruct-4bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Llama-3.2-1B-Instruct-4bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Llama-3.2-1B-Instruct-4bit/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/Llama-3.2-1B-Instruct-4bit/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/Llama-3.2-1B-Instruct-4bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
        ],
        memoryRequirement: 712_575_975,
        contextLength: nil,
        supportsThinking: false
    )

    static let qwen2VLM = CatalogEntry(
        id: "mlx-qwen2-vl-2b-instruct-4bit",
        alias: "mlx-qwen2-vl",
        name: "Qwen2-VL 2B Instruct 4-bit (MLX)",
        category: .multimodal,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/added_tokens.json", "added_tokens.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/chat_template.json", "chat_template.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/preprocessor_config.json", "preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen2-VL-2B-Instruct-4bit/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 1_261_853_827,
        contextLength: 2_048,
        supportsThinking: false
    )

    // Microsoft Fara1.5-4B (Qwen3.5-VL computer-use agent), our MLX 4-bit
    // conversion hosted at huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit.
    static let fara15 = CatalogEntry(
        id: "mlx-fara1.5-4b",
        alias: "fara",
        name: "Fara1.5 4B Computer-Use Agent 4-bit (MLX)",
        category: .multimodal,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/vocab.json", "vocab.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/preprocessor_config.json", "preprocessor_config.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/processor_config.json", "processor_config.json"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/chat_template.jinja", "chat_template.jinja"),
            .init("https://huggingface.co/runanywhere/Fara1.5-4B-mlx-4bit/resolve/main/generation_config.json", "generation_config.json"),
        ],
        memoryRequirement: 4_000_000_000,
        contextLength: 4_096,
        supportsThinking: false
    )

    private static let museGlimmerBaseURL =
        "https://huggingface.co/lmstudio-community/Muse-Glimmer-1.5-30B-MLX-4bit/resolve/1b47fc5b30bc9a64650fb3ac3ee30451957fdca4"

    static let museGlimmer = CatalogEntry(
        id: "mlx-muse-glimmer-1.5-30b-4bit",
        alias: "mlx-muse",
        name: "Muse Glimmer 1.5 30B 4-bit (MLX)",
        category: .multimodal,
        framework: .mlx,
        files: [
            .init("\(museGlimmerBaseURL)/chat_template.jinja", "chat_template.jinja", sizeBytes: 17_034),
            .init("\(museGlimmerBaseURL)/config.json", "config.json", sizeBytes: 216_810),
            .init("\(museGlimmerBaseURL)/generation_config.json", "generation_config.json", sizeBytes: 178),
            .init("\(museGlimmerBaseURL)/model-00001-of-00004.safetensors", "model-00001-of-00004.safetensors", sizeBytes: 5_323_832_600),
            .init("\(museGlimmerBaseURL)/model-00002-of-00004.safetensors", "model-00002-of-00004.safetensors", sizeBytes: 5_321_452_104),
            .init("\(museGlimmerBaseURL)/model-00003-of-00004.safetensors", "model-00003-of-00004.safetensors", sizeBytes: 5_368_168_432),
            .init("\(museGlimmerBaseURL)/model-00004-of-00004.safetensors", "model-00004-of-00004.safetensors", sizeBytes: 1_362_790_488),
            .init("\(museGlimmerBaseURL)/model.safetensors.index.json", "model.safetensors.index.json", sizeBytes: 258_536),
            .init("\(museGlimmerBaseURL)/processor_config.json", "processor_config.json", sizeBytes: 1_119),
            .init("\(museGlimmerBaseURL)/tokenizer.json", "tokenizer.json", sizeBytes: 28_129_897),
            .init("\(museGlimmerBaseURL)/tokenizer_config.json", "tokenizer_config.json", sizeBytes: 79_967),
        ],
        memoryRequirement: 19_145_441_881,
        contextLength: 8_192,
        supportsThinking: false
    )

    static let fastVLM = CatalogEntry(
        id: "mlx-fastvlm-0.5b-bf16",
        alias: "mlx-fastvlm",
        name: "FastVLM 0.5B bf16 (MLX)",
        category: .multimodal,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/added_tokens.json", "added_tokens.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/chat_template.jinja", "chat_template.jinja"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/llava_qwen.py", "llava_qwen.py", required: false),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/preprocessor_config.json", "preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/processing_fastvlm.py", "processing_fastvlm.py", required: false),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/processor_config.json", "processor_config.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/FastVLM-0.5B-bf16/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 1_256_926_974,
        contextLength: 2_048,
        supportsThinking: false
    )

    static let qwen3Embedding = CatalogEntry(
        id: "mlx-qwen3-embedding-0.6b-4bit-dwq",
        alias: "mlx-qwen3-embed",
        name: "Qwen3 Embedding 0.6B 4-bit DWQ (MLX)",
        category: .embedding,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/added_tokens.json", "added_tokens.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/chat_template.jinja", "chat_template.jinja"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/generation_config.json", "generation_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-Embedding-0.6B-4bit-DWQ/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 351_230_811,
        contextLength: nil,
        supportsThinking: false
    )

    // Keep the speech catalog aligned with the verified MLX bundles we can
    // load through this CLI today. Do not add repo-style Kitten / legacy
    // Whisper entries here until they are validated against the current
    // MLXAudioSTT / MLXAudioTTS loaders.
    static let qwen3ASR = CatalogEntry(
        id: "mlx-qwen3-asr-0.6b-8bit",
        alias: "mlx-qwen3-asr",
        name: "Qwen3-ASR 0.6B 8-bit (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/chat_template.json", "chat_template.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/generation_config.json", "generation_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/preprocessor_config.json", "preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-ASR-0.6B-8bit/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 1_010_773_761,
        contextLength: nil,
        supportsThinking: false
    )

    static let glmASR = CatalogEntry(
        id: "mlx-glm-asr-nano-2512-4bit",
        alias: "mlx-glm-asr",
        name: "GLM-ASR Nano 2512 4-bit (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/configuration_glmasr.py", "configuration_glmasr.py", required: false),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/inference.py", "inference.py", required: false),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/modeling_audio.py", "modeling_audio.py", required: false),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/modeling_glmasr.py", "modeling_glmasr.py", required: false),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/GLM-ASR-Nano-2512-4bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
        ],
        memoryRequirement: 1_288_437_789,
        contextLength: nil,
        supportsThinking: false
    )

    private static let parakeetCTC11BBaseURL =
        "https://huggingface.co/mlx-community/parakeet-ctc-1.1b/resolve/295d0c0557aef0c445db79b3d09c9a94a69ffeaf"

    static let parakeetCTC11B = CatalogEntry(
        id: "mlx-parakeet-ctc-1.1b",
        alias: "mlx-parakeet-ctc",
        name: "NVIDIA Parakeet CTC 1.1B (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("\(parakeetCTC11BBaseURL)/config.json", "config.json", sizeBytes: 22_393),
            .init(
                "\(parakeetCTC11BBaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 4_250_695_964
            ),
        ],
        memoryRequirement: 4_250_718_357,
        contextLength: nil,
        supportsThinking: false
    )

    private static let parakeetTDTV2BaseURL =
        "https://huggingface.co/mlx-community/parakeet-tdt-0.6b-v2/resolve/8ae155301e23d820d82aa60d24817c900e69e487"

    static let parakeetTDTV2 = CatalogEntry(
        id: "mlx-parakeet-tdt-0.6b-v2",
        alias: "mlx-parakeet-tdt-v2",
        name: "NVIDIA Parakeet TDT 0.6B v2 (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("\(parakeetTDTV2BaseURL)/config.json", "config.json", sizeBytes: 36_176),
            .init(
                "\(parakeetTDTV2BaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 2_471_559_904
            ),
        ],
        memoryRequirement: 2_471_596_080,
        contextLength: nil,
        supportsThinking: false
    )

    private static let parakeetTDTV3BaseURL =
        "https://huggingface.co/mlx-community/parakeet-tdt-0.6b-v3/resolve/ed2b7e8c15f9aaa0b5772e2efb986255eaef7e15"

    static let parakeetTDTV3 = CatalogEntry(
        id: "mlx-parakeet-tdt-0.6b-v3",
        alias: "mlx-parakeet-tdt-v3",
        name: "NVIDIA Parakeet TDT 0.6B v3 (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("\(parakeetTDTV3BaseURL)/config.json", "config.json", sizeBytes: 244_093),
            .init(
                "\(parakeetTDTV3BaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 2_508_288_736
            ),
        ],
        memoryRequirement: 2_508_532_829,
        contextLength: nil,
        supportsThinking: false
    )

    private static let parakeetRNNT11BBaseURL =
        "https://huggingface.co/mlx-community/parakeet-rnnt-1.1b/resolve/7f399a0d3442123deae9194e71f5c984b2879efa"

    static let parakeetRNNT11B = CatalogEntry(
        id: "mlx-parakeet-rnnt-1.1b",
        alias: "mlx-parakeet-rnnt",
        name: "NVIDIA Parakeet RNNT 1.1B (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("\(parakeetRNNT11BBaseURL)/config.json", "config.json", sizeBytes: 37_318),
            .init(
                "\(parakeetRNNT11BBaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 4_282_246_596
            ),
        ],
        memoryRequirement: 4_282_283_914,
        contextLength: nil,
        supportsThinking: false
    )

    private static let nemotronStreamingASRBaseURL =
        "https://huggingface.co/mlx-community/nemotron-3.5-asr-streaming-0.6b-8bit/resolve/7279359e4481b5e9e185a318bd618e429c6d86cd"

    static let nemotronStreamingASR = CatalogEntry(
        id: "mlx-nemotron-3.5-asr-streaming-0.6b-8bit",
        alias: "mlx-nemotron-asr",
        name: "NVIDIA Nemotron 3.5 Streaming ASR 0.6B 8-bit (MLX)",
        category: .speechRecognition,
        framework: .mlx,
        files: [
            .init("\(nemotronStreamingASRBaseURL)/config.json", "config.json", sizeBytes: 159_605),
            .init(
                "\(nemotronStreamingASRBaseURL)/model.safetensors",
                "model.safetensors",
                sizeBytes: 755_598_923
            ),
        ],
        memoryRequirement: 755_758_528,
        contextLength: nil,
        supportsThinking: false
    )

    static let qwen3TTS = CatalogEntry(
        id: "mlx-qwen3-tts-12hz-0.6b-base-8bit",
        alias: "mlx-qwen3-tts",
        name: "Qwen3-TTS 12Hz 0.6B Base 8-bit (MLX)",
        category: .speechSynthesis,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/generation_config.json", "generation_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/preprocessor_config.json", "preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/speech_tokenizer/config.json", "speech_tokenizer/config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/speech_tokenizer/configuration.json", "speech_tokenizer/configuration.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/speech_tokenizer/model.safetensors", "speech_tokenizer/model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/speech_tokenizer/preprocessor_config.json", "speech_tokenizer/preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-8bit/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 1_991_299_138,
        contextLength: nil,
        supportsThinking: false
    )

    static let qwen3TTS4Bit = CatalogEntry(
        id: "mlx-qwen3-tts-12hz-0.6b-base-4bit",
        alias: "mlx-qwen3-tts-4bit",
        name: "Qwen3-TTS 12Hz 0.6B Base 4-bit (MLX)",
        category: .speechSynthesis,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/generation_config.json", "generation_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/merges.txt", "merges.txt"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/preprocessor_config.json", "preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/speech_tokenizer/config.json", "speech_tokenizer/config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/speech_tokenizer/configuration.json", "speech_tokenizer/configuration.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/speech_tokenizer/model.safetensors", "speech_tokenizer/model.safetensors"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/speech_tokenizer/preprocessor_config.json", "speech_tokenizer/preprocessor_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/Qwen3-TTS-12Hz-0.6B-Base-4bit/resolve/main/vocab.json", "vocab.json"),
        ],
        memoryRequirement: 1_711_328_624,
        contextLength: nil,
        supportsThinking: false
    )

    static let sopranoTTS = CatalogEntry(
        id: "mlx-soprano-1.1-80m-5bit",
        alias: "mlx-soprano",
        name: "Soprano 1.1 80M 5-bit (MLX)",
        category: .speechSynthesis,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/generation_config.json", "generation_config.json"),
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/Soprano-1.1-80M-5bit/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
        ],
        memoryRequirement: 82_220_814,
        contextLength: nil,
        supportsThinking: false
    )

    static let kokoroTTS = CatalogEntry(
        id: "mlx-kokoro-82m-6bit",
        alias: "mlx-kokoro",
        name: "Kokoro 82M 6-bit (MLX)",
        category: .speechSynthesis,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/Kokoro-82M-6bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/Kokoro-82M-6bit/resolve/main/kokoro-v1_0.safetensors", "kokoro-v1_0.safetensors"),
            .init("https://huggingface.co/mlx-community/Kokoro-82M-6bit/resolve/main/voices/af_heart.safetensors", "voices/af_heart.safetensors"),
        ],
        memoryRequirement: 309_640_166,
        contextLength: nil,
        supportsThinking: false
    )

    static let pocketTTS = CatalogEntry(
        id: "mlx-pocket-tts",
        alias: "mlx-pocket",
        name: "Pocket TTS (MLX)",
        category: .speechSynthesis,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/special_tokens_map.json", "special_tokens_map.json"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/tokenizer.json", "tokenizer.json"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/tokenizer_config.json", "tokenizer_config.json"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/alba.safetensors", "embeddings/alba.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/azelma.safetensors", "embeddings/azelma.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/cosette.safetensors", "embeddings/cosette.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/eponine.safetensors", "embeddings/eponine.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/fantine.safetensors", "embeddings/fantine.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/javert.safetensors", "embeddings/javert.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/jean.safetensors", "embeddings/jean.safetensors"),
            .init("https://huggingface.co/mlx-community/pocket-tts/resolve/main/embeddings/marius.safetensors", "embeddings/marius.safetensors"),
        ],
        memoryRequirement: 420_000_000,
        contextLength: nil,
        supportsThinking: false
    )

    static let kittenTTS = CatalogEntry(
        id: "mlx-kitten-tts-nano-0.8-5bit",
        alias: "mlx-kitten",
        name: "Kitten TTS Nano 0.8 5-bit (MLX)",
        category: .speechSynthesis,
        framework: .mlx,
        files: [
            .init("https://huggingface.co/mlx-community/kitten-tts-nano-0.8-5bit/resolve/main/config.json", "config.json"),
            .init("https://huggingface.co/mlx-community/kitten-tts-nano-0.8-5bit/resolve/main/model.safetensors", "model.safetensors"),
            .init("https://huggingface.co/mlx-community/kitten-tts-nano-0.8-5bit/resolve/main/model.safetensors.index.json", "model.safetensors.index.json"),
            .init("https://huggingface.co/mlx-community/kitten-tts-nano-0.8/resolve/1a06939883365626208c9cd832133f36fbc6fe82/voices.safetensors", "voices.safetensors"),
        ],
        memoryRequirement: 120_000_000,
        contextLength: nil,
        supportsThinking: false
    )

    static let entries = [
        maplePreview,
        bonsai17B,
        ternaryBonsai17B,
        qwen3LLM,
        nemotronNano8BLLM,
        nemotronMini4BLLM,
        llamaLLM,
        fastVLM,
        qwen2VLM,
        fara15,
        museGlimmer,
        qwen3Embedding,
        qwen3ASR,
        glmASR,
        parakeetCTC11B,
        parakeetTDTV2,
        parakeetTDTV3,
        parakeetRNNT11B,
        nemotronStreamingASR,
        qwen3TTS,
        qwen3TTS4Bit,
        sopranoTTS,
        kokoroTTS,
        pocketTTS,
        kittenTTS,
    ]

    static func resolve(_ ref: String) -> CatalogEntry? {
        entries.first { $0.id == ref || $0.alias == ref }
    }
}

private enum CLIError: LocalizedError {
    case usage(String)
    case modelNotFound(String)
    case modelUnavailable(String)
    case invalidAudio(String)
    case missingMetalLibrary(String)

    var errorDescription: String? {
        switch self {
        case .usage(let message),
             .modelUnavailable(let message),
             .invalidAudio(let message),
             .missingMetalLibrary(let message):
            return message
        case .modelNotFound(let ref):
            return "Unknown MLX model '\(ref)'. Run `RunAnywhereMLXCLI list` to see supported refs."
        }
    }
}

@main
private struct RunAnywhereMLXCLI {
    static func main() async {
        do {
            var args = Array(CommandLine.arguments.dropFirst())
            if args.isEmpty || args.first == "help" || args.first == "--help" {
                printUsage()
                return
            }

            let command = args.removeFirst()
            if command == "modalities" {
                printModalities()
                return
            }

            try prepareMLXMetalLibrary()
            try configureDevSecureStore()
            try RunAnywhere.initialize(environment: .development)
            guard MLX.register(priority: 100) else {
                throw CLIError.modelUnavailable("MLX backend failed to register.")
            }
            // Background sessions and notifications need an app bundle, which a tool has not got.
            RunAnywhere.backgroundDownloadsEnabled = false
            RunAnywhere.setHfToken(ProcessInfo.processInfo.environment["HF_TOKEN"])
            await seedCatalog()

            switch command {
            case "list":
                try await listModels()
            case "pull", "download":
                try await requireArgument(args, command: command, usage: "<model>").withModel { entry in
                    _ = try await ensureDownloaded(entry)
                }
            case "load":
                try await requireArgument(args, command: command, usage: "<model>").withModel { entry in
                    let result = await load(entry)
                    printLoad(result)
                    if result.hasError { throw loadError(result, entry) }
                    await unload(entry)
                }
            case "run":
                try await runText(args)
            case "embed":
                try await runEmbedding(args)
            case "vlm":
                try await runVLM(args)
            case "cua":
                try await runCUA(args)
            case "stt":
                try await runSTT(args)
            case "tts":
                try await runTTS(args)
            default:
                throw CLIError.usage("Unknown command '\(command)'.")
            }
        } catch {
            FileHandle.standardError.write(Data("error: \(error.localizedDescription)\n".utf8))
            exit(1)
        }
    }
}

private func configureDevSecureStore() throws {
    let root = try FileManager.default.url(
        for: .applicationSupportDirectory,
        in: .userDomainMask,
        appropriateFor: nil,
        create: true
    )
    .appendingPathComponent("RunAnywhere/DevTools/MLXCLI/SecureStore", isDirectory: true)
    try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    setenv("RUNANYWHERE_SWIFT_SECURE_STORE", "file", 1)
    setenv("RUNANYWHERE_SWIFT_SECURE_STORE_DIR", root.path, 1)
    setenv("RUNANYWHERE_SWIFT_LOCAL_ONLY", "1", 1)
}

private extension String {
    @MainActor
    func withModel(_ body: (CatalogEntry) async throws -> Void) async throws {
        guard let entry = MLXCatalog.resolve(self) else { throw CLIError.modelNotFound(self) }
        try await body(entry)
    }
}

private func prepareMLXMetalLibrary() throws {
    let fileManager = FileManager.default
    let executableURL = URL(fileURLWithPath: CommandLine.arguments[0])
    let executableDirectory = executableURL.deletingLastPathComponent()
    let colocatedURL = executableDirectory.appendingPathComponent("mlx.metallib")

    if fileManager.fileExists(atPath: colocatedURL.path) {
        return
    }

    if let override = ProcessInfo.processInfo.environment["RUNANYWHERE_MLX_METALLIB"], !override.isEmpty {
        try fileManager.copyItem(at: URL(fileURLWithPath: override), to: colocatedURL)
        return
    }

    guard let sourceURL = newestXcodeMLXMetalLibrary() else {
        throw CLIError.missingMetalLibrary(
            "MLX Metal library is missing. Build the Swift macOS/iOS app once with xcodebuild, or set RUNANYWHERE_MLX_METALLIB to a default.metallib path."
        )
    }

    try fileManager.copyItem(at: sourceURL, to: colocatedURL)
}

private func newestXcodeMLXMetalLibrary() -> URL? {
    let fileManager = FileManager.default
    let derivedData = fileManager.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Developer/Xcode/DerivedData")
    guard let enumerator = fileManager.enumerator(
        at: derivedData,
        includingPropertiesForKeys: [.contentModificationDateKey, .isRegularFileKey],
        options: [.skipsHiddenFiles]
    ) else {
        return nil
    }

    var best: (url: URL, modified: Date, priority: Int)?
    for case let url as URL in enumerator {
        guard url.lastPathComponent == "default.metallib",
              url.path.contains("mlx-swift_Cmlx.bundle")
        else {
            continue
        }

        let values = try? url.resourceValues(forKeys: [.contentModificationDateKey, .isRegularFileKey])
        guard values?.isRegularFile == true else {
            continue
        }

        let priority = url.path.contains("/Build/Products/Debug/mlx-swift_Cmlx.bundle/")
            ? 1
            : 0
        let modified = values?.contentModificationDate ?? .distantPast
        if best == nil || priority > best!.priority || (priority == best!.priority && modified > best!.modified) {
            best = (url, modified, priority)
        }
    }
    return best?.url
}

private func printUsage() {
    print(
        """
        RunAnywhereMLXCLI

        Commands:
          list
          modalities
          pull <model>
          load <model>
          run <model> <prompt>
          embed <model> <text>
          vlm <model> <image-path> [prompt]
          stt <model> <pcm16-or-wav-path>
          tts <model> <text> [--voice <voice-id>] [--output <output.wav>]

        Smallest real MLX smoke test:
          RunAnywhereMLXCLI tts mlx-soprano "hello from mlx" --output /tmp/mlx-soprano.wav
        """
    )
}

private func printModalities() {
    let rows: [(String, String, String)] = [
        ("language", "mlx-qwen3", "LLM generate"),
        ("multimodal", "mlx-fastvlm", "VLM image + prompt"),
        ("embedding", "mlx-qwen3-embed", "text embeddings"),
        ("speechRecognition", "mlx-qwen3-asr", "16-bit mono PCM STT"),
        ("speechSynthesis", "mlx-soprano", "TTS float PCM"),
        ("voiceActivityDetection", "-", "unsupported by current MLX runtime"),
    ]
    for row in rows {
        print("\(row.0)\t\(row.1)\t\(row.2)")
    }
}

private func requireArgument(_ args: [String], command: String, usage: String) throws -> String {
    guard let first = args.first, !first.isEmpty else {
        throw CLIError.usage("Usage: RunAnywhereMLXCLI \(command) \(usage)")
    }
    return first
}

private func seedCatalog() async {
    for entry in MLXCatalog.entries {
        do {
            _ = try await RunAnywhere.registerModel(
                multiFile: descriptors(for: entry),
                id: entry.id,
                name: entry.name,
                framework: entry.framework,
                modality: entry.category,
                memoryRequirement: entry.memoryRequirement,
                contextLength: entry.contextLength,
                supportsThinking: entry.supportsThinking
            )
        } catch {
            print("warning: failed to register \(entry.id): \(error.localizedDescription)")
        }
    }
}

private func descriptors(for entry: CatalogEntry) -> [RAModelFileDescriptor] {
    entry.files.compactMap { file in
        guard let url = URL(string: file.url) else { return nil }
        var descriptor = RAModelFileDescriptor(url: url, filename: file.filename, isRequired: file.isRequired)
        descriptor.role = RunAnywhere.inferModelFileRole(filename: file.filename, modality: entry.category)
        if let sizeBytes = file.sizeBytes {
            descriptor.sizeBytes = sizeBytes
        }
        return descriptor
    }
}

private func listModels() async throws {
    let result = await RunAnywhere.listModels()
    guard !result.hasError else {
        throw CLIError.modelUnavailable(
            result.error.message.isEmpty ? "Model listing failed" : result.error.message)
    }

    let modelsByID = Dictionary(uniqueKeysWithValues: result.models.models.map { ($0.id, $0) })
    for entry in MLXCatalog.entries {
        let model = modelsByID[entry.id]
        let status = (model?.isDownloadedOnDisk ?? false) ? "downloaded" : "remote"
        print("\(entry.id)\t\(entry.alias)\t\(entry.category.wireString)\t\(status)\t\(entry.name)")
    }
}

private func modelInfo(for entry: CatalogEntry) async throws -> RAModelInfo {
    var request = RAModelGetRequest()
    request.modelID = entry.id
    let result = await RunAnywhere.getModel(request)
    guard result.found else { throw CLIError.modelUnavailable("Model \(entry.id) is not registered") }
    return result.model
}

@discardableResult
private func ensureDownloaded(_ entry: CatalogEntry) async throws -> RAModelInfo {
    let model = try await modelInfo(for: entry)
    if model.isDownloadedOnDisk {
        print("downloaded\t\(entry.id)\t\(model.localPath)")
        return model
    }

    print("downloading\t\(entry.id)\t\(entry.name)")
    let progress = try await RunAnywhere.downloadModel(model) { progress in
        let percent = Int(progress.overallProgress * 100)
        let file = progress.currentFileName.isEmpty ? "-" : progress.currentFileName
        print("progress\t\(percent)%\t\(progress.bytesDownloaded)/\(progress.totalBytes)\t\(file)")
    }
    print("downloaded\t\(entry.id)\t\(progress.localPath)")
    return try await modelInfo(for: entry)
}

private func load(_ entry: CatalogEntry) async -> RAModelLoadResult {
    var request = RAModelLoadRequest()
    request.modelID = entry.id
    request.category = entry.category
    request.framework = entry.framework
    request.forceReload = false
    request.validateAvailability = true
    return await RunAnywhere.loadModel(request)
}

private func printLoad(_ result: RAModelLoadResult) {
    if result.hasError {
        print("load-failed\t\(result.modelID)\t\(result.error.message)")
    } else {
        print("loaded\t\(result.modelID)\t\(result.category.wireString)\t\(result.framework.wireString)\t\(result.resolvedPath)")
    }
}

private func ensureReady(_ entry: CatalogEntry) async throws {
    _ = try await ensureDownloaded(entry)
    let result = await load(entry)
    printLoad(result)
    if result.hasError { throw loadError(result, entry) }
}

/// Names the model when the SDK gives no message, so a failure is never blank.
private func loadError(_ result: RAModelLoadResult, _ entry: CatalogEntry) -> CLIError {
    .modelUnavailable(
        result.error.message.isEmpty ? "Unable to load \(entry.id)" : result.error.message)
}

private func unload(_ entry: CatalogEntry) async {
    var request = RAModelUnloadRequest()
    request.modelID = entry.id
    request.category = entry.category
    request.framework = entry.framework
    let result = await RunAnywhere.unloadModel(request)
    if result.hasError {
        print("unload-failed\t\(entry.id)\t\(result.error.message)")
    } else {
        print("unloaded\t\(entry.id)")
    }
}

private func withReadyModel<T>(
    _ entry: CatalogEntry,
    operation: () async throws -> T
) async throws -> T {
    try await ensureReady(entry)
    do {
        let result = try await operation()
        await unload(entry)
        return result
    } catch {
        await unload(entry)
        throw error
    }
}

private func runText(_ args: [String]) async throws {
    guard args.count >= 2 else { throw CLIError.usage("Usage: RunAnywhereMLXCLI run <model> <prompt>") }
    guard let entry = MLXCatalog.resolve(args[0]) else { throw CLIError.modelNotFound(args[0]) }
    try await withReadyModel(entry) {
        var options = LlmOptions()
        options.model = entry.id
        options.maxOutputTokens = 64
        options.temperature = 0.2
        options.reasoning = ReasoningOptions(mode: .off)
        let prompt = args.dropFirst().joined(separator: " ")
        let result = try await RunAnywhere.llm.generate(prompt: prompt, options: options)
        print("text\t\(result.text)")
        print("tokens\t\(result.outputTokens)\ttps\t\(String(format: "%.2f", result.tokensPerSecond))")
    }
}

private func runEmbedding(_ args: [String]) async throws {
    guard args.count >= 2 else { throw CLIError.usage("Usage: RunAnywhereMLXCLI embed <model> <text>") }
    guard let entry = MLXCatalog.resolve(args[0]) else { throw CLIError.modelNotFound(args[0]) }
    try await withReadyModel(entry) {
        let result = try await RunAnywhere.embeddings.embed(
            args.dropFirst().joined(separator: " "),
            modelID: entry.id,
            options: .defaults()
        )
        let firstVector = result.vectors.first?.values ?? []
        let preview = firstVector.prefix(8).map { String(format: "%.5f", $0) }.joined(separator: ",")
        print("embedding-dim\t\(firstVector.count)")
        print("embedding-preview\t\(preview)")
    }
}

private func runVLM(_ args: [String]) async throws {
    guard args.count >= 2 else { throw CLIError.usage("Usage: RunAnywhereMLXCLI vlm <model> <image-path> [prompt]") }
    guard let entry = MLXCatalog.resolve(args[0]) else { throw CLIError.modelNotFound(args[0]) }

    let imageURL = URL(fileURLWithPath: args[1])
    guard FileManager.default.fileExists(atPath: imageURL.path) else {
        throw CLIError.usage("Image not found: \(imageURL.path)")
    }

    try await withReadyModel(entry) {
        let prompt = args.count > 2 ? args.dropFirst(2).joined(separator: " ") : "Describe the image briefly."
        var options = LlmOptions()
        options.model = entry.id
        options.maxOutputTokens = 96
        options.temperature = 0.1
        let result = try await RunAnywhere.vlm.generate(image: .file(imageURL.path), prompt: prompt, options: options)
        print("vlm\t\(result.text)")
    }
}

// Computer-use-agent exercise for `RunAnywhere.CUA`.
//
//   cua                                  -> offline self-test (no model)
//   cua <model> <image> <w> <h> [task]   -> REAL end-to-end step:
//        CUA.systemPrompt -> options.systemPrompt -> processImage (MLX)
//        -> CUA.parseAction, printing the viewport-scaled action.
//
// The real mode is the only path that proves the system prompt actually reaches
// the model: MLX renders its own chat template, so a dropped system prompt is
// invisible until the model answers in prose instead of a <tool_call>.
private func runCUA(_ args: [String]) async throws {
    guard let prompt = RunAnywhere.CUA.systemPrompt() else {
        throw CLIError.usage("CUA: fara profile not found")
    }
    print("cua.prompt\tchars=\(prompt.count)\ttools=\(prompt.contains("<tools>"))\tcomputer_use=\(prompt.contains("computer_use"))")

    guard args.count >= 4 else {
        let golden = """
        I will click the search box.
        <tool_call>
        {"name": "computer_use", "arguments": {"action": "left_click", "coordinate": [500, 382]}}
        </tool_call>
        """
        guard let action = RunAnywhere.CUA.parseAction(golden, viewport: (width: 1440, height: 900)) else {
            throw CLIError.usage("CUA: parse returned nil")
        }
        let coord = action.coordinate.map { "(\($0.x), \($0.y))" } ?? "nil"
        print("cua.parse\tkind=\(action.kind)\tcoord=\(coord)\tvalid=\(action.isValid)")
        return
    }

    guard let entry = MLXCatalog.resolve(args[0]) else { throw CLIError.modelNotFound(args[0]) }
    let imageURL = URL(fileURLWithPath: args[1])
    guard FileManager.default.fileExists(atPath: imageURL.path) else {
        throw CLIError.usage("Image not found: \(imageURL.path)")
    }
    let viewportW = Int(args[2]) ?? 1440
    let viewportH = Int(args[3]) ?? 900
    let task = args.count > 4 ? args.dropFirst(4).joined(separator: " ") : "Open a new browser tab."

    try await withReadyModel(entry) {
        var options = LlmOptions()
        options.model = entry.id
        options.systemPrompt = prompt
        options.maxOutputTokens = 256
        options.temperature = 0

        let result = try await RunAnywhere.vlm.generate(image: .file(imageURL.path), prompt: task, options: options)
        print("cua.raw\t\(result.text.replacingOccurrences(of: "\n", with: "\\n"))")

        guard let action = RunAnywhere.CUA.parseAction(
            result.text,
            viewport: (width: viewportW, height: viewportH)
        ) else {
            print("cua.action\tnil (unknown profile)")
            return
        }
        let coord = action.coordinate.map { "(\($0.x), \($0.y))" } ?? "nil"
        print("cua.action\tkind=\(action.kind)\tcoord=\(coord)\tvalid=\(action.isValid)\ttext=[\(action.text)]")
    }
}

private func runSTT(_ args: [String]) async throws {
    guard args.count >= 2 else { throw CLIError.usage("Usage: RunAnywhereMLXCLI stt <model> <pcm16-or-wav-path>") }
    guard let entry = MLXCatalog.resolve(args[0]) else { throw CLIError.modelNotFound(args[0]) }

    let audioURL = URL(fileURLWithPath: args[1])
    let audio = try readPCM16Mono(from: audioURL)
    try await withReadyModel(entry) {
        let result = try await RunAnywhere.stt.transcribe(.pcm16(audio.data, sampleRate: audio.sampleRate))
        print("stt\t\(result.text)")
        print("language\t\(result.language ?? "unknown")")
    }
}

private func runTTS(_ args: [String]) async throws {
    guard args.count >= 2 else {
        throw CLIError.usage(
            "Usage: RunAnywhereMLXCLI tts <model> <text> [--voice <voice-id>] [--output <output.wav>]"
        )
    }
    guard let entry = MLXCatalog.resolve(args[0]) else { throw CLIError.modelNotFound(args[0]) }

    var textParts = [String]()
    var outputPath = "/tmp/\(entry.id).wav"
    var voiceID = ""
    var index = 1
    while index < args.count {
        let token = args[index]
        if token == "--voice" {
            let valueIndex = index + 1
            guard valueIndex < args.count else {
                throw CLIError.usage("Missing value for --voice")
            }
            voiceID = args[valueIndex]
            index += 2
            continue
        }
        if token == "--output" {
            let valueIndex = index + 1
            guard valueIndex < args.count else {
                throw CLIError.usage("Missing value for --output")
            }
            outputPath = args[valueIndex]
            index += 2
            continue
        }
        textParts.append(token)
        index += 1
    }
    guard !textParts.isEmpty else {
        throw CLIError.usage(
            "Usage: RunAnywhereMLXCLI tts <model> <text> [--voice <voice-id>] [--output <output.wav>]"
        )
    }

    try await withReadyModel(entry) {
        var options = RATTSOptions.defaults()
        options.audioFormat = .pcm
        options.voice = voiceID
        let result = try await RunAnywhere.synthesize(textParts.joined(separator: " "), options: options)
        let sampleRate = Int(result.sampleRate > 0 ? result.sampleRate : options.sampleRate)
        let wav = try pcmFloat32ToPCM16Wav(result.audioData, sampleRate: sampleRate)
        try wav.write(to: URL(fileURLWithPath: outputPath), options: .atomic)
        print("tts\t\(outputPath)\t\(wav.count) bytes\t\(sampleRate) hz")
    }
}

private struct PCM16Audio {
    let data: Data
    let sampleRate: Int
}

private func readPCM16Mono(from url: URL) throws -> PCM16Audio {
    let data = try Data(contentsOf: url)
    guard data.count >= 12 else { throw CLIError.invalidAudio("Audio file is empty or too small: \(url.path)") }
    if data.prefix(4) != Data("RIFF".utf8) {
        return PCM16Audio(data: data, sampleRate: 16_000)
    }

    var offset = 12
    var sampleRate = 16_000
    var channels = 1
    var bitsPerSample = 16
    var audioFormat = 1
    var pcmData: Data?

    while offset + 8 <= data.count {
        let chunkID = String(decoding: data[offset..<offset + 4], as: UTF8.self)
        let chunkSize = Int(readUInt32LE(data, offset + 4))
        let chunkStart = offset + 8
        let chunkEnd = min(chunkStart + chunkSize, data.count)
        if chunkID == "fmt ", chunkEnd - chunkStart >= 16 {
            audioFormat = Int(readUInt16LE(data, chunkStart))
            channels = Int(readUInt16LE(data, chunkStart + 2))
            sampleRate = Int(readUInt32LE(data, chunkStart + 4))
            bitsPerSample = Int(readUInt16LE(data, chunkStart + 14))
        } else if chunkID == "data" {
            pcmData = data[chunkStart..<chunkEnd]
        }
        offset = chunkEnd + (chunkSize % 2)
    }

    guard audioFormat == 1, bitsPerSample == 16 else {
        throw CLIError.invalidAudio("Only PCM16 WAV input is supported for MLX STT.")
    }
    guard let pcmData, !pcmData.isEmpty else {
        throw CLIError.invalidAudio("WAV file has no data chunk: \(url.path)")
    }
    if channels == 1 {
        return PCM16Audio(data: pcmData, sampleRate: sampleRate)
    }
    guard channels == 2 else {
        throw CLIError.invalidAudio("Only mono or stereo PCM16 WAV input is supported.")
    }
    return PCM16Audio(data: downmixStereoPCM16ToMono(pcmData), sampleRate: sampleRate)
}

private func downmixStereoPCM16ToMono(_ stereo: Data) -> Data {
    var mono = Data(capacity: stereo.count / 2)
    stereo.withUnsafeBytes { rawBuffer in
        let samples = rawBuffer.bindMemory(to: Int16.self)
        for index in stride(from: 0, to: samples.count - 1, by: 2) {
            let mixed = (Int32(samples[index]) + Int32(samples[index + 1])) / 2
            var sample = Int16(clamping: mixed).littleEndian
            withUnsafeBytes(of: &sample) { mono.append(contentsOf: $0) }
        }
    }
    return mono
}

private func pcmFloat32ToPCM16Wav(_ floatData: Data, sampleRate: Int) throws -> Data {
    guard !floatData.isEmpty, floatData.count.isMultiple(of: MemoryLayout<Float>.stride) else {
        throw CLIError.invalidAudio("TTS returned no Float32 PCM audio.")
    }
    var pcm16 = Data(capacity: floatData.count / 2)
    floatData.withUnsafeBytes { rawBuffer in
        let samples = rawBuffer.bindMemory(to: Float.self)
        for sample in samples {
            let clipped = max(-1.0, min(1.0, sample))
            var intSample = Int16(clamping: Int32(clipped * Float(Int16.max))).littleEndian
            withUnsafeBytes(of: &intSample) { pcm16.append(contentsOf: $0) }
        }
    }
    return wavHeader(pcmByteCount: pcm16.count, sampleRate: sampleRate) + pcm16
}

private func wavHeader(pcmByteCount: Int, sampleRate: Int) -> Data {
    let channels = 1
    let bitsPerSample = 16
    let blockAlign = channels * bitsPerSample / 8
    let byteRate = sampleRate * blockAlign

    var wav = Data(capacity: 44)
    wav.append(Data("RIFF".utf8))
    appendUInt32LE(36 + pcmByteCount, to: &wav)
    wav.append(Data("WAVEfmt ".utf8))
    appendUInt32LE(16, to: &wav)
    appendUInt16LE(1, to: &wav)
    appendUInt16LE(channels, to: &wav)
    appendUInt32LE(sampleRate, to: &wav)
    appendUInt32LE(byteRate, to: &wav)
    appendUInt16LE(blockAlign, to: &wav)
    appendUInt16LE(bitsPerSample, to: &wav)
    wav.append(Data("data".utf8))
    appendUInt32LE(pcmByteCount, to: &wav)
    return wav
}

private func readUInt16LE(_ data: Data, _ offset: Int) -> UInt16 {
    UInt16(data[offset]) | (UInt16(data[offset + 1]) << 8)
}

private func readUInt32LE(_ data: Data, _ offset: Int) -> UInt32 {
    UInt32(data[offset])
        | (UInt32(data[offset + 1]) << 8)
        | (UInt32(data[offset + 2]) << 16)
        | (UInt32(data[offset + 3]) << 24)
}

private func appendUInt16LE(_ value: Int, to data: inout Data) {
    var little = UInt16(value).littleEndian
    withUnsafeBytes(of: &little) { data.append(contentsOf: $0) }
}

private func appendUInt32LE(_ value: Int, to data: inout Data) {
    var little = UInt32(value).littleEndian
    withUnsafeBytes(of: &little) { data.append(contentsOf: $0) }
}

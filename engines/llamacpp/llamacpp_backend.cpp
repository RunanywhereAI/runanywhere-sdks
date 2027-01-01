#include "llamacpp_backend.h"

#include "common.h"
#include "llamacpp_logging.h"
#include "llamacpp_token_text.h"
// llama.cpp b9180 puts the model-memory fitting helper + status enum in a
// dedicated header (common/fit.h). Include it explicitly so callers don't
// rely on incidental re-export from common.h.
#include "fit.h"

// common_batch_add left the public headers when batches moved to llama_batch_ext.
// The text path still fills a llama_batch directly.
static void rac_batch_add(llama_batch& batch, llama_token id, llama_pos pos,
                          const std::vector<llama_seq_id>& seq_ids, bool logits) {
    batch.token[batch.n_tokens] = id;
    batch.pos[batch.n_tokens] = pos;
    batch.n_seq_id[batch.n_tokens] = static_cast<int32_t>(seq_ids.size());
    for (size_t i = 0; i < seq_ids.size(); ++i) {
        batch.seq_id[batch.n_tokens][i] = seq_ids[i];
    }
    batch.logits[batch.n_tokens] = logits ? 1 : 0;
    batch.n_tokens++;
}

// Internal llama.cpp header for LoRA adapter introspection (ab_map tensor
// count)
#include "llama-adapter.h"

// POSIX dirent/stat over a Win32 shim on MSVC (passthrough to <dirent.h>
// elsewhere) — provides DIR/opendir/readdir/closedir + S_ISDIR. Mirrors sherpa.
#include <algorithm>
#include <vector>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

#include "core/internal/platform_compat.h"
#include "features/common/utf8_stream_boundary.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#define LLMCPP_ALOG(...) __android_log_print(ANDROID_LOG_INFO, "LLM.LlamaCpp.Native", __VA_ARGS__)
#else
#define LLMCPP_ALOG(...) ((void)0)
#endif

#include "rac/core/rac_logger.h"

// =============================================================================
// NAMED CONSTANTS
// =============================================================================

namespace {

// Thread configuration
static constexpr int kMinThreads = 1;
static constexpr int kMaxThreads = 8;
static constexpr int kReservedCores = 2;
static constexpr int kDefaultThreads = 4;

// GPU layer limiting for large models on mobile devices
static constexpr int kLargeModelGpuLayers = 24;

// Model size thresholds (billions of parameters)
static constexpr double kLargeModelThresholdB = 7.0;
static constexpr double kMediumModelThresholdB = 3.0;
static constexpr double kSmallModelThresholdB = 1.0;

// Adaptive context sizes per model tier
static constexpr int kLargeModelContextSize = 2048;
static constexpr int kMediumModelContextSize = 4096;
static constexpr int kSmallModelContextSize = 2048;

// Generation parameters
static constexpr int kReservedEosTokens = 4;     // Tokens reserved for EOS at end of context
static constexpr int kRepeatPenaltyWindow = 64;  // Last-N tokens for repetition penalty

// Buffer sizes
// First-try capacity for the GGUF's `tokenizer.chat_template` metadata string.
// Modern templates (Qwen3, LFM2, Llama 3.x, anything with tool support) run
// well past this, so a too-small read is expected and re-queried at the exact
// length — see apply_chat_template. Truncating instead corrupts the template
// and silently drops the whole conversation onto the plain-text fallback.
static constexpr size_t kChatTemplateBufSize = 4096;
// llama_chat_apply_template takes a signed 32-bit output capacity.
static constexpr int32_t kFormattedPromptBufSize = 256 * 1024;

}  // namespace

namespace runanywhere {

// =============================================================================
// SHARED DECODE HELPERS (file-local)
// =============================================================================

namespace {

// Built-in stop sequences honoured by the inner generation loop, shared by both
// generate_stream() and generate_from_context() so the two paths can never
// drift. Caller-supplied stops (rac_llm_options_t::stop_sequences) are enforced
// separately at the C-API boundary in rac_llm_llamacpp.cpp.
const std::vector<std::string> kBuiltinStopSequences = {
    "<|im_end|>", "<|eot_id|>", "</s>", "<|end|>", "<|endoftext|>", "\n\nUser:", "\n\nHuman:",
};

// Turn markers of the plain-text fallback prompt format
// (LlamaCppTextGeneration::plain_text_fallback_prompt). Added to the stop list
// ONLY for a request whose prompt actually used that format: it has no
// end-of-turn token, so the model continues into the next turn and the raw
// "\nuser: ..." continuation reaches the UI and the TTS. A model prompted with
// a real chat template must NOT get these — it can legitimately write
// "\nuser:" inside prose or code.
const std::vector<std::string> kFallbackFormatStopSequences = {
    "\nuser:",
    "\nassistant:",
    "\nsystem:",
};

// Longest stop sequence in a list — the rolling stop_window only needs to
// retain this many trailing bytes to catch any pending match.
size_t max_stop_len(const std::vector<std::string>& stops) {
    size_t m = 0;
    for (const auto& s : stops) {
        m = std::max(m, s.size());
    }
    return m;
}

// Construct a fresh per-request sampler chain. Identical ordering and parameters
// to what generate_stream() and generate_from_context() each built inline
// before consolidation (grammar → penalties → top_k → top_p → min_p → temp →
// dist, else greedy). Ownership of the returned sampler transfers to the caller
// (free via llama_sampler_free / store in sampler_).
llama_sampler* build_sampler_chain(llama_model* model, const TextGenerationRequest& request) {
    auto sparams = llama_sampler_chain_default_params();
    sparams.no_perf = true;
    llama_sampler* sampler = llama_sampler_chain_init(sparams);

    // A GBNF grammar constrains the logits regardless of greedy-vs-sampled, so
    // it must be the first sampler in the chain (matches llama.cpp
    // common/sampling.cpp ordering).
    if (!request.grammar.empty()) {
        llama_sampler_chain_add(sampler,
                                llama_sampler_init_grammar(llama_model_get_vocab(model),
                                                           request.grammar.c_str(), "root"));
    }

    if (request.temperature > 0.0f) {
        // Forward the OpenAI-style frequency/presence penalties
        // (idl/llm_options.proto:100-101) into the penalty sampler; 0.0 leaves
        // each disabled exactly as before.
        llama_sampler_chain_add(sampler, llama_sampler_init_penalties(
                                             llama_vocab_n_tokens(llama_model_get_vocab(model)),
                                             kRepeatPenaltyWindow, request.repetition_penalty,
                                             request.frequency_penalty, request.presence_penalty));

        if (request.top_k > 0) {
            llama_sampler_chain_add(sampler, llama_sampler_init_top_k(request.top_k));
        }

        llama_sampler_chain_add(sampler, llama_sampler_init_top_p(request.top_p, 1));
        // min_p (idl/llm_options.proto:107). 0.0 = disabled.
        if (request.min_p > 0.0f) {
            llama_sampler_chain_add(sampler, llama_sampler_init_min_p(request.min_p, 1));
        }
        llama_sampler_chain_add(sampler, llama_sampler_init_temp(request.temperature));
        // Honor the deterministic seed (0 = backend default).
        llama_sampler_chain_add(
            sampler, llama_sampler_init_dist(request.seed != 0 ? static_cast<uint32_t>(request.seed)
                                                               : LLAMA_DEFAULT_SEED));
    } else {
        llama_sampler_chain_add(sampler, llama_sampler_init_greedy());
    }

    return sampler;
}

}  // namespace

// =============================================================================
// LLAMACPP BACKEND IMPLEMENTATION
// =============================================================================

LlamaCppBackend::LlamaCppBackend() {
    RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppBackend created");
}

LlamaCppBackend::~LlamaCppBackend() {
    cleanup();
    RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppBackend destroyed");
}

bool LlamaCppBackend::initialize(const nlohmann::json& config) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (initialized_) {
        RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppBackend already initialized");
        return true;
    }

    config_ = config;

    runanywhere::llamacpp_internal::ensure_llamacpp_ggml_log_routed();
    llama_backend_init();

    if (config.contains("num_threads")) {
        num_threads_ = config["num_threads"].get<int>();
    }

    if (num_threads_ <= 0) {
#ifdef _SC_NPROCESSORS_ONLN
        num_threads_ = std::max(
            kMinThreads, std::min(kMaxThreads, static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN)) -
                                                   kReservedCores));
#else
        num_threads_ = kDefaultThreads;
#endif
    }

    RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppBackend initialized with %d threads", num_threads_);

    create_text_generation();

    initialized_ = true;
    return true;
}

bool LlamaCppBackend::is_initialized() const {
    return initialized_;
}

void LlamaCppBackend::cleanup() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!initialized_) {
        return;
    }

    text_gen_.reset();
    llama_backend_free();

    initialized_ = false;
    RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppBackend cleaned up");
}

DeviceType LlamaCppBackend::get_device_type() const {
#if defined(GGML_USE_METAL)
    return DeviceType::METAL;
#elif defined(GGML_USE_CUDA)
    return DeviceType::CUDA;
#elif defined(GGML_USE_VULKAN)
    return DeviceType::VULKAN;
#elif defined(GGML_USE_WEBGPU)
    return DeviceType::WEBGPU;
#else
    return DeviceType::CPU;
#endif
}

size_t LlamaCppBackend::get_memory_usage() const {
    return 0;
}

void LlamaCppBackend::create_text_generation() {
    text_gen_ = std::make_unique<LlamaCppTextGeneration>(this);
    RAC_LOG_INFO("LLM.LlamaCpp", "Created text generation component");
}

// =============================================================================
// TEXT GENERATION IMPLEMENTATION
// =============================================================================

LlamaCppTextGeneration::LlamaCppTextGeneration(LlamaCppBackend* backend) : backend_(backend) {
    RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppTextGeneration created");
}

LlamaCppTextGeneration::~LlamaCppTextGeneration() {
    unload_model();
    RAC_LOG_INFO("LLM.LlamaCpp", "LlamaCppTextGeneration destroyed");
}

bool LlamaCppTextGeneration::is_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return is_ready_locked();
}

bool LlamaCppTextGeneration::is_ready_locked() const {
    return model_loaded_ && model_ != nullptr && context_ != nullptr;
}

void LlamaCppTextGeneration::clear_prompt_cache() {
    cached_prompt_tokens_.clear();
    prompt_checkpoint_ = {};
    if (context_) {
        if (llama_memory_t mem = llama_get_memory(context_)) {
            llama_memory_clear(mem, true);
        }
    }
}

void LlamaCppTextGeneration::save_prompt_checkpoint(size_t token_count) {
    prompt_checkpoint_ = {};
    try {
        std::vector<uint8_t> state(
            llama_state_seq_get_size_ext(context_, 0, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY));
        if (!state.empty() &&
            llama_state_seq_get_data_ext(context_, state.data(), state.size(), 0,
                                         LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) == state.size()) {
            prompt_checkpoint_ = {std::move(state), token_count};
        }
    } catch (const std::bad_alloc&) {
        RAC_LOG_WARNING("LLM.LlamaCpp", "No memory for the prompt checkpoint; continuing without");
    }
}

bool LlamaCppTextGeneration::restore_prompt_checkpoint() {
    const auto& [state, token_count] = prompt_checkpoint_;
    try {
        if (state.empty() ||
            llama_state_seq_set_data_ext(context_, state.data(), state.size(), 0,
                                         LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY) != state.size() ||
            !llama_memory_seq_rm(llama_get_memory(context_), 0,
                                 static_cast<llama_pos>(token_count), -1)) {
            return false;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    cached_prompt_tokens_.resize(token_count);
    return true;
}

void LlamaCppTextGeneration::leave_prompt_cache() {
    if (prompt_checkpoint_.state.empty()) {
        cached_prompt_tokens_.clear();
    } else {
        clear_prompt_cache();
    }
}

bool LlamaCppTextGeneration::load_model(const std::string& model_path,
                                        const nlohmann::json& config) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (model_loaded_) {
        RAC_LOG_INFO("LLM.LlamaCpp", "Unloading previous model before loading new one");
        unload_model_internal();
    }

    LLMCPP_ALOG("load_model called with path: %s", model_path.c_str());
    RAC_LOG_INFO("LLM.LlamaCpp", "Loading model from: %s", model_path.c_str());

    // If model_path is a directory, resolve the first .gguf file inside it.
    // The download orchestrator stores models in a directory named after the
    // model ID; the actual GGUF file is inside that directory.
    std::string resolved_path = model_path;
    {
        struct stat st;
        if (stat(model_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            RAC_LOG_INFO("LLM.LlamaCpp", "Path is a directory, scanning for .gguf file");
            DIR* dir = opendir(model_path.c_str());
            if (dir) {
                struct dirent* entry;
                while ((entry = readdir(dir)) != nullptr) {
                    std::string name(entry->d_name);
                    if (name.size() > 5 && name.compare(name.size() - 5, 5, ".gguf") == 0) {
                        resolved_path = model_path + "/" + name;
                        RAC_LOG_INFO("LLM.LlamaCpp", "Resolved GGUF file: %s",
                                     resolved_path.c_str());
                        break;
                    }
                }
                closedir(dir);
            }
            if (resolved_path == model_path) {
                RAC_LOG_ERROR("LLM.LlamaCpp", "No .gguf file found in directory: %s",
                              model_path.c_str());
                return false;
            }
        }
    }

    int user_context_size = 0;
    if (config.contains("context_size")) {
        user_context_size = config["context_size"].get<int>();
    }
    if (config.contains("max_context_size")) {
        max_default_context_ = config["max_context_size"].get<int>();
    }

    model_config_ = config;
    model_path_ = resolved_path;

    llama_model_params model_params = llama_model_default_params();

#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
    // Disable mmap for WebAssembly and Android builds.
    // Emscripten: mmap goes through a JS trampoline that JSPI cannot suspend.
    // Android: mmap can fail on scoped/adopted storage paths and certain
    // SELinux-restricted app-private directories, causing silent nullptr
    // returns from llama_model_load_from_file.
    model_params.load_mode = LLAMA_LOAD_MODE_NONE;
#endif

    // If common_fit_params aborts, use the user-provided value.
    // Presence of the key is the signal, not a sentinel value: -1 is a real
    // request ("offload every layer"), which is what rac_llm_llamacpp_create
    // emits for ACCELERATOR_POLICY_GPU. It omits the key entirely when the
    // caller has no opinion, so `contains` is exactly "the caller asked".
    std::optional<int> user_gpu_layers;
    if (config.contains("gpu_layers")) {
        user_gpu_layers = config["gpu_layers"].get<int>();
        RAC_LOG_INFO("LLM.LlamaCpp", "User-provided GPU layers: %d (will apply after fit)",
                     *user_gpu_layers);
    }

    // Set up context params early for common_fit_params
    llama_context_params ctx_params = llama_context_default_params();
    ctx_params.n_ctx = 0;
    ctx_params.n_threads = backend_->get_num_threads();
    ctx_params.n_threads_batch = backend_->get_num_threads();
    ctx_params.no_perf = true;

    if (user_context_size > 0) {
        ctx_params.n_ctx = user_context_size;
        RAC_LOG_INFO("LLM.LlamaCpp", "User-provided context size: %d", user_context_size);
    }

    common_params_fit_status fit_status = COMMON_PARAMS_FIT_STATUS_FAILURE;

#if defined(__EMSCRIPTEN__)
    // common_fit_params probes
    // llama_max_devices() (16 on WASM) and never returns within practical
    // timeouts on CPU WASM. Skip fit on Emscripten and choose the default from
    // the artifact that was actually compiled: WebGPU offloads every eligible
    // layer, while the separately-built CPU artifact keeps all layers on CPU.
#if defined(GGML_USE_WEBGPU)
    RAC_LOG_INFO("LLM.LlamaCpp",
                 "Emscripten: skipping common_fit_params (WASM device probe "
                 "hang); using WebGPU defaults (n_gpu_layers=-1, n_ctx cap=%d)",
                 max_default_context_);
    model_params.n_gpu_layers = -1;
#else
    RAC_LOG_INFO("LLM.LlamaCpp",
                 "Emscripten: skipping common_fit_params (WASM device probe "
                 "hang); using conservative CPU defaults (n_gpu_layers=0, "
                 "n_ctx cap=%d)",
                 max_default_context_);
    model_params.n_gpu_layers = 0;
#endif
    if (ctx_params.n_ctx == 0) {
        ctx_params.n_ctx = static_cast<uint32_t>(max_default_context_);
    }
#else
    size_t n_devices = llama_max_devices();
    size_t n_overrides = llama_max_tensor_buft_overrides();

    std::vector<float> tensor_split(n_devices, 0.0f);
    // llama.cpp iterates tensor_buft_overrides until it hits a zero-valued
    // sentinel entry (pattern == nullptr). Value-initializing the vector to
    // all zeros means the first element is already that sentinel, so an
    // empty vector is interpreted as "no tensor buft overrides."
    std::vector<llama_model_tensor_buft_override> tensor_buft_overrides(n_overrides);
    std::vector<size_t> margins(n_devices, 0);

    size_t margin_mib = 1024;  // Configurable parameter
    if (config.contains("fit_margin_mib")) {
        margin_mib = config["fit_margin_mib"].get<size_t>();
    }
    for (size_t i = 0; i < n_devices; ++i) {
        margins[i] = margin_mib * 1024 * 1024;
    }

    uint32_t n_ctx_min = 2048;  // Configurable parameter
    if (config.contains("n_ctx_min")) {
        n_ctx_min = config["n_ctx_min"].get<uint32_t>();
    }

    RAC_LOG_INFO("LLM.LlamaCpp",
                 "Calling common_fit_params (margin=%zuMiB, n_ctx_min=%u, n_devices=%zu)",
                 margin_mib, n_ctx_min, n_devices);

    fit_status = common_fit_params({resolved_path}, &model_params, &ctx_params,
                                   tensor_split.data(), tensor_buft_overrides.data(),
                                   margins.data(), n_ctx_min, nullptr, GGML_LOG_LEVEL_INFO);

    switch (fit_status) {
        case COMMON_PARAMS_FIT_STATUS_SUCCESS:
            RAC_LOG_INFO("LLM.LlamaCpp", "common_fit_params SUCCESS: n_gpu_layers=%d, n_ctx=%u",
                         model_params.n_gpu_layers, ctx_params.n_ctx);
            break;
        case COMMON_PARAMS_FIT_STATUS_FAILURE:
            RAC_LOG_INFO("LLM.LlamaCpp",
                         "common_fit_params FAILURE: could not fit model to device memory. "
                         "Proceeding with conservative CPU-only defaults.");
            model_params.n_gpu_layers = 0;
            if (user_context_size > 0 && user_context_size > 2048) {
                RAC_LOG_INFO("LLM.LlamaCpp",
                             "Capping user-requested context_size=%d to 2048 after fit FAILURE",
                             user_context_size);
            }
            if (ctx_params.n_ctx == 0 || ctx_params.n_ctx > 2048) {
                ctx_params.n_ctx = 2048;
            }
            break;
        case COMMON_PARAMS_FIT_STATUS_ERROR:
            RAC_LOG_ERROR("LLM.LlamaCpp",
                          "common_fit_params ERROR for model: %s. "
                          "Falling back to conservative CPU-only defaults.",
                          resolved_path.c_str());
            model_params.n_gpu_layers = 0;
            if (user_context_size > 0 && user_context_size > 2048) {
                RAC_LOG_INFO("LLM.LlamaCpp",
                             "Capping user-requested context_size=%d to 2048 after fit ERROR",
                             user_context_size);
            }
            if (ctx_params.n_ctx == 0 || ctx_params.n_ctx > 2048) {
                ctx_params.n_ctx = 2048;
            }
            break;
    }
#endif

    // Apply user gpu_layers override after fit, respecting the CPU-only build
    // constraint. common_fit_params does not yet account for host memory in
    // CPU-only builds (upstream PR:
    // https://github.com/ggml-org/llama.cpp/pull/19711).
#if !defined(GGML_USE_METAL) && !defined(GGML_USE_CUDA) && !defined(GGML_USE_VULKAN) && \
    !defined(GGML_USE_WEBGPU)
    if (fit_status == COMMON_PARAMS_FIT_STATUS_SUCCESS) {
        RAC_LOG_INFO("LLM.LlamaCpp",
                     "CPU-only build: common_fit_params fitted to "
                     "GPU memory but no GPU backend active. "
                     "Applying conservative CPU defaults.");
    }
    if (user_gpu_layers.has_value() && *user_gpu_layers != 0) {
        RAC_LOG_INFO("LLM.LlamaCpp",
                     "CPU-only build: ignoring user gpu_layers=%d (no GPU backend "
                     "available)",
                     *user_gpu_layers);
    }
    model_params.n_gpu_layers = 0;
    if (ctx_params.n_ctx == 0 || ctx_params.n_ctx > 4096) {
        ctx_params.n_ctx = 4096;
        RAC_LOG_INFO("LLM.LlamaCpp", "CPU-only: capping context to %u", ctx_params.n_ctx);
    }
#else
    if (user_gpu_layers.has_value()) {
        // Honour an explicit user gpu_layers override, but warn when it defeats
        // common_fit_params' safer placement:
        // - on non-SUCCESS outcomes, the fit fell back to CPU-only defaults;
        // - on SUCCESS, the override may widen GPU placement beyond what the fit chose.
        // Keep honouring the explicit request, but make the increased OOM risk visible.
        if (fit_status == COMMON_PARAMS_FIT_STATUS_SUCCESS) {
            const int fitted_gpu_layers = model_params.n_gpu_layers;

            const bool widens_gpu_placement =
                fitted_gpu_layers != -1 &&
                (*user_gpu_layers == -1 || *user_gpu_layers > fitted_gpu_layers);

            if (widens_gpu_placement) {
                RAC_LOG_WARNING("LLM.LlamaCpp",
                                "Applying user gpu_layers=%d override widens GPU "
                                "placement beyond "
                                "common_fit_params successful fit of %d layers "
                                "- risk of OOM",
                                *user_gpu_layers, fitted_gpu_layers);
            }
        } else {
            const char* fit_label =
                fit_status == COMMON_PARAMS_FIT_STATUS_FAILURE ? "FAILURE" : "ERROR";

            RAC_LOG_WARNING("LLM.LlamaCpp",
                            "Applying user gpu_layers=%d override despite "
                            "common_fit_params %s - risk of OOM",
                            *user_gpu_layers, fit_label);
        }
        model_params.n_gpu_layers = *user_gpu_layers;
        RAC_LOG_INFO("LLM.LlamaCpp", "Applying user GPU layers override: %d", *user_gpu_layers);
    }
#endif

#if TARGET_OS_SIMULATOR
    if (model_params.n_gpu_layers != 0) {
        RAC_LOG_INFO("LLM.LlamaCpp",
                     "iOS Simulator detected: forcing n_gpu_layers=0 (Metal "
                     "produces incorrect "
                     "results for some architectures on the simulator)");
        model_params.n_gpu_layers = 0;
    }
#endif
    RAC_LOG_INFO("LLM.LlamaCpp", "Loading model with n_gpu_layers=%d", model_params.n_gpu_layers);

    model_ = llama_model_load_from_file(resolved_path.c_str(), model_params);

    if (!model_) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to load model from: %s", resolved_path.c_str());
        return false;
    }

    // Maple's current llama.cpp port implements its ternary expert graph on
    // CPU only. GPU model loading succeeds, but context/decode construction
    // reaches a missing mul_mm_id pipeline and aborts (Metal is the first
    // confirmed failure). Inspect the model's canonical GGUF architecture and
    // reload before context creation so callers cannot accidentally select an
    // unsupported GPU path via auto-fit or an explicit gpu_layers override.
    char architecture[64] = {0};
    const int32_t architecture_len = llama_model_meta_val_str(model_, "general.architecture",
                                                              architecture, sizeof(architecture));
    if (model_params.n_gpu_layers != 0 && architecture_len > 0 &&
        std::strcmp(architecture, "maple") == 0) {
        RAC_LOG_WARNING("LLM.LlamaCpp",
                        "Maple GPU expert kernels are unavailable; reloading with "
                        "n_gpu_layers=0 for CPU execution");
        llama_model_free(model_);
        model_ = nullptr;
        model_params.n_gpu_layers = 0;
        model_ = llama_model_load_from_file(resolved_path.c_str(), model_params);
        if (!model_) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to reload Maple model on CPU: %s",
                          resolved_path.c_str());
            return false;
        }
    }

    int model_train_ctx = llama_model_n_ctx_train(model_);
    uint64_t n_params = llama_model_n_params(model_);
    double params_billions = static_cast<double>(n_params) / 1e9;
    RAC_LOG_INFO("LLM.LlamaCpp", "Model loaded: %.2fB params, training context=%d", params_billions,
                 model_train_ctx);

    // max_default_context_ caps the context we pick *by default*, to keep an
    // unconfigured server from allocating the model's full (often huge) training
    // window. An explicit user request outranks that default: common_fit_params
    // has already clamped the request to what memory allows (fitted_ctx), and
    // model_train_ctx still bounds it, so honoring it here cannot over-allocate.
    // Without this, `--context-length 16384` loaded fine, fit succeeded at
    // 16384, and then this line silently pinned the context back to 2048.
    const int effective_context_cap = user_context_size > 0
                                          ? std::max(max_default_context_, user_context_size)
                                          : max_default_context_;

    if (ctx_params.n_ctx == 0) {
        ctx_params.n_ctx = std::min(model_train_ctx, effective_context_cap);
    }
    // ctx_params.n_ctx is uint32_t; clamp to INT_MAX before converting to int so
    // a pathological fitted/user value above ~2.1B can't wrap to a negative
    // number that `std::min` would then pick as the "smallest" context size.
    const int fitted_ctx =
        static_cast<int>(std::min(ctx_params.n_ctx, static_cast<uint32_t>(INT_MAX)));
    context_size_ = std::min({fitted_ctx, model_train_ctx, effective_context_cap});

    RAC_LOG_INFO("LLM.LlamaCpp", "Final context size: %d (fitted=%u, train=%d, cap=%d)",
                 context_size_, ctx_params.n_ctx, model_train_ctx, effective_context_cap);

    static constexpr int MAX_BATCH_SIZE = 2048;
    static constexpr int MAX_UBATCH_SIZE = 512;
    batch_size_ = std::min(context_size_, MAX_BATCH_SIZE);

    ctx_params.n_ctx = context_size_;
    ctx_params.n_batch = batch_size_;
    ctx_params.n_ubatch = std::min(batch_size_, MAX_UBATCH_SIZE);

    RAC_LOG_INFO("LLM.LlamaCpp", "Context params: n_ctx=%d, n_batch=%d, n_ubatch=%d",
                 ctx_params.n_ctx, ctx_params.n_batch, ctx_params.n_ubatch);

    context_ = llama_init_from_model(model_, ctx_params);

    if (!context_) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to create context");
        llama_model_free(model_);
        model_ = nullptr;
        return false;
    }

    // Note: Sampler chain is rebuilt per-request in generate_stream() using
    // request parameters This initial sampler is not used for actual generation
    auto sparams = llama_sampler_chain_default_params();
    sparams.no_perf = true;
    sampler_ = llama_sampler_chain_init(sparams);
    llama_sampler_chain_add(sampler_, llama_sampler_init_greedy());

    cached_prompt_tokens_.clear();
    chat_format_ = llamacpp_internal::ChatFormat::for_model(model_);
    model_loaded_ = true;
    RAC_LOG_INFO("LLM.LlamaCpp", "Model loaded successfully: context_size=%d", context_size_);

    return true;
}

bool LlamaCppTextGeneration::is_model_loaded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return model_loaded_;
}

bool LlamaCppTextGeneration::unload_model_internal() {
    if (!model_loaded_) {
        clear_prompt_cache();
        return true;
    }

    RAC_LOG_INFO("LLM.LlamaCpp", "Unloading model");
    clear_prompt_cache();

    // Clear LoRA adapters from context before freeing
    // (adapter memory is freed automatically with the model per llama.cpp API)
    // Best-effort during teardown: log but don't fail unload on error.
    if (context_ && !lora_adapters_.empty()) {
        llama_set_adapters_lora(context_, nullptr, 0, nullptr);
    }
    lora_adapters_.clear();

    if (sampler_) {
        llama_sampler_free(sampler_);
        sampler_ = nullptr;
    }

    if (context_) {
        llama_free(context_);
        context_ = nullptr;
    }

    chat_exchange_.reset();
    chat_format_.reset();

    if (model_) {
        llama_model_free(model_);
        model_ = nullptr;
    }

    model_loaded_ = false;
    model_path_.clear();

    RAC_LOG_INFO("LLM.LlamaCpp", "Model unloaded");
    return true;
}

bool LlamaCppTextGeneration::unload_model() {
    std::lock_guard<std::mutex> lock(mutex_);
    return unload_model_internal();
}

std::string LlamaCppTextGeneration::build_prompt(const TextGenerationRequest& request) {
    std::vector<std::pair<std::string, std::string>> messages;
    // Cleared here and set only by apply_chat_template's fallback branch, so the
    // flag always describes the prompt the decode loop is about to run on
    // (both callers build the prompt immediately before run_decode_loop, under
    // the same mutex).
    prompt_used_fallback_format_ = false;
    chat_exchange_.reset();

    if (!request.messages.empty()) {
        messages = request.messages;
    } else if (!request.prompt.empty()) {
        // If the prompt already contains chat template tokens (e.g. <|im_start|>,
        // [INST], <|begin_of_text|>, <start_of_turn>), it was pre-formatted by the
        // caller — pass it through verbatim to avoid double-applying the template.
        //
        // <start_of_turn> is Gemma's marker. Without it here, a correctly formatted
        // multi-turn Gemma prompt falls through to the single-user-message path
        // below, which collapses the whole conversation into one turn — the model
        // then answers as if it had no history.
        //
        // Templates llama_chat_apply_template does not know use none of these, so there
        // they are user text.
        const bool may_be_preformatted = !chat_format_ || chat_format_->known_to_llama();
        if (may_be_preformatted && (request.prompt.find("<|im_start|>") != std::string::npos ||
                                    request.prompt.find("<|begin_of_text|>") != std::string::npos ||
                                    request.prompt.find("<start_of_turn>") != std::string::npos ||
                                    request.prompt.find("[INST]") != std::string::npos)) {
            RAC_LOG_INFO("LLM.LlamaCpp",
                         "Prompt already contains chat template tokens, using as-is (len=%zu)",
                         request.prompt.length());
            return request.prompt;
        }
        messages.push_back({"user", request.prompt});
        RAC_LOG_INFO("LLM.LlamaCpp", "Converted prompt to user message for chat template");
    } else {
        RAC_LOG_ERROR("LLM.LlamaCpp", "No prompt or messages provided");
        return "";
    }

    if (chat_format_) {
        std::string prompt = start_chat_exchange(messages, request);
        if (!prompt.empty()) {
            return prompt;
        }
    }
    return apply_chat_template(messages, request.system_prompt, true);
}

std::vector<llama_token>
LlamaCppTextGeneration::tokenize_prompt(const std::string& prompt) const {
    return chat_exchange_ ? chat_exchange_->tokenize(llama_model_get_vocab(model_), true)
                          : common_tokenize(context_, prompt, true, true);
}

std::string LlamaCppTextGeneration::start_chat_exchange(
    const std::vector<std::pair<std::string, std::string>>& messages,
    const TextGenerationRequest& request) {
    std::vector<llamacpp_internal::ChatMessage> chat;
    chat.reserve(messages.size() + 1);
    if (!request.system_prompt.empty()) {
        chat.push_back({"system", request.system_prompt, {}});
    }
    for (const auto& [role, content] : messages) {
        std::string role_lower = role;
        std::transform(role_lower.begin(), role_lower.end(), role_lower.begin(), ::tolower);
        chat.push_back({std::move(role_lower), content, {}});
    }
    if (request.disable_thinking) {
        // Commons prepends Qwen's control token for every thinking model. These
        // formats turn thinking off in the prompt itself and would read it as text.
        // Typed by a user, the line asks for the same thing.
        constexpr std::string_view kNoThink = "/no_think\n";
        std::string& last = chat.back().content;
        if (last.starts_with(kNoThink)) {
            last.erase(0, kNoThink.size());
        }
    }
    chat_exchange_ =
        chat_format_->start(chat, request.disable_thinking || !request.grammar.empty());
    return chat_exchange_ ? chat_exchange_->prompt() : std::string();
}

/**
 * Last-resort prompt format for a GGUF whose chat template llama.cpp cannot
 * apply. It has no special end-of-turn token, so the model will happily keep
 * writing the *next* turn once it finishes the answer. Marking the flag is
 * therefore not bookkeeping: run_decode_loop reads it to arm the matching
 * "\nrole:" stop sequences, which is the only thing keeping the model's
 * continuation out of the UI and the TTS.
 */
std::string LlamaCppTextGeneration::plain_text_fallback_prompt(
    const std::vector<llama_chat_message>& chat_messages, bool add_assistant_token) {
    prompt_used_fallback_format_ = true;
    std::string fallback;
    for (const auto& msg : chat_messages) {
        fallback += std::string(msg.role) + ": " + msg.content + "\n";
    }
    if (add_assistant_token) {
        fallback += "assistant: ";
    }
    return fallback;
}

std::string LlamaCppTextGeneration::apply_chat_template(
    const std::vector<std::pair<std::string, std::string>>& messages,
    const std::string& system_prompt, bool add_assistant_token) {
    std::vector<llama_chat_message> chat_messages;

    std::vector<std::string> role_storage;
    role_storage.reserve(messages.size());

    if (!system_prompt.empty()) {
        chat_messages.push_back({"system", system_prompt.c_str()});
    }

    for (const auto& [role, content] : messages) {
        std::string role_lower = role;
        std::transform(role_lower.begin(), role_lower.end(), role_lower.begin(), ::tolower);
        role_storage.push_back(std::move(role_lower));
        chat_messages.push_back({role_storage.back().c_str(), content.c_str()});
    }

    std::string model_template;
    model_template.resize(kChatTemplateBufSize);
    int32_t template_len = llama_model_meta_val_str(model_, "tokenizer.chat_template",
                                                    model_template.data(), model_template.size());
    // llama_model_meta_val_str reports the FULL length but writes a truncated,
    // NUL-terminated string when the buffer is too small. Resizing the string to
    // that reported length therefore produced a template cut off at the buffer
    // boundary and padded with NULs — and llm_chat_detect_template is pure
    // substring matching over that string, so every marker past the cut was
    // invisible. The detector then answered UNKNOWN, apply returned -1, and the
    // model was prompted with the plain "role: content" fallback, which has no
    // end-of-turn token: the model ran straight past its answer and the raw
    // continuation ("...\nuser: /no_think") was rendered and spoken verbatim.
    // Re-query at the exact size so long templates are read whole.
    //
    // `>=`, not `>`: the buffer holds size() bytes INCLUDING the NUL, so a
    // template whose reported length is exactly size() had its last character
    // overwritten by the terminator. That one dropped character is enough to cut
    // a closing marker in half and send the detector back to UNKNOWN — the same
    // failure as a badly truncated template, just harder to spot.
    if (template_len >= static_cast<int32_t>(model_template.size())) {
        model_template.resize(static_cast<size_t>(template_len) + 1);
        template_len = llama_model_meta_val_str(model_, "tokenizer.chat_template",
                                                model_template.data(), model_template.size());
    }

    const char* tmpl_to_use = nullptr;
    if (template_len > 0 && template_len <= static_cast<int32_t>(model_template.size())) {
        model_template.resize(static_cast<size_t>(template_len));
        tmpl_to_use = model_template.c_str();
    }

    std::string formatted;
    formatted.resize(kFormattedPromptBufSize);

    // llama_chat_apply_template may throw C++ exceptions for unsupported Jinja
    // template features (e.g. certain model chat templates use advanced Jinja
    // syntax that llama.cpp's minja parser cannot handle). We catch any exception
    // and fall back to a simple prompt format so generation can still proceed.
    int32_t result = -1;
    try {
        result = llama_chat_apply_template(tmpl_to_use, chat_messages.data(), chat_messages.size(),
                                           add_assistant_token, formatted.data(),
                                           kFormattedPromptBufSize);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "llama_chat_apply_template threw exception: %s", e.what());
        result = -1;
    } catch (...) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "llama_chat_apply_template threw unknown exception");
        result = -1;
    }

    if (result < 0) {
        RAC_LOG_INFO("LLM.LlamaCpp",
                     "Chat template failed (result=%d), using simple fallback format", result);
        return plain_text_fallback_prompt(chat_messages, add_assistant_token);
    }

    if (result > kFormattedPromptBufSize) {
        // The API returns the exact required size as int32_t. Reuse that value
        // as the retry capacity so no size_t-to-int32_t narrowing is needed.
        const int32_t retry_capacity = result;
        formatted.resize(static_cast<size_t>(retry_capacity));
        try {
            result =
                llama_chat_apply_template(tmpl_to_use, chat_messages.data(), chat_messages.size(),
                                          add_assistant_token, formatted.data(), retry_capacity);
        } catch (...) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "llama_chat_apply_template threw exception on retry");
            result = -1;
        }

        if (result <= 0) {
            RAC_LOG_INFO("LLM.LlamaCpp",
                         "Chat template retry failed (result=%d), using simple "
                         "fallback format",
                         result);
            return plain_text_fallback_prompt(chat_messages, add_assistant_token);
        }
    }

    if (result > 0) {
        formatted.resize(static_cast<size_t>(result));
    }

    return formatted;
}

TextGenerationResult LlamaCppTextGeneration::generate(const TextGenerationRequest& request) {
    RAC_LOG_INFO("LLM.LlamaCpp", "generate() START: max_tokens=%d, temp=%.2f, prompt_len=%zu",
                 request.max_tokens, request.temperature, request.prompt.length());

    TextGenerationResult result;
    result.finish_reason = "error";

    std::string generated_text;
    int callback_pieces = 0;
    int decoded_tokens = 0;
    int prompt_tokens = 0;
    int cached_prompt_tokens = 0;
    double prompt_eval_ms = 0.0;

    auto start_time = std::chrono::high_resolution_clock::now();

    RAC_LOG_INFO("LLM.LlamaCpp", "generate(): calling generate_stream...");
    bool success = generate_stream(
        request,
        [&](const std::string& token) -> bool {
            generated_text += token;
            callback_pieces++;
            return !cancel_requested_.load();
        },
        &prompt_tokens, &cached_prompt_tokens, &prompt_eval_ms, &decoded_tokens);
    // The streaming callback flushes buffered chunks, not one call per token, so
    // callback_pieces under-counts. Use the decode loop's authoritative count;
    // fall back to the piece count only if the out-param wasn't populated.
    const int tokens_generated = decoded_tokens > 0 ? decoded_tokens : callback_pieces;
    RAC_LOG_INFO("LLM.LlamaCpp", "generate(): generate_stream returned success=%d, tokens=%d",
                 success, tokens_generated);

    auto end_time = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_time - start_time);

    result.text = generated_text;
    result.tokens_generated = tokens_generated;
    result.prompt_tokens = prompt_tokens;
    result.cached_prompt_tokens = cached_prompt_tokens;
    result.inference_time_ms = duration.count();
    result.prompt_eval_time_ms = prompt_eval_ms;

    if (decode_failed_) {
        result.finish_reason = "error";
    } else if (cancel_requested_.load()) {
        result.finish_reason = "cancelled";
    } else if (success) {
        result.finish_reason = tokens_generated >= request.max_tokens ? "length" : "stop";
    }

    return result;
}

int LlamaCppTextGeneration::run_decode_loop(llama_sampler* sampler, llama_batch& batch,
                                            int start_n_cur, int effective_max_tokens,
                                            const TextStreamCallback& sink) {
    const auto* const vocab = llama_model_get_vocab(model_);

    // Each generation starts a new output sequence, so reset the sampler chain's
    // per-sequence state. Critical for the stateful GBNF grammar sampler: it is
    // cached and reused across requests with the same grammar (see the
    // params_match fast-path in generate_stream), and without a reset it would
    // still be in the accepting/end state left by the previous generation —
    // making the model emit EOG immediately (zero tokens). Also clears the
    // repetition-penalty window so it does not leak across generations.
    if (sampler) {
        llama_sampler_reset(sampler);
    }

    // A prompt built with the plain-text fallback format has no end-of-turn
    // token, so its own turn markers become stop sequences for this request
    // only. Without them the model writes the next turn and it is rendered and
    // spoken as if it were the answer.
    const std::vector<std::string>* stops = &kBuiltinStopSequences;
    std::vector<std::string> request_stops;
    if (prompt_used_fallback_format_) {
        request_stops = kBuiltinStopSequences;
        request_stops.insert(request_stops.end(), kFallbackFormatStopSequences.begin(),
                             kFallbackFormatStopSequences.end());
        stops = &request_stops;
    } else if (chat_exchange_) {
        // The reply parser knows where the turn ends. The built-in list would cut
        // a reply short whenever its reasoning quotes the chat ("\n\nUser: ...").
        stops = &chat_exchange_->stops();
    }
    const size_t max_stop_length = max_stop_len(*stops);

    std::string stop_window;
    stop_window.reserve(max_stop_length * 2);

    std::string partial_utf8_buffer;
    partial_utf8_buffer.reserve(8);

    int n_cur = start_n_cur;
    int tokens_generated = 0;
    bool stop_sequence_hit = false;

    while (tokens_generated < effective_max_tokens && !cancel_requested_.load()) {
        // llama_sampler_sample() already calls llama_sampler_accept() on the
        // chain internally (see llama-sampler.cpp), so we must NOT accept again:
        // a second accept is a no-op for stateless samplers but double-advances
        // the stateful GBNF grammar sampler, emptying its stack and throwing
        // "Unexpected empty grammar stack" once a grammar is in use.
        const llama_token new_token_id = llama_sampler_sample(sampler, context_, -1);

        if (llama_vocab_is_eog(vocab, new_token_id)) {
            RAC_LOG_INFO("LLM.LlamaCpp", "End of generation token received");
            break;
        }

        // The reply parser needs the model's own markup, so every special token is
        // rendered for it.
        const std::string new_token_chars =
            chat_exchange_ ? chat_exchange_->feed(
                                 common_token_to_piece(context_, new_token_id, true), new_token_id)
                           : runanywhere::llamacpp_internal::reply_token_text(vocab, new_token_id);

        partial_utf8_buffer.append(new_token_chars);
        const size_t valid_upto =
            partial_utf8_buffer.size() - rac::tokens::incomplete_utf8_tail(partial_utf8_buffer);

        if (valid_upto > 0) {
            std::string valid_chunk = partial_utf8_buffer.substr(0, valid_upto);
            stop_window.append(valid_chunk);
            partial_utf8_buffer.erase(0, valid_upto);

            size_t found_stop_pos = std::string::npos;
            for (const auto& stop_seq : *stops) {
                size_t pos = stop_window.find(stop_seq);
                if (pos != std::string::npos) {
                    if (found_stop_pos == std::string::npos || pos < found_stop_pos) {
                        found_stop_pos = pos;
                    }
                }
            }

            if (found_stop_pos != std::string::npos) {
                RAC_LOG_INFO("LLM.LlamaCpp", "Stop sequence detected");
                stop_sequence_hit = true;
                if (found_stop_pos > 0) {
                    if (!sink(stop_window.substr(0, found_stop_pos))) {
                        cancel_requested_.store(true);
                    }
                }
                break;
            }

            if (stop_window.size() > max_stop_length) {
                size_t safe_len = stop_window.size() - max_stop_length;
                safe_len -= rac::tokens::incomplete_utf8_tail(stop_window.substr(0, safe_len));
                if (safe_len > 0) {
                    if (!sink(stop_window.substr(0, safe_len))) {
                        RAC_LOG_INFO("LLM.LlamaCpp", "Generation cancelled by callback");
                        cancel_requested_.store(true);
                        break;
                    }
                    // Erase the flushed portion so stop_window doesn't grow unboundedly.
                    stop_window.erase(0, safe_len);
                }
            }
        }

        batch.n_tokens = 0;
        rac_batch_add(batch, new_token_id, n_cur, {0}, true);

        n_cur++;
        tokens_generated++;

        if (llama_decode(context_, batch) != 0) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "llama_decode failed during generation");
            decode_failed_ = true;
            break;
        }
    }

    // Flush any remaining partial UTF-8 bytes (e.g. trailing multi-byte char at
    // end of generation)
    if (!cancel_requested_.load() && !stop_sequence_hit && !partial_utf8_buffer.empty()) {
        stop_window.append(partial_utf8_buffer);
    }

    if (chat_exchange_ && !cancel_requested_.load() && !stop_sequence_hit) {
        stop_window.append(chat_exchange_->finish());
    }

    if (!cancel_requested_.load() && !stop_sequence_hit && !stop_window.empty()) {
        sink(stop_window);
    }

    return tokens_generated;
}

bool LlamaCppTextGeneration::generate_stream(const TextGenerationRequest& request,
                                             TextStreamCallback callback, int* out_prompt_tokens,
                                             int* out_cached_prompt_tokens,
                                             double* out_prompt_eval_ms,
                                             int* out_tokens_generated) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (out_prompt_tokens) {
        *out_prompt_tokens = 0;
    }
    if (out_cached_prompt_tokens) {
        *out_cached_prompt_tokens = 0;
    }
    if (out_prompt_eval_ms) {
        *out_prompt_eval_ms = 0.0;
    }
    if (out_tokens_generated) {
        *out_tokens_generated = 0;
    }

    if (!is_ready_locked()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Model not ready for generation");
        return false;
    }

    // Honor the per-request thread hint (idl/llm_options.proto:119).
    // 0 = backend default (the model-load thread count already on the context).
    if (request.n_threads > 0) {
        llama_set_n_threads(context_, request.n_threads, request.n_threads);
    }

    cancel_requested_.store(false);
    decode_failed_ = false;

    // Verify LoRA adapters are applied before generation
    if (!lora_adapters_.empty()) {
        RAC_LOG_INFO("LLM.LlamaCpp",
                     "[LORA] %zu adapter(s) loaded for generation:", lora_adapters_.size());
        bool all_applied = true;
        for (const auto& entry : lora_adapters_) {
            RAC_LOG_INFO("LLM.LlamaCpp", "[LORA]   %s: applied=%d, adapter_scale=%.2f",
                         entry.path.c_str(), entry.applied ? 1 : 0, entry.scale);
            if (!entry.applied) {
                all_applied = false;
            }
        }
        if (!all_applied) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "[LORA] Some adapters not applied, attempting re-apply");
            if (!apply_lora_adapters()) {
                RAC_LOG_ERROR("LLM.LlamaCpp",
                              "[LORA] Failed to re-apply adapters before generation");
                clear_prompt_cache();
                return false;
            }
        }
    }

    std::string prompt = build_prompt(request);
    RAC_LOG_INFO("LLM.LlamaCpp", "Generating with prompt length: %zu", prompt.length());

    auto tokens_list = tokenize_prompt(prompt);

    const int n_ctx = llama_n_ctx(context_);

    // Context-window fit: a long multi-turn conversation renders {system,
    // history, current} into a prompt that can exceed n_ctx. Left unchecked the
    // prompt-decode below fails and surfaces as a generic RAC_ERROR_INFERENCE_FAILED
    // ("inference failed") to the caller. Instead, drop the oldest history
    // exchanges — never the system prompt or the current user turn — until the
    // prompt leaves room to generate. Only engages when structured history is
    // present (request.messages == [oldest history ..., current user turn]).
    if (request.messages.size() > 1) {
        const int gen_reserve = std::clamp(request.max_tokens, 128, std::max(128, n_ctx / 2));
        const int prompt_budget = n_ctx - kReservedEosTokens - gen_reserve;
        if (prompt_budget > 0 && static_cast<int>(tokens_list.size()) > prompt_budget) {
            TextGenerationRequest fitted = request;
            int dropped = 0;
            while (static_cast<int>(tokens_list.size()) > prompt_budget &&
                   fitted.messages.size() > 1) {
                // Drop a whole [user, assistant] exchange from the front so the
                // remaining history stays a valid user-first alternating
                // sequence; never drop the final (current) user turn.
                const size_t drop = std::min<size_t>(2, fitted.messages.size() - 1);
                fitted.messages.erase(fitted.messages.begin(),
                                      fitted.messages.begin() + static_cast<std::ptrdiff_t>(drop));
                dropped += static_cast<int>(drop);
                prompt = build_prompt(fitted);
                tokens_list = tokenize_prompt(prompt);
            }
            if (dropped > 0) {
                RAC_LOG_INFO("LLM.LlamaCpp",
                             "Context fit: dropped %d oldest history message(s) to fit "
                             "n_ctx=%d (prompt now %d tokens, gen_reserve=%d)",
                             dropped, n_ctx, static_cast<int>(tokens_list.size()), gen_reserve);
            }
        }
    }

    const int prompt_tokens = static_cast<int>(tokens_list.size());

    if (out_prompt_tokens) {
        *out_prompt_tokens = prompt_tokens;
    }

    const int available_tokens = n_ctx - prompt_tokens - kReservedEosTokens;

    if (available_tokens <= 0) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Prompt too long: %d tokens, context size: %d", prompt_tokens,
                      n_ctx);
        clear_prompt_cache();
        return false;
    }

    size_t common_prefix = 0;
    const size_t comparable = std::min(cached_prompt_tokens_.size(), tokens_list.size());
    while (common_prefix < comparable &&
           cached_prompt_tokens_[common_prefix] == tokens_list[common_prefix]) {
        ++common_prefix;
    }

    // Exact repeats can use the final-prompt logits restored by the prior
    // request's terminal cleanup. A shorter prompt ends before those logits,
    // and a restored checkpoint has none, so the final token must be decoded
    // again.
    size_t decode_start = common_prefix;
    const bool has_final_logits = cached_prompt_tokens_.size() == tokens_list.size() &&
                                  prompt_checkpoint_.state.empty();
    if (decode_start == tokens_list.size() && !has_final_logits && decode_start > 0) {
        --decode_start;
    }

    int cached_prompt_tokens = 0;
    llama_memory_t mem = llama_get_memory(context_);
    if (mem && !cached_prompt_tokens_.empty()) {
        if (llama_memory_seq_rm(mem, 0, static_cast<llama_pos>(decode_start), -1)) {
            cached_prompt_tokens = static_cast<int>(decode_start);
        } else {
            RAC_LOG_WARNING("LLM.LlamaCpp",
                            "Prompt KV trim failed at position %zu; falling back to full prefill",
                            decode_start);
            llama_memory_clear(mem, true);
            cached_prompt_tokens_.clear();
            decode_start = 0;
        }
    } else {
        if (mem) {
            llama_memory_clear(mem, true);
        }
        cached_prompt_tokens_.clear();
        decode_start = 0;
    }

    const int effective_max_tokens = std::min(request.max_tokens, available_tokens);
    RAC_LOG_INFO("LLM.LlamaCpp",
                 "Generation: prompt_tokens=%d, cached_prompt_tokens=%d, max_tokens=%d, "
                 "context=%d",
                 prompt_tokens, cached_prompt_tokens, effective_max_tokens, n_ctx);

    const int n_batch = batch_size_ > 0 ? batch_size_ : n_ctx;
    RAC_LOG_INFO("LLM.LlamaCpp",
                 "generate_stream: processing %d uncached prompt tokens in chunks of %d",
                 prompt_tokens - static_cast<int>(decode_start), n_batch);
    llama_batch batch = llama_batch_init(n_batch, 0, 1);

    // The next turn repeats this prompt except for its last few tokens, which
    // open the reply and are rendered differently once the reply is history.
    // A checkpoint the prompt already starts from stays valid.
    if (decode_start == 0) {
        prompt_checkpoint_ = {};
    }
    // Only on CPU and Metal: llama.cpp moves the state in a destructor, where a failed
    // allocation ends the process. These two need only a few kilobytes of lists there;
    // the other backends allocate staging buffers for the tensors themselves.
    constexpr int kReplyOpeningTokens = 32;
    const DeviceType device = backend_->get_device_type();
    const bool can_checkpoint = device == DeviceType::CPU || device == DeviceType::METAL;
    const bool needs_checkpoint = llama_model_is_recurrent(model_) || llama_model_is_hybrid(model_);
    const int checkpoint_at =
        can_checkpoint && needs_checkpoint ? prompt_tokens - kReplyOpeningTokens : 0;

    const auto prefill_start = std::chrono::steady_clock::now();
    for (int chunk_start = static_cast<int>(decode_start), chunk_end = 0;
         chunk_start < prompt_tokens; chunk_start = chunk_end) {
        batch.n_tokens = 0;
        chunk_end = std::min(chunk_start + n_batch, prompt_tokens);
        if (chunk_start < checkpoint_at) {
            chunk_end = std::min(chunk_end, checkpoint_at);
        }
        bool is_last_chunk = (chunk_end == prompt_tokens);

        for (int i = chunk_start; i < chunk_end; i++) {
            bool need_logits = is_last_chunk && (i == chunk_end - 1);
            rac_batch_add(batch, tokens_list[i], i, {0}, need_logits);
        }

        if (llama_decode(context_, batch) != 0) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "llama_decode failed for prompt chunk [%d..%d)",
                          chunk_start, chunk_end);
            llama_batch_free(batch);
            clear_prompt_cache();
            return false;
        }
        if (chunk_end == checkpoint_at) {
            save_prompt_checkpoint(static_cast<size_t>(checkpoint_at));
        }
    }
    cached_prompt_tokens_ = tokens_list;
    if (out_cached_prompt_tokens) {
        *out_cached_prompt_tokens = cached_prompt_tokens;
    }
    if (out_prompt_eval_ms) {
        *out_prompt_eval_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - prefill_start)
                                  .count();
    }
    RAC_LOG_INFO("LLM.LlamaCpp", "generate_stream: prompt decoded successfully");

    // Configure sampler with request parameters — skip rebuild if params
    // unchanged
    {
        const bool params_match = sampler_ && cached_temperature_ == request.temperature &&
                                  cached_top_p_ == request.top_p &&
                                  cached_top_k_ == request.top_k &&
                                  cached_repetition_penalty_ == request.repetition_penalty &&
                                  cached_frequency_penalty_ == request.frequency_penalty &&
                                  cached_presence_penalty_ == request.presence_penalty &&
                                  cached_min_p_ == request.min_p && cached_seed_ == request.seed &&
                                  cached_grammar_ == request.grammar;

        if (!params_match) {
            if (sampler_) {
                llama_sampler_free(sampler_);
            }

            sampler_ = build_sampler_chain(model_, request);

            cached_temperature_ = request.temperature;
            cached_top_p_ = request.top_p;
            cached_top_k_ = request.top_k;
            cached_repetition_penalty_ = request.repetition_penalty;
            cached_frequency_penalty_ = request.frequency_penalty;
            cached_presence_penalty_ = request.presence_penalty;
            cached_min_p_ = request.min_p;
            cached_seed_ = request.seed;
            cached_grammar_ = request.grammar;
        }
    }

    // Log generation parameters
    RAC_LOG_INFO("LLM.LlamaCpp",
                 "[PARAMS] LLM generate_stream (per-request options): temperature=%.4f, "
                 "top_p=%.4f, top_k=%d, "
                 "max_tokens=%d (effective=%d), repetition_penalty=%.4f, "
                 "system_prompt_len=%zu",
                 request.temperature, request.top_p, request.top_k, request.max_tokens,
                 effective_max_tokens, request.repetition_penalty, request.system_prompt.length());

    // Decode loop: sample → stop-window detection → KV-decode step, emitting
    // completed UTF-8 chunks straight through the streaming callback. The
    // starting KV position is the total prompt length: the prefill loop above
    // filled positions [0, prompt_tokens). Using batch.n_tokens here was only
    // correct while the whole prompt fit in a single batch — once a prompt
    // spans multiple chunks, batch.n_tokens holds just the last chunk's size,
    // so generation resumed at the wrong position and llama_decode rejected the
    // batch with an "inconsistent sequence positions" error. Shared with
    // generate_from_context() via run_decode_loop().
    const int tokens_generated =
        run_decode_loop(sampler_, batch, prompt_tokens, effective_max_tokens, callback);
    if (out_tokens_generated != nullptr) {
        *out_tokens_generated = tokens_generated;
    }

    // TODO(streaming-tools): Emit tool_call_delta events during stream.
    // To support generateWithToolsStream for Web and RN, the generate_stream
    // callback signature needs to be upgraded from `bool(std::string)` to
    // `bool(LLMStreamEvent)` so that individual token deltas can carry
    // tool_call_delta payloads (field populated via rac_tool_call_parse on
    // the accumulated stop_window when a <tool_call> prefix is detected).
    // This requires coordinated changes in:
    //   1. llamacpp_backend.h: GenerationCallback typedef
    //   2. rac_llm_llamacpp.cpp: wrapper that maps new callback to C ABI
    //   3. rac_llm_stream.cpp: proto-byte event emitter
    // Deferred to avoid breaking changes to the stable ABI.

    bool prompt_cache_valid = !decode_failed_.load() && prompt_tokens > 0;
    if (prompt_cache_valid) {
        if (llama_memory_t post_mem = llama_get_memory(context_)) {
            // Remove generated positions and re-decode the prompt's final
            // token. This both retains the complete prompt KV and restores the
            // logits needed for a zero-prefill exact-prefix hit on the next
            // request.
            prompt_cache_valid =
                llama_memory_seq_rm(post_mem, 0, static_cast<llama_pos>(prompt_tokens - 1), -1);
            if (prompt_cache_valid) {
                batch.n_tokens = 0;
                rac_batch_add(batch, tokens_list.back(), prompt_tokens - 1, {0}, true);
                prompt_cache_valid = llama_decode(context_, batch) == 0;
            } else {
                prompt_cache_valid = restore_prompt_checkpoint();
            }
        } else {
            prompt_cache_valid = false;
        }
    }
    if (!prompt_cache_valid) {
        RAC_LOG_WARNING("LLM.LlamaCpp",
                        "Generated-position cleanup was unsafe; invalidating prompt KV cache");
        clear_prompt_cache();
    }

    llama_batch_free(batch);

    RAC_LOG_INFO("LLM.LlamaCpp", "Generation complete: %d tokens", tokens_generated);
    return !cancel_requested_.load();
}

void LlamaCppTextGeneration::cancel() {
    cancel_requested_.store(true);
    RAC_LOG_INFO("LLM.LlamaCpp", "Generation cancel requested");
}

bool LlamaCppTextGeneration::inject_system_prompt(const std::string& prompt) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!is_ready_locked()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "inject_system_prompt: model not ready");
        return false;
    }

    clear_prompt_cache();

    const auto tokens = common_tokenize(context_, prompt, true, true);
    const int n_tokens = static_cast<int>(tokens.size());

    if (n_tokens <= 0) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "inject_system_prompt: tokenization produced no tokens");
        return false;
    }

    const int n_ctx = llama_n_ctx(context_);
    if (n_tokens >= n_ctx) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "inject_system_prompt: prompt too long (%d tokens, ctx=%d)",
                      n_tokens, n_ctx);
        return false;
    }

    const int n_batch_lim = batch_size_ > 0 ? batch_size_ : n_ctx;
    llama_batch batch = llama_batch_init(n_batch_lim, 0, 1);

    for (int chunk_start = 0; chunk_start < n_tokens; chunk_start += n_batch_lim) {
        batch.n_tokens = 0;
        int chunk_end = std::min(chunk_start + n_batch_lim, n_tokens);

        for (int i = chunk_start; i < chunk_end; ++i) {
            rac_batch_add(batch, tokens[i], i, {0}, false);
        }

        if (llama_decode(context_, batch) != 0) {
            RAC_LOG_ERROR("LLM.LlamaCpp",
                          "inject_system_prompt: llama_decode failed at chunk [%d..%d)",
                          chunk_start, chunk_end);
            llama_batch_free(batch);
            clear_prompt_cache();
            return false;
        }
    }

    llama_batch_free(batch);
    RAC_LOG_INFO("LLM.LlamaCpp", "inject_system_prompt: injected %d tokens into KV cache",
                 n_tokens);
    return true;
}

bool LlamaCppTextGeneration::append_context(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!is_ready_locked()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "append_context: model not ready");
        return false;
    }

    leave_prompt_cache();
    llama_memory_t mem = llama_get_memory(context_);
    const llama_pos start_pos = mem ? (llama_memory_seq_pos_max(mem, 0) + 1) : 0;

    const auto tokens = common_tokenize(context_, text, false, false);
    const int n_tokens = static_cast<int>(tokens.size());

    if (n_tokens <= 0) {
        return true;
    }

    const int n_ctx = llama_n_ctx(context_);
    if (start_pos + n_tokens >= n_ctx) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "append_context: context full (pos=%d, tokens=%d, ctx=%d)",
                      start_pos, n_tokens, n_ctx);
        return false;
    }

    const int n_batch_lim = batch_size_ > 0 ? batch_size_ : n_ctx;
    llama_batch batch = llama_batch_init(n_batch_lim, 0, 1);

    for (int chunk_start = 0; chunk_start < n_tokens; chunk_start += n_batch_lim) {
        batch.n_tokens = 0;
        int chunk_end = std::min(chunk_start + n_batch_lim, n_tokens);

        for (int i = chunk_start; i < chunk_end; ++i) {
            rac_batch_add(batch, tokens[i], start_pos + i, {0}, false);
        }

        if (llama_decode(context_, batch) != 0) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "append_context: llama_decode failed at chunk [%d..%d)",
                          chunk_start, chunk_end);
            llama_batch_free(batch);
            clear_prompt_cache();
            return false;
        }
    }

    llama_batch_free(batch);
    RAC_LOG_INFO("LLM.LlamaCpp", "append_context: appended %d tokens at pos %d", n_tokens,
                 start_pos);
    return true;
}

TextGenerationResult
LlamaCppTextGeneration::generate_from_context(const TextGenerationRequest& request) {
    std::lock_guard<std::mutex> lock(mutex_);

    TextGenerationResult result;
    result.finish_reason = "error";

    if (!is_ready_locked()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "generate_from_context: model not ready");
        return result;
    }

    // Honor the per-request thread hint (idl/llm_options.proto:119).
    if (request.n_threads > 0) {
        llama_set_n_threads(context_, request.n_threads, request.n_threads);
    }

    cancel_requested_.store(false);
    decode_failed_ = false;
    leave_prompt_cache();

    const std::string prompt = build_prompt(request);

    // Templates outside ChatFormat keep their turn markers as plain text here.
    // append_context() adds its text outside any turn, and Qwen2.5 ignores that
    // text once the markers are real.
    const auto tokens =
        chat_exchange_ ? chat_exchange_->tokenize(llama_model_get_vocab(model_), false)
                       : common_tokenize(context_, prompt, false, false);
    const int n_prompt = static_cast<int>(tokens.size());

    if (n_prompt <= 0) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "generate_from_context: failed to tokenize prompt");
        clear_prompt_cache();
        return result;
    }

    llama_memory_t mem = llama_get_memory(context_);
    const llama_pos current_pos = mem ? (llama_memory_seq_pos_max(mem, 0) + 1) : 0;

    const int n_ctx = llama_n_ctx(context_);
    const int available_tokens = n_ctx - static_cast<int>(current_pos) - n_prompt - 4;

    if (available_tokens <= 0) {
        RAC_LOG_ERROR("LLM.LlamaCpp",
                      "generate_from_context: no space for generation (pos=%d, "
                      "prompt=%d, ctx=%d)",
                      static_cast<int>(current_pos), n_prompt, n_ctx);
        clear_prompt_cache();
        return result;
    }

    const int effective_max_tokens = std::min(request.max_tokens, available_tokens);
    RAC_LOG_INFO("LLM.LlamaCpp", "generate_from_context: pos=%d, prompt_tokens=%d, max_tokens=%d",
                 static_cast<int>(current_pos), n_prompt, effective_max_tokens);

    const int n_batch_lim = batch_size_ > 0 ? batch_size_ : n_ctx;
    llama_batch batch = llama_batch_init(n_batch_lim, 0, 1);

    for (int chunk_start = 0; chunk_start < n_prompt; chunk_start += n_batch_lim) {
        batch.n_tokens = 0;
        int chunk_end = std::min(chunk_start + n_batch_lim, n_prompt);
        bool is_last_chunk = (chunk_end == n_prompt);

        for (int i = chunk_start; i < chunk_end; ++i) {
            bool need_logits = is_last_chunk && (i == chunk_end - 1);
            rac_batch_add(batch, tokens[i], current_pos + i, {0}, need_logits);
        }

        if (llama_decode(context_, batch) != 0) {
            RAC_LOG_ERROR("LLM.LlamaCpp",
                          "generate_from_context: llama_decode failed at chunk [%d..%d)",
                          chunk_start, chunk_end);
            llama_batch_free(batch);
            clear_prompt_cache();
            return result;
        }
    }

    // Same per-request sampler chain as generate_stream(), so the extended
    // sampling knobs (grammar, OpenAI penalties, min_p, seed) apply on the
    // context-continuation path too. Built fresh (no member cache) and freed
    // below.
    llama_sampler* sampler = build_sampler_chain(model_, request);

    // Decode loop: accumulate completed UTF-8 chunks into generated_text instead
    // of streaming them. The starting KV position continues after the
    // freshly-prefilled prompt. Shared with generate_stream() via
    // run_decode_loop(); the accumulator sink never cancels, so the shared
    // loop's callback-cancel branches are inert here. No timing on this path.
    std::string generated_text;
    const int tokens_generated =
        run_decode_loop(sampler, batch, static_cast<int>(current_pos) + n_prompt,
                        effective_max_tokens, [&generated_text](const std::string& chunk) -> bool {
                            generated_text += chunk;
                            return true;
                        });

    llama_batch_free(batch);
    llama_sampler_free(sampler);

    result.text = generated_text;
    result.tokens_generated = tokens_generated;
    result.prompt_tokens = n_prompt;

    if (decode_failed_) {
        clear_prompt_cache();
        result.finish_reason = "error";
    } else if (cancel_requested_.load()) {
        result.finish_reason = "cancelled";
    } else {
        result.finish_reason = tokens_generated >= effective_max_tokens ? "length" : "stop";
    }

    RAC_LOG_INFO("LLM.LlamaCpp", "generate_from_context: complete, tokens=%d, reason=%s",
                 tokens_generated, result.finish_reason.c_str());
    return result;
}

void LlamaCppTextGeneration::clear_context() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (context_) {
        clear_prompt_cache();
        RAC_LOG_INFO("LLM.LlamaCpp", "clear_context: KV cache cleared");
    }
}

nlohmann::json LlamaCppTextGeneration::get_model_info() const {
    if (!model_loaded_ || !model_) {
        return {};
    }

    nlohmann::json info;
    info["path"] = model_path_;
    info["context_size"] = context_size_;
    info["model_training_context"] = llama_model_n_ctx_train(model_);
    info["max_default_context"] = max_default_context_;

    char buf[256];
    if (llama_model_meta_val_str(model_, "general.name", buf, sizeof(buf)) > 0) {
        info["name"] = std::string(buf);
    }
    if (llama_model_meta_val_str(model_, "general.architecture", buf, sizeof(buf)) > 0) {
        info["architecture"] = std::string(buf);
    }

    return info;
}

// =============================================================================
// LORA ADAPTER MANAGEMENT
// =============================================================================

bool LlamaCppTextGeneration::recreate_context() {
    RAC_LOG_INFO("LLM.LlamaCpp", "Recreating context to accommodate LoRA adapters");
    cached_prompt_tokens_.clear();
    prompt_checkpoint_ = {};

    // Free existing sampler and context
    if (sampler_) {
        llama_sampler_free(sampler_);
        sampler_ = nullptr;
    }

    if (context_) {
        llama_free(context_);
        context_ = nullptr;
    }

    llama_context_params ctx_params = llama_context_default_params();
    ctx_params.n_ctx = context_size_;
    ctx_params.n_batch = batch_size_;
    ctx_params.n_ubatch = std::min(batch_size_, 512);
    ctx_params.n_threads = backend_->get_num_threads();
    ctx_params.n_threads_batch = backend_->get_num_threads();
    ctx_params.no_perf = true;

    context_ = llama_init_from_model(model_, ctx_params);
    if (!context_) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to recreate context after LoRA adapter load");
        return false;
    }

    // Rebuild sampler chain (greedy placeholder — real sampler built on first
    // generate_stream)
    auto sparams = llama_sampler_chain_default_params();
    sparams.no_perf = true;
    sampler_ = llama_sampler_chain_init(sparams);
    llama_sampler_chain_add(sampler_, llama_sampler_init_greedy());

    // Invalidate cached params so the next generate_stream() rebuilds with real
    // params
    cached_temperature_ = -1.0f;
    cached_top_p_ = -1.0f;
    cached_top_k_ = -1;
    cached_repetition_penalty_ = -1.0f;

    RAC_LOG_INFO("LLM.LlamaCpp", "Context recreated successfully");
    return true;
}

bool LlamaCppTextGeneration::apply_lora_adapters() {
    if (lora_adapters_.empty()) {
        llama_set_adapters_lora(context_, nullptr, 0, nullptr);
        return true;
    }

    std::vector<llama_adapter_lora*> adapters;
    std::vector<float> scales;
    adapters.reserve(lora_adapters_.size());
    scales.reserve(lora_adapters_.size());

    for (auto& entry : lora_adapters_) {
        adapters.push_back(entry.adapter);
        scales.push_back(entry.scale);
    }

    int32_t result =
        llama_set_adapters_lora(context_, adapters.data(), adapters.size(), scales.data());
    if (result != 0) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to apply LoRA adapters (error=%d)", result);
        for (auto& entry : lora_adapters_) {
            entry.applied = false;
        }
        clear_prompt_cache();
        return false;
    }

    for (auto& entry : lora_adapters_) {
        entry.applied = true;
        RAC_LOG_INFO("LLM.LlamaCpp", "Applied LoRA adapter: %s (adapter_scale=%.2f)",
                     entry.path.c_str(), entry.scale);
    }
    return true;
}

bool LlamaCppTextGeneration::load_lora_adapter(const std::string& adapter_path, float scale) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!model_loaded_ || !model_) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Cannot load LoRA adapter: model not loaded");
        return false;
    }

    // Validate scale
    if (scale <= 0.0f || !std::isfinite(scale)) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Invalid LoRA scale: %.4f (must be positive and finite)",
                      scale);
        return false;
    }

    // Check if adapter already loaded
    for (const auto& entry : lora_adapters_) {
        if (entry.path == adapter_path) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "LoRA adapter already loaded: %s", adapter_path.c_str());
            return false;
        }
    }

    // Validate file exists and is a valid GGUF before passing to llama.cpp
    {
        std::ifstream file(adapter_path, std::ios::binary);
        if (!file.is_open()) {
            RAC_LOG_ERROR("LLM.LlamaCpp", "LoRA adapter file not found: %s", adapter_path.c_str());
            return false;
        }
        uint32_t magic = 0;
        file.read(reinterpret_cast<char*>(&magic), sizeof(magic));
        if (!file || magic != 0x46554747u) {  // "GGUF" in little-endian
            RAC_LOG_ERROR("LLM.LlamaCpp",
                          "LoRA adapter is not a valid GGUF file: %s (magic=0x%08X)",
                          adapter_path.c_str(), magic);
            return false;
        }
    }

    RAC_LOG_INFO("LLM.LlamaCpp", "Loading LoRA adapter: %s (scale=%.2f)", adapter_path.c_str(),
                 scale);

    // Load adapter against model
    llama_adapter_lora* adapter = llama_adapter_lora_init(model_, adapter_path.c_str());
    if (!adapter) {
        RAC_LOG_ERROR("LLM.LlamaCpp",
                      "Failed to load LoRA adapter: %s "
                      "(possible architecture mismatch with loaded model)",
                      adapter_path.c_str());
        return false;
    }

    // Verify the adapter actually matched tensors in the model
    size_t matched_tensors = adapter->ab_map.size();
    if (matched_tensors == 0) {
        RAC_LOG_ERROR("LLM.LlamaCpp",
                      "LoRA adapter matched 0 tensors in model — "
                      "adapter has no effect (wrong base model?): %s",
                      adapter_path.c_str());
        return false;
    }
    RAC_LOG_INFO("LLM.LlamaCpp", "LoRA adapter matched %zu tensor pairs", matched_tensors);

    // Log adapter metadata for diagnostics
    {
        char alpha_buf[64] = {0};
        if (llama_adapter_meta_val_str(adapter, "general.lora.alpha", alpha_buf,
                                       sizeof(alpha_buf)) > 0) {
            RAC_LOG_INFO("LLM.LlamaCpp", "LoRA adapter metadata: alpha=%s", alpha_buf);
        }
        int n_meta = llama_adapter_meta_count(adapter);
        RAC_LOG_INFO("LLM.LlamaCpp", "LoRA adapter has %d metadata entries", n_meta);
        for (int i = 0; i < n_meta && i < 20; i++) {
            char key_buf[128] = {0};
            char val_buf[128] = {0};
            llama_adapter_meta_key_by_index(adapter, i, key_buf, sizeof(key_buf));
            llama_adapter_meta_val_str_by_index(adapter, i, val_buf, sizeof(val_buf));
            RAC_LOG_INFO("LLM.LlamaCpp", "  [%d] %s = %s", i, key_buf, val_buf);
        }
    }

    // Store adapter entry
    LoraAdapterEntry entry;
    entry.adapter = adapter;
    entry.path = adapter_path;
    entry.scale = scale;
    entry.applied = false;
    lora_adapters_.push_back(std::move(entry));

    // Per llama.cpp docs: "All adapters must be loaded before context creation."
    // Recreate context so it properly accounts for LoRA operations in the compute
    // graph.
    if (!recreate_context()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to recreate context after LoRA adapter load");
        lora_adapters_.pop_back();
        return false;
    }

    // Apply all loaded adapters to the fresh context
    if (!apply_lora_adapters()) {
        lora_adapters_.pop_back();
        return false;
    }

    // KV cache is already empty from context recreation — no need to clear

    RAC_LOG_INFO("LLM.LlamaCpp",
                 "LoRA adapter loaded and applied: %s (%zu total adapters, %zu "
                 "matched tensors)",
                 adapter_path.c_str(), lora_adapters_.size(), matched_tensors);
    return true;
}

bool LlamaCppTextGeneration::remove_lora_adapter(const std::string& adapter_path) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!model_loaded_ || !context_) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Cannot remove LoRA adapter: model not loaded");
        return false;
    }

    auto it =
        std::find_if(lora_adapters_.begin(), lora_adapters_.end(),
                     [&adapter_path](const LoraAdapterEntry& e) { return e.path == adapter_path; });

    if (it == lora_adapters_.end()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "LoRA adapter not found: %s", adapter_path.c_str());
        return false;
    }

    // Free the underlying llama adapter before dropping the entry so the
    // adapter buffers (loaded via llama_adapter_lora_init) are released. The
    // erase() below only destroys the LoraAdapterEntry wrapper; without the
    // explicit free the adapter remains in heap.
    if (it->adapter != nullptr) {
        llama_adapter_lora_free(it->adapter);
        it->adapter = nullptr;
    }
    lora_adapters_.erase(it);

    // Re-apply remaining adapters (or clear if none left)
    if (!apply_lora_adapters()) {
        RAC_LOG_ERROR("LLM.LlamaCpp", "Failed to re-apply remaining LoRA adapters after removal");
        return false;
    }

    clear_prompt_cache();

    RAC_LOG_INFO("LLM.LlamaCpp", "LoRA adapter removed: %s (%zu remaining)", adapter_path.c_str(),
                 lora_adapters_.size());
    return true;
}

void LlamaCppTextGeneration::clear_lora_adapters() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (lora_adapters_.empty()) {
        return;
    }

    if (context_) {
        llama_set_adapters_lora(context_, nullptr, 0, nullptr);
        clear_prompt_cache();
    }

    // Release every adapter's underlying llama buffers before clearing the
    // vector — the vector destroys the wrappers but does not call
    // llama_adapter_lora_free on the raw pointers it holds.
    for (auto& entry : lora_adapters_) {
        if (entry.adapter != nullptr) {
            llama_adapter_lora_free(entry.adapter);
            entry.adapter = nullptr;
        }
    }
    lora_adapters_.clear();
    RAC_LOG_INFO("LLM.LlamaCpp", "All LoRA adapters cleared");
}

nlohmann::json LlamaCppTextGeneration::get_lora_info() const {
    std::lock_guard<std::mutex> lock(mutex_);

    nlohmann::json adapters = nlohmann::json::array();
    for (const auto& entry : lora_adapters_) {
        nlohmann::json adapter_info;
        adapter_info["path"] = entry.path;
        adapter_info["scale"] = entry.scale;
        adapter_info["applied"] = entry.applied;
        adapters.push_back(adapter_info);
    }
    return adapters;
}

}  // namespace runanywhere

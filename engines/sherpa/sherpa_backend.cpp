/**
 * Sherpa-ONNX Backend Implementation
 *
 * Owns STT, TTS, and VAD primitives backed by Sherpa-ONNX.
 *
 * WARNING: The SherpaOnnx*Config structs used here MUST match the prebuilt
 * libsherpa-onnx-c-api binary exactly (same version of c-api.h). A mismatch
 * can crash because the C ABI struct layouts are version-sensitive.
 */

#include "sherpa_backend.h"

#include "sherpa_model_inspector.h"

#include "core/internal/platform_compat.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

#ifdef _WIN32
#include <direct.h>  // for _mkdir
#else
#include <unistd.h>  // for symlink/readlink/unlink (espeak data-dir path shortening)
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>  // for std::hash (short espeak symlink name)
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"

// Direct logcat tag for confidence diagnostics. RAC_LOG_* routes through the
// platform adapter to System.out and is easy to miss / filter; __android_log
// puts these under a clean "SherpaConf" tag so `adb logcat -s SherpaConf`
// shows them reliably. Gated to debug builds (NDEBUG is defined in release) so
// production stays quiet; flip on by building Debug or defining SHERPA_CONF_VERBOSE.
#if defined(__ANDROID__) && (!defined(NDEBUG) || defined(SHERPA_CONF_VERBOSE))
#include <android/log.h>
#define SHERPA_CONF_LOG(...) __android_log_print(ANDROID_LOG_INFO, "SherpaConf", __VA_ARGS__)
#else
#define SHERPA_CONF_LOG(...) ((void)0)
#endif

#if defined(__EMSCRIPTEN__)
// Default 2 threads on Web: pthread pool exists for ORT/Sherpa ABI; recognizer
// compute was historically forced to 1. Apps can raise via rac_sherpa_set_wasm_compute.
namespace {
std::atomic<int32_t> g_wasm_num_threads{2};
std::mutex g_wasm_provider_mu;
#if defined(RAC_WASM_ONNX_WEBGPU)
std::string g_wasm_provider{"webgpu"};
#else
std::string g_wasm_provider{"cpu"};
#endif
}  // namespace

extern "C" int rac_sherpa_set_wasm_compute(int32_t num_threads, const char* provider) {
    if (num_threads > 0) {
        g_wasm_num_threads.store(std::min(num_threads, 8), std::memory_order_relaxed);
    }
    if (provider != nullptr && provider[0] != '\0') {
        std::lock_guard<std::mutex> lock(g_wasm_provider_mu);
        if (std::strcmp(provider, "webgpu") == 0 || std::strcmp(provider, "cpu") == 0) {
            g_wasm_provider = provider;
        }
    }
    return 0;
}
#endif

namespace runanywhere {
namespace {

int32_t resolve_sherpa_num_threads() {
#if defined(__EMSCRIPTEN__)
    const int32_t n = g_wasm_num_threads.load(std::memory_order_relaxed);
    return n > 0 ? std::min(n, 8) : 1;
#else
    return 2;
#endif
}

std::string resolve_sherpa_provider() {
#if defined(__EMSCRIPTEN__)
    std::lock_guard<std::mutex> lock(g_wasm_provider_mu);
    return g_wasm_provider;
#else
    return "cpu";
#endif
}

}  // namespace

// =============================================================================
// SherpaBackend Implementation
// =============================================================================

SherpaBackend::SherpaBackend() {}

SherpaBackend::~SherpaBackend() {
    cleanup();
}

bool SherpaBackend::initialize(const nlohmann::json& config) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (initialized_) {
        return true;
    }

    config_ = config;
    create_capabilities();
    initialized_ = true;
    return true;
}

bool SherpaBackend::is_initialized() const {
    return initialized_;
}

void SherpaBackend::cleanup() {
    std::lock_guard<std::mutex> lock(mutex_);

    stt_.reset();
    tts_.reset();
    vad_.reset();
    initialized_ = false;
}

DeviceType SherpaBackend::get_device_type() const {
    return DeviceType::CPU;
}

size_t SherpaBackend::get_memory_usage() const {
    return 0;
}

void SherpaBackend::create_capabilities() {
    stt_ = std::make_unique<SherpaSTT>(this);

#if SHERPA_ONNX_AVAILABLE
    tts_ = std::make_unique<SherpaTTS>(this);
    vad_ = std::make_unique<SherpaVAD>(this);
#endif
}

// =============================================================================
// SherpaSTT Implementation
// =============================================================================

#if SHERPA_ONNX_AVAILABLE
namespace {

// Nemotron's prompt-aware streaming encoder needs the same context padding as
// Sherpa-ONNX's canonical online client. Without the tail, InputFinished can
// leave the last token undecoded (for example, dropping "gold" from the pinned
// English fixture). Keep this scoped to prompt-aware online models so existing
// transducer timing and endpoint behavior are unchanged.
constexpr float kPromptedOnlineLeftPaddingSeconds = 0.3f;
constexpr float kPromptedOnlineTailPaddingSeconds = 0.8f;

// Whether THIS build can re-pin a language on an already-created stream.
// Only the online transducer API exposes it, and only on Sherpa headers new
// enough to declare SherpaOnnxOnlineStreamSetOption. Everywhere else the
// language is frozen when the recognizer is built, so an explicit override
// would be accepted and then ignored — see
// sherpa_fixed_language_request_is_honored().
#if defined(SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION) && \
    SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION
constexpr bool kOnlineStreamLanguageConfigurable = true;
#else
constexpr bool kOnlineStreamLanguageConfigurable = false;
#endif

void accept_online_silence(const SherpaOnnxOnlineStream* stream, int sample_rate,
                           float duration_seconds) {
    if (!stream || sample_rate <= 0 || duration_seconds <= 0.0f) {
        return;
    }
    const int32_t sample_count =
        static_cast<int32_t>(duration_seconds * static_cast<float>(sample_rate));
    std::vector<float> silence(static_cast<size_t>(sample_count), 0.0f);
    SherpaOnnxOnlineStreamAcceptWaveform(stream, sample_rate, silence.data(), sample_count);
}

}  // namespace
#endif

SherpaSTT::SherpaSTT(SherpaBackend* backend) : backend_(backend) {}

SherpaSTT::~SherpaSTT() {
    unload_model();
}

bool SherpaSTT::is_ready() const {
#if SHERPA_ONNX_AVAILABLE
    return model_loaded_ && (sherpa_recognizer_ != nullptr || sherpa_online_recognizer_ != nullptr);
#else
    return model_loaded_;
#endif
}

bool SherpaSTT::load_model(const std::string& model_path, STTModelType model_type,
                           const nlohmann::json& config) {
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    for (auto& entry : sherpa_streams_) {
        if (entry.second.offline) {
            SherpaOnnxDestroyOfflineStream(entry.second.offline);
        }
        if (entry.second.online) {
            SherpaOnnxDestroyOnlineStream(entry.second.online);
        }
    }
    sherpa_streams_.clear();

    if (sherpa_recognizer_) {
        SherpaOnnxDestroyOfflineRecognizer(sherpa_recognizer_);
        sherpa_recognizer_ = nullptr;
    }
    if (sherpa_online_recognizer_) {
        SherpaOnnxDestroyOnlineRecognizer(sherpa_online_recognizer_);
        sherpa_online_recognizer_ = nullptr;
    }

    // The per-language LRU cache populated by transcribe()
    // belongs to the *previous* model. Without this teardown a swap from model A
    // to model B would leave A's recognizers parked in recognizer_cache_, and a
    // subsequent transcribe() with the cached language would silently reuse the
    // wrong-model recognizer (and leak A's ONNX-runtime sessions). Mirror the
    // unload_model() teardown so the cache is always coherent with the loaded
    // model.
    for (auto& entry : recognizer_cache_) {
        if (entry.second) {
            SherpaOnnxDestroyOfflineRecognizer(entry.second);
        }
    }
    recognizer_cache_.clear();
    recognizer_lru_.clear();

    model_type_ = model_type;
    recognizer_mode_ = SherpaRecognizerMode::Offline;
    uses_language_prompt_ = false;
    model_loaded_ = false;
    model_dir_ = model_path;

    RAC_LOG_INFO("Sherpa.STT", "Loading model from: %s", model_path.c_str());

    struct stat path_stat;
    if (stat(model_path.c_str(), &path_stat) != 0) {
        RAC_LOG_ERROR("Sherpa.STT", "Model path does not exist: %s", model_path.c_str());
        return false;
    }

    // Scan the model directory for files
    std::string encoder_path;
    std::string decoder_path;
    std::string joiner_path;
    std::string tokens_path;
    std::string nemo_ctc_model_path;  // Single-file CTC model (model.int8.onnx or
                                      // model.onnx)

    if (S_ISDIR(path_stat.st_mode)) {
        DIR* dir = opendir(model_path.c_str());
        if (!dir) {
            RAC_LOG_ERROR("Sherpa.STT", "Cannot open model directory: %s", model_path.c_str());
            return false;
        }

        // Iteration order from readdir() is filesystem-dependent. To make
        // model discovery deterministic across devices/extractions, we
        // remember candidates separately and pick the preferred variant
        // after the scan. Concretely: when both `*-encoder.onnx` and
        // `*-encoder.int8.onnx` (quantized) exist (which is the case for
        // Sherpa-ONNX Whisper archives like `sherpa-onnx-whisper-tiny.en`
        // that ship `tiny.en-encoder.onnx` AND `tiny.en-encoder.int8.onnx`),
        // we prefer the int8 variant because it is what Sherpa-ONNX
        // recommends for on-device inference (smaller, faster, identical
        // accuracy on Whisper-tiny) and matches what the Voice Assistant
        // path successfully loads. Without this preference, the
        // standalone STT path sometimes ended up with the
        // fp32 encoder paired against an int8 decoder (or vice versa) and
        // SherpaOnnxCreateOfflineRecognizer rejected the mismatched pair
        // → -111 RAC_ERROR_MODEL_LOAD_FAILED within ~5 ms.
        std::string encoder_fp32, encoder_int8;
        std::string decoder_fp32, decoder_int8;
        std::string joiner_fp32, joiner_int8;

        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string filename = entry->d_name;
            if (filename == "." || filename == "..")
                continue;
            std::string full_path = model_path + "/" + filename;

            // Match *.onnx files containing "encoder" / "decoder" as a
            // substring (handles the `tiny.en-encoder.onnx` /
            // `tiny.en-encoder.int8.onnx` prefixed naming Sherpa-ONNX uses
            // upstream). Splitting fp32/int8 makes the pairing decision
            // explicit instead of relying on directory-iteration order.
            bool is_onnx = filename.size() > 5 && filename.substr(filename.size() - 5) == ".onnx";
            bool is_int8 = filename.find(".int8.onnx") != std::string::npos;

            if (is_onnx && filename.find("encoder") != std::string::npos) {
                if (is_int8) {
                    encoder_int8 = full_path;
                } else {
                    encoder_fp32 = full_path;
                }
                RAC_LOG_DEBUG("Sherpa.STT", "Found encoder candidate: %s", full_path.c_str());
            } else if (is_onnx && filename.find("decoder") != std::string::npos) {
                if (is_int8) {
                    decoder_int8 = full_path;
                } else {
                    decoder_fp32 = full_path;
                }
                RAC_LOG_DEBUG("Sherpa.STT", "Found decoder candidate: %s", full_path.c_str());
            } else if (is_onnx && filename.find("joiner") != std::string::npos) {
                if (is_int8) {
                    joiner_int8 = full_path;
                } else {
                    joiner_fp32 = full_path;
                }
                RAC_LOG_DEBUG("Sherpa.STT", "Found joiner candidate: %s", full_path.c_str());
            } else if (filename == "tokens.txt" || (filename.find("tokens") != std::string::npos &&
                                                    filename.find(".txt") != std::string::npos)) {
                tokens_path = full_path;
                RAC_LOG_DEBUG("Sherpa.STT", "Found tokens: %s", tokens_path.c_str());
            } else if ((filename == "model.int8.onnx" || filename == "model.onnx") &&
                       encoder_fp32.empty() && encoder_int8.empty()) {
                // Single-file model (NeMo CTC, etc.) - prefer int8 if both exist
                if (filename == "model.int8.onnx" || nemo_ctc_model_path.empty()) {
                    nemo_ctc_model_path = full_path;
                    RAC_LOG_DEBUG("Sherpa.STT", "Found single-file model: %s",
                                  nemo_ctc_model_path.c_str());
                }
            }
        }
        closedir(dir);

        // Pair/triple selection: prefer a complete matching int8 transducer
        // triple when a joiner is present, then a complete fp32 triple. For
        // encoder/decoder families (Whisper and Canary), prefer a matching
        // int8 pair and then a matching fp32 pair. Never intentionally mix
        // quantization variants because Sherpa-ONNX requires every component
        // to come from the same export.
        if (!encoder_int8.empty() && !decoder_int8.empty() && !joiner_int8.empty()) {
            encoder_path = encoder_int8;
            decoder_path = decoder_int8;
            joiner_path = joiner_int8;
        } else if (!encoder_fp32.empty() && !decoder_fp32.empty() && !joiner_fp32.empty()) {
            encoder_path = encoder_fp32;
            decoder_path = decoder_fp32;
            joiner_path = joiner_fp32;
        } else if (!encoder_int8.empty() && !decoder_int8.empty()) {
            encoder_path = encoder_int8;
            decoder_path = decoder_int8;
        } else if (!encoder_fp32.empty() && !decoder_fp32.empty()) {
            encoder_path = encoder_fp32;
            decoder_path = decoder_fp32;
        } else {
            encoder_path = !encoder_int8.empty() ? encoder_int8 : encoder_fp32;
            decoder_path = !decoder_int8.empty() ? decoder_int8 : decoder_fp32;
            joiner_path = !joiner_int8.empty() ? joiner_int8 : joiner_fp32;
        }

        if (encoder_path.empty()) {
            std::string test_path = model_path + "/encoder.onnx";
            if (stat(test_path.c_str(), &path_stat) == 0) {
                encoder_path = test_path;
            }
        }
        if (decoder_path.empty()) {
            std::string test_path = model_path + "/decoder.onnx";
            if (stat(test_path.c_str(), &path_stat) == 0) {
                decoder_path = test_path;
            }
        }
        if (tokens_path.empty()) {
            std::string test_path = model_path + "/tokens.txt";
            if (stat(test_path.c_str(), &path_stat) == 0) {
                tokens_path = test_path;
            }
        }
    } else {
        encoder_path = model_path;
        size_t last_slash = model_path.find_last_of('/');
        if (last_slash != std::string::npos) {
            std::string dir = model_path.substr(0, last_slash);
            model_dir_ = dir;
            decoder_path = dir + "/decoder.onnx";
            tokens_path = dir + "/tokens.txt";
        }
    }

    language_ = "en";
    if (config.contains("language")) {
        language_ = config["language"].get<std::string>();
    }

    // Auto-detect the exact Sherpa model contract from the complete artifact
    // layout. This is intentionally structure-first: "parakeet" and "nemo"
    // occur in CTC, transducer, and Canary package names, so treating either
    // keyword as synonymous with CTC misroutes valid encoder/decoder/joiner
    // bundles into the single-file NeMo CTC slot.
    std::string lower_model_path = model_path;
    std::transform(lower_model_path.begin(), lower_model_path.end(), lower_model_path.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const bool has_encoder_decoder = !encoder_path.empty() && !decoder_path.empty();
    const bool has_transducer_triple = has_encoder_decoder && !joiner_path.empty();
    const bool has_single_model = !nemo_ctc_model_path.empty();
    if (has_transducer_triple) {
        model_type_ = STTModelType::TRANSDUCER;
        RAC_LOG_INFO("Sherpa.STT", "Auto-detected offline transducer model type");
    } else if (has_encoder_decoder && lower_model_path.find("canary") != std::string::npos) {
        model_type_ = STTModelType::CANARY;
        RAC_LOG_INFO("Sherpa.STT", "Auto-detected NeMo Canary model type");
    } else if (model_type_ == STTModelType::NEMO_CTC ||
               ((!has_encoder_decoder && has_single_model) ||
                (has_single_model && lower_model_path.find("ctc") != std::string::npos))) {
        model_type_ = STTModelType::NEMO_CTC;
        RAC_LOG_INFO("Sherpa.STT", "Auto-detected NeMo CTC model type");
    }

    // Branch based on model type
    const bool is_nemo_ctc = (model_type_ == STTModelType::NEMO_CTC);
    const bool is_transducer = (model_type_ == STTModelType::TRANSDUCER);
    const bool is_canary = (model_type_ == STTModelType::CANARY);

    if (is_nemo_ctc) {
        // NeMo CTC: single model file + tokens
        if (nemo_ctc_model_path.empty()) {
            RAC_LOG_ERROR("Sherpa.STT",
                          "NeMo CTC model file not found (model.int8.onnx or "
                          "model.onnx) in: %s",
                          model_path.c_str());
            return false;
        }
        RAC_LOG_INFO("Sherpa.STT", "NeMo CTC model: %s", nemo_ctc_model_path.c_str());
        RAC_LOG_INFO("Sherpa.STT", "Tokens: %s", tokens_path.c_str());
    } else {
        // Whisper/Canary: encoder + decoder. Transducer additionally owns a
        // joiner graph.
        RAC_LOG_INFO("Sherpa.STT", "Encoder: %s", encoder_path.c_str());
        RAC_LOG_INFO("Sherpa.STT", "Decoder: %s", decoder_path.c_str());
        if (is_transducer) {
            RAC_LOG_INFO("Sherpa.STT", "Joiner: %s", joiner_path.c_str());
        }
        RAC_LOG_INFO("Sherpa.STT", "Tokens: %s", tokens_path.c_str());
    }
    RAC_LOG_INFO("Sherpa.STT", "Language: %s", language_.c_str());

    // Validate required files
    if (!is_nemo_ctc) {
        if (stat(encoder_path.c_str(), &path_stat) != 0) {
            RAC_LOG_ERROR("Sherpa.STT", "Encoder file not found: %s", encoder_path.c_str());
            return false;
        }
        if (stat(decoder_path.c_str(), &path_stat) != 0) {
            RAC_LOG_ERROR("Sherpa.STT", "Decoder file not found: %s", decoder_path.c_str());
            return false;
        }
        if (is_transducer && stat(joiner_path.c_str(), &path_stat) != 0) {
            RAC_LOG_ERROR("Sherpa.STT", "Transducer joiner file not found: %s",
                          joiner_path.c_str());
            return false;
        }
    }
    if (stat(tokens_path.c_str(), &path_stat) != 0) {
        RAC_LOG_ERROR("Sherpa.STT", "Tokens file not found: %s", tokens_path.c_str());
        return false;
    }

    // Keep path strings in members so config pointers stay valid for recognizer
    // lifetime
    encoder_path_ = encoder_path;
    decoder_path_ = decoder_path;
    joiner_path_ = joiner_path;
    tokens_path_ = tokens_path;
    nemo_ctc_model_path_ = nemo_ctc_model_path;

    if (is_transducer) {
        const auto encoder_contract =
            rac::backends::sherpa::inspect_sherpa_onnx_encoder(encoder_path_);
        if (encoder_contract.kind ==
            rac::backends::sherpa::SherpaOnnxEncoderKind::OnlineTransducer) {
            recognizer_mode_ = SherpaRecognizerMode::OnlineTransducer;
            uses_language_prompt_ = encoder_contract.uses_language_prompt;
            RAC_LOG_INFO("Sherpa.STT",
                         "Detected online transducer encoder contract (language_prompt=%d)",
                         uses_language_prompt_ ? 1 : 0);
        } else if (encoder_contract.kind == rac::backends::sherpa::SherpaOnnxEncoderKind::Unknown) {
            RAC_LOG_WARNING("Sherpa.STT",
                            "Could not inspect encoder graph inputs; preserving offline "
                            "transducer routing");
        }
    }

    if (uses_language_prompt_) {
        const char* runtime_version = SherpaOnnxGetVersionStr();
        if (!runtime_version ||
            !rac::backends::sherpa::sherpa_runtime_version_at_least(runtime_version, 1, 13, 5)) {
            // The corrected NeMo streaming-transducer greedy decoder first
            // shipped in 1.13.5. A 1.13.4 runtime can load this graph but does
            // not decode it correctly, so accepting it here would be unsafe.
            const std::string detail =
                "Nemotron 3.5 prompted streaming ASR requires Sherpa-ONNX >= 1.13.5; "
                "packaged runtime is " +
                std::string(runtime_version ? runtime_version : "unknown");
            RAC_LOG_ERROR("Sherpa.STT", "%s", detail.c_str());
            rac_error_set_details(detail.c_str());
            return false;
        }
    }

    const bool recognizer_built = recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer
                                      ? build_online_recognizer_locked()
                                      : build_offline_recognizer_locked();
    if (!recognizer_built) {
        return false;
    }

    const char* loaded_type = recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer
                                  ? "online transducer"
                              : is_nemo_ctc   ? "NeMo CTC"
                              : is_transducer ? "offline transducer"
                              : is_canary     ? "NeMo Canary"
                                              : "Whisper";
    RAC_LOG_INFO("Sherpa.STT", "STT model loaded successfully (%s)", loaded_type);
    model_loaded_ = true;
    return true;

#else
    RAC_LOG_ERROR("Sherpa.STT", "Sherpa-ONNX not available - streaming STT disabled");
    return false;
#endif
}

bool SherpaSTT::build_offline_recognizer_locked() {
#if SHERPA_ONNX_AVAILABLE
    // Tear down any prior recognizer so we can rebuild with the current
    // `language_` setting. Used both by load_model() and by transcribe() when
    // the per-call language differs from what the recognizer was last built
    // with.
    if (sherpa_recognizer_) {
        SherpaOnnxDestroyOfflineRecognizer(sherpa_recognizer_);
        sherpa_recognizer_ = nullptr;
    }

    const bool is_nemo_ctc = (model_type_ == STTModelType::NEMO_CTC);
    const bool is_transducer = (model_type_ == STTModelType::TRANSDUCER);
    const bool is_canary = (model_type_ == STTModelType::CANARY);

    // Initialize all config fields explicitly to avoid any uninitialized pointer
    // issues. The struct layout MUST match the prebuilt libsherpa-onnx-c-api.so
    // version (SHERPA_ONNX_VERSION_* in core/VERSIONS).
    SherpaOnnxOfflineRecognizerConfig recognizer_config;
    memset(&recognizer_config, 0, sizeof(recognizer_config));

    recognizer_config.feat_config.sample_rate = 16000;
    recognizer_config.feat_config.feature_dim = 80;

    // Zero out all model slots
    recognizer_config.model_config.transducer.encoder = "";
    recognizer_config.model_config.transducer.decoder = "";
    recognizer_config.model_config.transducer.joiner = "";
    recognizer_config.model_config.paraformer.model = "";
    recognizer_config.model_config.nemo_ctc.model = "";
    recognizer_config.model_config.tdnn.model = "";
    recognizer_config.model_config.whisper.encoder = "";
    recognizer_config.model_config.whisper.decoder = "";
    recognizer_config.model_config.whisper.language = "";
    recognizer_config.model_config.whisper.task = "";
    recognizer_config.model_config.whisper.tail_paddings = -1;

    if (is_nemo_ctc) {
        recognizer_config.model_config.nemo_ctc.model = nemo_ctc_model_path_.c_str();
        recognizer_config.model_config.model_type = "nemo_ctc";

        RAC_LOG_INFO("Sherpa.STT", "Configuring NeMo CTC recognizer");
    } else if (is_transducer) {
        recognizer_config.model_config.transducer.encoder = encoder_path_.c_str();
        recognizer_config.model_config.transducer.decoder = decoder_path_.c_str();
        recognizer_config.model_config.transducer.joiner = joiner_path_.c_str();
        recognizer_config.model_config.model_type = "nemo_transducer";
        RAC_LOG_INFO("Sherpa.STT", "Configuring offline NeMo transducer recognizer");
    } else if (is_canary) {
        recognizer_config.model_config.canary.encoder = encoder_path_.c_str();
        recognizer_config.model_config.canary.decoder = decoder_path_.c_str();
        recognizer_config.model_config.canary.src_lang = language_.c_str();
        recognizer_config.model_config.canary.tgt_lang = language_.c_str();
        recognizer_config.model_config.canary.use_pnc = 1;
        recognizer_config.model_config.model_type = "";
        RAC_LOG_INFO("Sherpa.STT", "Configuring NeMo Canary recognizer (src=%s, tgt=%s)",
                     language_.c_str(), language_.c_str());
    } else {
        recognizer_config.model_config.whisper.encoder = encoder_path_.c_str();
        recognizer_config.model_config.whisper.decoder = decoder_path_.c_str();
        // Whisper auto-detects language when whisper.language == "". That's the
        // mode we use when the caller passes detect_language=true.
        recognizer_config.model_config.whisper.language = language_.c_str();
        recognizer_config.model_config.whisper.task = "transcribe";
        recognizer_config.model_config.model_type = "whisper";
    }

    recognizer_config.model_config.tokens = tokens_path_.c_str();
    // Web: pthread/shared-memory enabled for ORT+Sherpa atomics ABI. Thread
    // count is configurable (default 2); see rac_sherpa_set_wasm_compute.
    recognizer_config.model_config.num_threads = resolve_sherpa_num_threads();
    // Sherpa routes its debug dump through stderr, which browsers expose as a
    // console error even for a valid configuration. RACommons already logs
    // the resolved paths and typed creation failures; keep upstream debug
    // disabled so successful model loads do not emit false error diagnostics.
    recognizer_config.model_config.debug = 0;
    const std::string provider = resolve_sherpa_provider();
    recognizer_config.model_config.provider = provider.c_str();

    recognizer_config.model_config.modeling_unit = "cjkchar";
    recognizer_config.model_config.bpe_vocab = "";
    recognizer_config.model_config.telespeech_ctc = "";

    recognizer_config.model_config.sense_voice.model = "";
    recognizer_config.model_config.sense_voice.language = "";

    recognizer_config.model_config.moonshine.preprocessor = "";
    recognizer_config.model_config.moonshine.encoder = "";
    recognizer_config.model_config.moonshine.uncached_decoder = "";
    recognizer_config.model_config.moonshine.cached_decoder = "";

    recognizer_config.model_config.fire_red_asr.encoder = "";
    recognizer_config.model_config.fire_red_asr.decoder = "";

    recognizer_config.model_config.dolphin.model = "";
    recognizer_config.model_config.zipformer_ctc.model = "";

    recognizer_config.model_config.wenet_ctc.model = "";
    recognizer_config.model_config.omnilingual.model = "";

    // Any newer model slots (e.g. medasr, funasr_nano) are already
    // zero-initialized by the memset above; explicit assignments here are
    // limited to the slots we actively populate.

    recognizer_config.lm_config.model = "";
    recognizer_config.lm_config.scale = 1.0f;

    recognizer_config.decoding_method = "greedy_search";
    recognizer_config.max_active_paths = 4;
    recognizer_config.hotwords_file = "";
    recognizer_config.hotwords_score = 1.5f;
    recognizer_config.blank_penalty = 0.0f;
    recognizer_config.rule_fsts = "";
    recognizer_config.rule_fars = "";

    recognizer_config.hr.dict_dir = "";
    recognizer_config.hr.lexicon = "";
    recognizer_config.hr.rule_fsts = "";

    const char* recognizer_type = is_nemo_ctc     ? "NeMo CTC"
                                  : is_transducer ? "offline transducer"
                                  : is_canary     ? "NeMo Canary"
                                                  : "Whisper";
    RAC_LOG_INFO("Sherpa.STT", "Creating SherpaOnnxOfflineRecognizer (%s, lang=\"%s\")...",
                 recognizer_type, language_.c_str());

    try {
        sherpa_recognizer_ = SherpaOnnxCreateOfflineRecognizer(&recognizer_config);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("Sherpa.STT", "SherpaOnnxCreateOfflineRecognizer threw: %s", e.what());
        return false;
    } catch (...) {
        RAC_LOG_ERROR("Sherpa.STT", "SherpaOnnxCreateOfflineRecognizer threw");
        return false;
    }

    if (!sherpa_recognizer_) {
        RAC_LOG_ERROR("Sherpa.STT", "Failed to create SherpaOnnxOfflineRecognizer");
        return false;
    }
    return true;
#else
    return false;
#endif
}

bool SherpaSTT::build_online_recognizer_locked() {
#if SHERPA_ONNX_AVAILABLE
    if (sherpa_online_recognizer_) {
        SherpaOnnxDestroyOnlineRecognizer(sherpa_online_recognizer_);
        sherpa_online_recognizer_ = nullptr;
    }

    SherpaOnnxOnlineRecognizerConfig recognizer_config;
    memset(&recognizer_config, 0, sizeof(recognizer_config));

    recognizer_config.feat_config.sample_rate = 16000;
    recognizer_config.feat_config.feature_dim = 80;
    recognizer_config.model_config.transducer.encoder = encoder_path_.c_str();
    recognizer_config.model_config.transducer.decoder = decoder_path_.c_str();
    recognizer_config.model_config.transducer.joiner = joiner_path_.c_str();
    recognizer_config.model_config.tokens = tokens_path_.c_str();
    recognizer_config.model_config.num_threads = resolve_sherpa_num_threads();
    const std::string provider = resolve_sherpa_provider();
    recognizer_config.model_config.provider = provider.c_str();
    recognizer_config.model_config.debug = 0;
    // Sherpa auto-detects NeMo transducers from the decoder graph contract.
    // An explicit model_type would bypass that model-family detection.
    recognizer_config.model_config.model_type = "";
    recognizer_config.model_config.modeling_unit = "cjkchar";
    recognizer_config.model_config.bpe_vocab = "";

    recognizer_config.decoding_method = "greedy_search";
    recognizer_config.max_active_paths = 4;
    recognizer_config.enable_endpoint = 1;
    recognizer_config.rule1_min_trailing_silence = 2.4f;
    recognizer_config.rule2_min_trailing_silence = 1.2f;
    recognizer_config.rule3_min_utterance_length = 20.0f;
    recognizer_config.hotwords_file = "";
    recognizer_config.hotwords_score = 1.5f;
    recognizer_config.ctc_fst_decoder_config.graph = "";
    recognizer_config.ctc_fst_decoder_config.max_active = 3000;
    recognizer_config.rule_fsts = "";
    recognizer_config.rule_fars = "";
    recognizer_config.blank_penalty = 0.0f;
    recognizer_config.hotwords_buf = nullptr;
    recognizer_config.hotwords_buf_size = 0;
    recognizer_config.hr.dict_dir = "";
    recognizer_config.hr.lexicon = "";
    recognizer_config.hr.rule_fsts = "";

    RAC_LOG_INFO("Sherpa.STT", "Creating SherpaOnnxOnlineRecognizer...");
    try {
        sherpa_online_recognizer_ = SherpaOnnxCreateOnlineRecognizer(&recognizer_config);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("Sherpa.STT", "SherpaOnnxCreateOnlineRecognizer threw: %s", e.what());
        return false;
    } catch (...) {
        RAC_LOG_ERROR("Sherpa.STT", "SherpaOnnxCreateOnlineRecognizer threw");
        return false;
    }

    if (!sherpa_online_recognizer_) {
        RAC_LOG_ERROR("Sherpa.STT", "Failed to create SherpaOnnxOnlineRecognizer");
        return false;
    }
    return true;
#else
    return false;
#endif
}

bool SherpaSTT::is_model_loaded() const {
    return model_loaded_;
}

bool SherpaSTT::unload_model() {
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    for (auto& pair : sherpa_streams_) {
        if (pair.second.offline) {
            SherpaOnnxDestroyOfflineStream(pair.second.offline);
        }
        if (pair.second.online) {
            SherpaOnnxDestroyOnlineStream(pair.second.online);
        }
    }
    sherpa_streams_.clear();

    if (sherpa_recognizer_) {
        SherpaOnnxDestroyOfflineRecognizer(sherpa_recognizer_);
        sherpa_recognizer_ = nullptr;
    }
    if (sherpa_online_recognizer_) {
        SherpaOnnxDestroyOnlineRecognizer(sherpa_online_recognizer_);
        sherpa_online_recognizer_ = nullptr;
    }

    // Also destroy any cached per-language recognizers parked
    // by transcribe() when callers alternated languages.
    for (auto& entry : recognizer_cache_) {
        if (entry.second) {
            SherpaOnnxDestroyOfflineRecognizer(entry.second);
        }
    }
    recognizer_cache_.clear();
    recognizer_lru_.clear();
#endif

    model_loaded_ = false;
    recognizer_mode_ = SherpaRecognizerMode::Offline;
    uses_language_prompt_ = false;
    return true;
}

STTModelType SherpaSTT::get_model_type() const {
    return model_type_;
}

std::string SherpaSTT::resolve_request_language(bool detect_language,
                                                const std::string& requested_language,
                                                const char* whisper_auto_token) const {
    const std::string resolved = sherpa_resolve_request_language(
        model_type_, language_, detect_language, requested_language, whisper_auto_token);
    if (detect_language && model_type_ != STTModelType::WHISPER) {
        // Unset language on the public STT proto means auto-detect. Whisper
        // honors that; Canary (en/es/de/fr) and every other recognizer do not.
        // Falling back to the loaded language is what `stt.transcribe(pcm)`
        // without a language pin must do — returning LanguageNotSupported
        // made Canary look broken after a successful load.
        RAC_LOG_DEBUG("Sherpa.STT",
                      "Language auto-detect is Whisper-only; using loaded language \"%s\"",
                      resolved.c_str());
    }
    return resolved;
}

bool SherpaSTT::per_stream_language_configurable() const {
#if SHERPA_ONNX_AVAILABLE
    return recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer &&
           kOnlineStreamLanguageConfigurable && uses_language_prompt_;
#else
    return false;
#endif
}

STTResult SherpaSTT::transcribe(const STTRequest& request, SherpaSttStatus* out_status) {
    STTResult result;
    // Default to success; each failure path below overwrites this before
    // returning. set_status() is a no-op when the caller passed nullptr.
    auto set_status = [out_status](SherpaSttStatus s) {
        if (out_status) {
            *out_status = s;
        }
    };
    set_status(SherpaSttStatus::Ok);

#if SHERPA_ONNX_AVAILABLE
    // Lock for the lifetime of this call so we can safely (a) honor a per-call
    // language change by rebuilding the recognizer and (b) use the recognizer
    // without racing other callers who might rebuild/destroy it.
    std::lock_guard<std::mutex> lock(mutex_);

    if ((!sherpa_recognizer_ && !sherpa_online_recognizer_) || !model_loaded_) {
        RAC_LOG_ERROR("Sherpa.STT", "STT not ready for transcription");
        set_status(SherpaSttStatus::ModelNotLoaded);
        return result;
    }

    if (recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer) {
        if (!sherpa_online_recognizer_) {
            set_status(SherpaSttStatus::ModelNotLoaded);
            return result;
        }

        // When the language cannot be re-pinned per stream, this recognizer
        // decodes with its build-time language. Refuse an explicit override
        // rather than return text in a language the caller did not ask for.
        if (!per_stream_language_configurable() &&
            !sherpa_fixed_language_request_is_honored(language_, request.language)) {
            RAC_LOG_WARNING("Sherpa.STT",
                            "Per-call language=\"%s\" cannot be honored: this online recognizer "
                            "decodes with its load-time language \"%s\"",
                            request.language.c_str(), language_.c_str());
            set_status(SherpaSttStatus::LanguageNotSupported);
            return result;
        }

        const SherpaOnnxOnlineStream* stream =
            SherpaOnnxCreateOnlineStream(sherpa_online_recognizer_);
        if (!stream) {
            RAC_LOG_ERROR("Sherpa.STT", "Failed to create online stream");
            set_status(SherpaSttStatus::StreamCreationFailed);
            return result;
        }

        std::string stream_language = resolve_request_language(
            request.detect_language, request.language, "auto");
#if defined(SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION) && \
    SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION
        SherpaOnnxOnlineStreamSetOption(stream, "language", stream_language.c_str());
#else
        (void)stream_language;  // recognizer already pinned language_ at load time
#endif
        if (uses_language_prompt_) {
            accept_online_silence(stream, request.sample_rate,
                                  kPromptedOnlineLeftPaddingSeconds);
        }
        SherpaOnnxOnlineStreamAcceptWaveform(stream, request.sample_rate,
                                             request.audio_samples.data(),
                                             static_cast<int32_t>(request.audio_samples.size()));
        if (uses_language_prompt_) {
            accept_online_silence(stream, request.sample_rate,
                                  kPromptedOnlineTailPaddingSeconds);
        }
        SherpaOnnxOnlineStreamInputFinished(stream);
        while (SherpaOnnxIsOnlineStreamReady(sherpa_online_recognizer_, stream)) {
            SherpaOnnxDecodeOnlineStream(sherpa_online_recognizer_, stream);
        }

        const SherpaOnnxOnlineRecognizerResult* recognizer_result =
            SherpaOnnxGetOnlineStreamResult(sherpa_online_recognizer_, stream);
        if (recognizer_result && recognizer_result->text) {
            result.text = recognizer_result->text;
        }
        if (recognizer_result) {
            SherpaOnnxDestroyOnlineRecognizerResult(recognizer_result);
        }
        if (stream_language != "auto") {
            result.detected_language = stream_language;
        }
        result.confidence = std::numeric_limits<float>::quiet_NaN();
        SherpaOnnxDestroyOnlineStream(stream);
        return result;
    }

    // The recognizer is built once with `language_` (default "en"). Honor a
    // per-call language by rebuilding models that expose a language field.
    // Whisper accepts an empty language for auto-detect. Canary requires an
    // explicit source/target language; its exact RunAnywhere bundle supports
    // en/es/de/fr. Other recognizers are fixed-language at this layer.
    // detect_language on a non-Whisper model falls back to the loaded language
    // rather than failing — public STT leaves language unset to mean "auto".
    std::string desired_language =
        resolve_request_language(request.detect_language, request.language, "");

    if (desired_language != language_) {
        const bool language_configurable =
            model_type_ == STTModelType::WHISPER || model_type_ == STTModelType::CANARY;
        if (!language_configurable) {
            RAC_LOG_WARNING("Sherpa.STT",
                            "Per-call language='%s' (detect=%d) not supported for "
                            "this recognizer; rejecting request",
                            request.language.c_str(), request.detect_language ? 1 : 0);
            set_status(SherpaSttStatus::LanguageNotSupported);
            return result;
        }
        if (model_type_ == STTModelType::CANARY && desired_language != "en" &&
            desired_language != "es" && desired_language != "de" && desired_language != "fr") {
            RAC_LOG_WARNING("Sherpa.STT", "Canary language '%s' is outside en/es/de/fr",
                            desired_language.c_str());
            set_status(SherpaSttStatus::LanguageNotSupported);
            return result;
        }

        // Cache recognizers by language with a small LRU so a
        // caller alternating between languages does not pay the multi-second
        // SherpaOnnxCreateOfflineRecognizer cost on every utterance.
        //
        // Strategy: park the current recognizer in the cache under its current
        // language key, then try to fetch the desired-language recognizer from
        // the cache. Only on a cache miss do we incur a fresh build.
        const std::string previous_language = language_;

        // Park the in-use recognizer in the cache under its current language so
        // subsequent calls to the same language hit the cache. Touch LRU.
        if (sherpa_recognizer_) {
            recognizer_cache_[previous_language] = sherpa_recognizer_;
            recognizer_lru_.remove(previous_language);
            recognizer_lru_.push_front(previous_language);
            sherpa_recognizer_ = nullptr;
        }

        // Cache hit? Reuse without rebuilding.
        auto hit = recognizer_cache_.find(desired_language);
        if (hit != recognizer_cache_.end()) {
            sherpa_recognizer_ = hit->second;
            recognizer_cache_.erase(hit);
            recognizer_lru_.remove(desired_language);
            language_ = desired_language;
            RAC_LOG_INFO("Sherpa.STT", "Reusing cached recognizer for language=\"%s\"",
                         desired_language.c_str());
        } else {
            // Cache miss: build a fresh recognizer. build_offline_recognizer_locked
            // first destroys sherpa_recognizer_ (already null here, so it's a
            // no-op) and then constructs a new one using language_.
            language_ = desired_language;
            if (!build_offline_recognizer_locked()) {
                RAC_LOG_ERROR("Sherpa.STT",
                              "Failed to build recognizer for language=\"%s\"; "
                              "restoring previous \"%s\" from cache",
                              desired_language.c_str(), previous_language.c_str());
                // Recover the previous recognizer from the cache we just populated.
                auto prev_hit = recognizer_cache_.find(previous_language);
                if (prev_hit != recognizer_cache_.end()) {
                    sherpa_recognizer_ = prev_hit->second;
                    recognizer_cache_.erase(prev_hit);
                    recognizer_lru_.remove(previous_language);
                    language_ = previous_language;
                    set_status(SherpaSttStatus::LanguageNotSupported);
                    return result;
                }
                // Previous recognizer not in cache (initial build never ran or
                // already-evicted) — last-ditch rebuild for the previous language.
                language_ = previous_language;
                if (!build_offline_recognizer_locked()) {
                    model_loaded_ = false;
                    set_status(SherpaSttStatus::RecognizerBuildFailed);
                    return result;
                }
                set_status(SherpaSttStatus::LanguageNotSupported);
                return result;
            }
        }

        // Enforce LRU cap. recognizer_lru_ tracks recently-parked entries; evict
        // tail entries until the cache is within the cap. Note: the currently
        // active recognizer is NOT in the cache, so the cap bounds *idle*
        // recognizers. Peak transient resident count is
        // kRecognizerCacheCap + 2 — at this point we have (a) the freshly-built
        // active recognizer in `sherpa_recognizer_`, (b) up to kRecognizerCacheCap
        // legitimate idle entries in the cache, and (c) one stale entry that was
        // parked above but is about to be evicted in the loop below. The transient
        // (c) only exists between the park-step and this loop iteration; the
        // steady-state resident count after the loop is kRecognizerCacheCap + 1
        // (cap idle + 1 active).
        while (recognizer_cache_.size() > kRecognizerCacheCap) {
            if (recognizer_lru_.empty()) {
                break;
            }
            const std::string evict_key = recognizer_lru_.back();
            recognizer_lru_.pop_back();
            auto evict_it = recognizer_cache_.find(evict_key);
            if (evict_it != recognizer_cache_.end()) {
                if (evict_it->second) {
                    SherpaOnnxDestroyOfflineRecognizer(evict_it->second);
                }
                recognizer_cache_.erase(evict_it);
                RAC_LOG_DEBUG("Sherpa.STT",
                              "Evicted cached recognizer for language=\"%s\" (cap=%zu)",
                              evict_key.c_str(), kRecognizerCacheCap);
            }
        }
    }

    RAC_LOG_INFO("Sherpa.STT", "Transcribing %zu samples at %d Hz (lang=\"%s\")",
                 request.audio_samples.size(), request.sample_rate, language_.c_str());

    const SherpaOnnxOfflineStream* stream = SherpaOnnxCreateOfflineStream(sherpa_recognizer_);
    if (!stream) {
        RAC_LOG_ERROR("Sherpa.STT", "Failed to create offline stream");
        set_status(SherpaSttStatus::StreamCreationFailed);
        return result;
    }

    SherpaOnnxAcceptWaveformOffline(stream, request.sample_rate, request.audio_samples.data(),
                                    static_cast<int32_t>(request.audio_samples.size()));

    RAC_LOG_DEBUG("Sherpa.STT", "Decoding audio...");
    SherpaOnnxDecodeOfflineStream(sherpa_recognizer_, stream);

    const SherpaOnnxOfflineRecognizerResult* recognizer_result =
        SherpaOnnxGetOfflineStreamResult(stream);

    if (recognizer_result && recognizer_result->text) {
        result.text = recognizer_result->text;
        RAC_LOG_INFO("Sherpa.STT", "Transcription result: \"%s\"", result.text.c_str());

        if (recognizer_result->lang) {
            result.detected_language = recognizer_result->lang;
        }

        // Confidence = exp(mean(ys_log_probs)) from sherpa-onnx's per-token
        // log probabilities (populated by the patched whisper greedy decoder
        // and by transducer models). NaN when the model emits no per-token
        // probs, which the hybrid router reads as "no quality signal".
        //
        // The field is part of the upstream C API, but stock Whisper decoders
        // leave it null. The pinned Android build patches Whisper to populate
        // it. SHERPA_HEADER_HAS_YS_LOG_PROBS only protects builds using older
        // headers; the pointer check below is the runtime capability check.
#if defined(SHERPA_HEADER_HAS_YS_LOG_PROBS) && SHERPA_HEADER_HAS_YS_LOG_PROBS
        SHERPA_CONF_LOG(
            "fields: count=%d text_len=%zu lang=%s "
            "ys_log_probs=%s timestamps=%s tokens_arr=%s durations=%s",
            recognizer_result->count, result.text.size(),
            recognizer_result->lang ? recognizer_result->lang : "(null)",
            recognizer_result->ys_log_probs != nullptr ? "present" : "null",
            recognizer_result->timestamps != nullptr ? "present" : "null",
            recognizer_result->tokens_arr != nullptr ? "present" : "null",
            recognizer_result->durations != nullptr ? "present" : "null");
        SHERPA_CONF_LOG("result.json=%s",
                        recognizer_result->json ? recognizer_result->json : "(null)");

        if (recognizer_result->ys_log_probs != nullptr && recognizer_result->count > 0) {
            double sum = 0.0;
            for (int32_t i = 0; i < recognizer_result->count; ++i) {
                sum += recognizer_result->ys_log_probs[i];
            }
            result.confidence =
                static_cast<float>(std::exp(sum / static_cast<double>(recognizer_result->count)));
            SHERPA_CONF_LOG("computed confidence=%.4f from sum=%.4f over %d tokens",
                            result.confidence, sum, recognizer_result->count);
        } else {
            result.confidence = std::numeric_limits<float>::quiet_NaN();
            SHERPA_CONF_LOG("no per-token log probs -> confidence=NaN (no signal)");
        }
#else
        result.confidence = std::numeric_limits<float>::quiet_NaN();
        SHERPA_CONF_LOG("sherpa build has no ys_log_probs field -> confidence=NaN (no signal)");
#endif

        SherpaOnnxDestroyOfflineRecognizerResult(recognizer_result);
    } else {
        result.text = "";
        result.confidence = std::numeric_limits<float>::quiet_NaN();
        RAC_LOG_DEBUG("Sherpa.STT", "No transcription result (empty audio or silence)");
    }

    if (result.detected_language.empty() && !desired_language.empty()) {
        result.detected_language = desired_language;
    }

    SherpaOnnxDestroyOfflineStream(stream);

    return result;
#else
    RAC_LOG_ERROR("Sherpa.STT", "Sherpa-ONNX not available");
    // Refactor contract: report failure via the structured status out-param
    // (the rac_stt_sherpa.cpp caller switches on BackendUnavailable and returns
    // RAC_ERROR_INFERENCE_FAILED with text=nullptr) rather than the old
    // "[Error: ...]" sentinel string. Also flag confidence as NaN to match the
    // hybrid router's "no quality signal" convention used on the other empty
    // /unavailable paths above, in case result is inspected directly.
    set_status(SherpaSttStatus::BackendUnavailable);
    result.confidence = std::numeric_limits<float>::quiet_NaN();
    return result;
#endif
}

bool SherpaSTT::supports_streaming() const {
#if SHERPA_ONNX_AVAILABLE
    // Sherpa-ONNX supports chunked streaming for every loaded model via the
    // implemented create_stream/feed_audio/decode path (offline recognizers use
    // SherpaOnnxCreateOfflineStream for per-phrase decoding; online recognizers
    // use the streaming API). The engines refactor left this stubbed to false,
    // which made rac_stt_component_transcribe_stream reject Live mode with
    // RAC_ERROR_NOT_SUPPORTED (-236). Streaming is supported whenever the
    // recognizer is built.
    return true;
#else
    return false;
#endif
}

bool SherpaSTT::supports_persistent_streaming() const {
#if SHERPA_ONNX_AVAILABLE
    return model_loaded_ && recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer &&
           sherpa_online_recognizer_ != nullptr;
#else
    return false;
#endif
}

std::string SherpaSTT::create_stream(const nlohmann::json& config) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);

    if (!sherpa_recognizer_ && !sherpa_online_recognizer_) {
        RAC_LOG_ERROR("Sherpa.STT", "Cannot create stream: recognizer not initialized");
        return "";
    }

    const bool has_config = config.is_object();
    StreamState state;
    state.sample_rate = has_config ? config.value("sample_rate", 16000) : 16000;
    if (state.sample_rate <= 0) {
        state.sample_rate = 16000;
    }
    const bool detect_language = has_config && config.value("detect_language", false);
    // An explicit, non-empty "language" key is a caller OVERRIDE. Its absence
    // (what rac_stt_sherpa_create_stream_with_options sends when the public API
    // leaves the language unset) means "use whatever the recognizer loaded",
    // and must never be rejected — that is the Canary/`transcribe(pcm)` path.
    std::string explicit_language;
    if (has_config && config.contains("language") && config["language"].is_string()) {
        explicit_language = config["language"].get<std::string>();
    }

    // Only a prompt-aware online transducer can re-pin the language per stream.
    // Everywhere else the recognizer's build-time language decides, and
    // create_stream() cannot rebuild it the way transcribe() does: every live
    // offline stream was created from the current `sherpa_recognizer_` and
    // decode() pairs the two, so swapping the recognizer underneath them is
    // undefined behavior. Honoring per-stream languages therefore needs
    // per-stream recognizer ownership (a recognizer whose lifetime is tied to
    // the stream), which is deliberately left to a follow-up. Until then,
    // refuse the override instead of decoding in the wrong language.
    if (!per_stream_language_configurable() &&
        !sherpa_fixed_language_request_is_honored(language_, explicit_language)) {
        RAC_LOG_ERROR("Sherpa.STT",
                      "Stream language=\"%s\" cannot be honored: this recognizer decodes with "
                      "its load-time language \"%s\". Reload the model with the requested "
                      "language, or use transcribe() which can rebuild the recognizer.",
                      explicit_language.c_str(), language_.c_str());
        return "";
    }

    if (recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer) {
        state.language = resolve_request_language(
            detect_language, explicit_language.empty() ? language_ : explicit_language, "auto");
        state.online = SherpaOnnxCreateOnlineStream(sherpa_online_recognizer_);
        if (!state.online) {
            RAC_LOG_ERROR("Sherpa.STT", "Failed to create online stream");
            return "";
        }
#if defined(SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION) && \
    SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION
        SherpaOnnxOnlineStreamSetOption(state.online, "language", state.language.c_str());
#endif
        if (uses_language_prompt_) {
            accept_online_silence(state.online, state.sample_rate,
                                  kPromptedOnlineLeftPaddingSeconds);
        }
    } else {
        // Offline streams inherit the recognizer's language; record what will
        // actually be decoded rather than what was asked for. `detect_language`
        // is intentionally NOT an error here — it is the default for an unset
        // public language and simply resolves to the loaded language.
        state.language = language_;
        if (detect_language && model_type_ == STTModelType::WHISPER && !language_.empty()) {
            RAC_LOG_WARNING("Sherpa.STT",
                            "Auto-detect is not available on an offline stream; decoding with "
                            "the loaded language \"%s\"",
                            language_.c_str());
        }
        state.offline = SherpaOnnxCreateOfflineStream(sherpa_recognizer_);
        if (!state.offline) {
            RAC_LOG_ERROR("Sherpa.STT", "Failed to create offline stream");
            return "";
        }
    }

    std::string stream_id = "stt_stream_" + std::to_string(++stream_counter_);
    sherpa_streams_.emplace(stream_id, std::move(state));

    RAC_LOG_DEBUG("Sherpa.STT", "Created stream: %s", stream_id.c_str());
    return stream_id;
#else
    return "";
#endif
}

bool SherpaSTT::feed_audio(const std::string& stream_id, const std::vector<float>& samples,
                           int sample_rate) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sherpa_streams_.find(stream_id);
    if (it == sherpa_streams_.end()) {
        RAC_LOG_ERROR("Sherpa.STT", "Stream not found: %s", stream_id.c_str());
        return false;
    }

    const int effective_rate = sample_rate > 0 ? sample_rate : it->second.sample_rate;
    if (it->second.online) {
        SherpaOnnxOnlineStreamAcceptWaveform(it->second.online, effective_rate, samples.data(),
                                             static_cast<int32_t>(samples.size()));
    } else if (it->second.offline) {
        SherpaOnnxAcceptWaveformOffline(it->second.offline, effective_rate, samples.data(),
                                        static_cast<int32_t>(samples.size()));
    } else {
        return false;
    }

    return true;
#else
    return false;
#endif
}

bool SherpaSTT::feed_audio_and_decode(const std::string& stream_id,
                                      const std::vector<float>& samples,
                                      std::vector<SherpaStreamUpdate>* updates) {
#if SHERPA_ONNX_AVAILABLE
    if (!updates) {
        return false;
    }
    updates->clear();
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sherpa_streams_.find(stream_id);
    if (it == sherpa_streams_.end() || !it->second.online || !sherpa_online_recognizer_) {
        return false;
    }

    const bool finishing = samples.empty();
    if (finishing) {
        // Commons defines a zero-sample persistent feed as the normal-stop
        // flush signal. Prompt-aware models need Sherpa's canonical tail
        // padding before finalization so the last token remains decodable.
        if (uses_language_prompt_) {
            accept_online_silence(it->second.online, it->second.sample_rate,
                                  kPromptedOnlineTailPaddingSeconds);
        }
        SherpaOnnxOnlineStreamInputFinished(it->second.online);
    } else {
        SherpaOnnxOnlineStreamAcceptWaveform(it->second.online, it->second.sample_rate,
                                             samples.data(), static_cast<int32_t>(samples.size()));
    }
    while (SherpaOnnxIsOnlineStreamReady(sherpa_online_recognizer_, it->second.online)) {
        SherpaOnnxDecodeOnlineStream(sherpa_online_recognizer_, it->second.online);
    }

    std::string text;
    const SherpaOnnxOnlineRecognizerResult* recognizer_result =
        SherpaOnnxGetOnlineStreamResult(sherpa_online_recognizer_, it->second.online);
    if (recognizer_result && recognizer_result->text) {
        text = recognizer_result->text;
    }
    if (recognizer_result) {
        SherpaOnnxDestroyOnlineRecognizerResult(recognizer_result);
    }

    if (finishing) {
        if (!text.empty()) {
            updates->push_back({.text = std::move(text), .is_final = true});
        }
        it->second.last_text.clear();
        return true;
    }

    const bool endpoint =
        SherpaOnnxOnlineStreamIsEndpoint(sherpa_online_recognizer_, it->second.online) != 0;
    if (endpoint) {
        if (!text.empty()) {
            updates->push_back({.text = text, .is_final = true});
        }
        SherpaOnnxOnlineStreamReset(sherpa_online_recognizer_, it->second.online);
#if defined(SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION) && \
    SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION
        SherpaOnnxOnlineStreamSetOption(it->second.online, "language", it->second.language.c_str());
#endif
        if (uses_language_prompt_) {
            accept_online_silence(it->second.online, it->second.sample_rate,
                                  kPromptedOnlineLeftPaddingSeconds);
        }
        it->second.last_text.clear();
    } else if (!text.empty() && text != it->second.last_text) {
        it->second.last_text = text;
        updates->push_back({.text = std::move(text), .is_final = false});
    }
    return true;
#else
    (void)stream_id;
    (void)samples;
    (void)updates;
    return false;
#endif
}

bool SherpaSTT::is_stream_ready(const std::string& stream_id) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sherpa_streams_.find(stream_id);
    if (it == sherpa_streams_.end()) {
        return false;
    }
    if (it->second.online && sherpa_online_recognizer_) {
        return SherpaOnnxIsOnlineStreamReady(sherpa_online_recognizer_, it->second.online) != 0;
    }
    return it->second.offline != nullptr;
#else
    return false;
#endif
}

STTResult SherpaSTT::decode(const std::string& stream_id) {
    STTResult result;

#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sherpa_streams_.find(stream_id);
    if (it == sherpa_streams_.end()) {
        RAC_LOG_ERROR("Sherpa.STT", "Stream not found for decode: %s", stream_id.c_str());
        return result;
    }

    if (it->second.online && sherpa_online_recognizer_) {
        while (SherpaOnnxIsOnlineStreamReady(sherpa_online_recognizer_, it->second.online)) {
            SherpaOnnxDecodeOnlineStream(sherpa_online_recognizer_, it->second.online);
        }
        const SherpaOnnxOnlineRecognizerResult* recognizer_result =
            SherpaOnnxGetOnlineStreamResult(sherpa_online_recognizer_, it->second.online);
        if (recognizer_result && recognizer_result->text) {
            result.text = recognizer_result->text;
        }
        if (recognizer_result) {
            SherpaOnnxDestroyOnlineRecognizerResult(recognizer_result);
        }
        if (it->second.language != "auto") {
            result.detected_language = it->second.language;
        }
        it->second.last_text = result.text;
        return result;
    }

    if (!it->second.offline || !sherpa_recognizer_) {
        RAC_LOG_ERROR("Sherpa.STT", "Recognizer not available");
        return result;
    }

    SherpaOnnxDecodeOfflineStream(sherpa_recognizer_, it->second.offline);

    const SherpaOnnxOfflineRecognizerResult* recognizer_result =
        SherpaOnnxGetOfflineStreamResult(it->second.offline);

    if (recognizer_result && recognizer_result->text) {
        result.text = recognizer_result->text;
        RAC_LOG_INFO("Sherpa.STT", "Decode result: \"%s\"", result.text.c_str());

        if (recognizer_result->lang) {
            result.detected_language = recognizer_result->lang;
        }

        SherpaOnnxDestroyOfflineRecognizerResult(recognizer_result);
    }

    // Recognizers that do not report a language decoded with the one the stream
    // is bound to (see StreamState::language) — report that instead of nothing,
    // matching transcribe()'s fallback.
    if (result.detected_language.empty() && !it->second.language.empty()) {
        result.detected_language = it->second.language;
    }
#endif

    return result;
}

bool SherpaSTT::is_endpoint(const std::string& stream_id) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sherpa_streams_.find(stream_id);
    return it != sherpa_streams_.end() && it->second.online && sherpa_online_recognizer_ &&
           SherpaOnnxOnlineStreamIsEndpoint(sherpa_online_recognizer_, it->second.online) != 0;
#else
    return false;
#endif
}

void SherpaSTT::input_finished(const std::string& stream_id) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sherpa_streams_.find(stream_id);
    if (it != sherpa_streams_.end() && it->second.online) {
        if (uses_language_prompt_) {
            accept_online_silence(it->second.online, it->second.sample_rate,
                                  kPromptedOnlineTailPaddingSeconds);
        }
        SherpaOnnxOnlineStreamInputFinished(it->second.online);
    }
#else
    (void)stream_id;
#endif
}

void SherpaSTT::reset_stream(const std::string& stream_id) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sherpa_streams_.find(stream_id);
    if (it == sherpa_streams_.end()) {
        return;
    }
    if (it->second.online && sherpa_online_recognizer_) {
        SherpaOnnxOnlineStreamReset(sherpa_online_recognizer_, it->second.online);
#if defined(SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION) && \
    SHERPA_HEADER_HAS_ONLINE_STREAM_SET_OPTION
        SherpaOnnxOnlineStreamSetOption(it->second.online, "language", it->second.language.c_str());
#endif
        if (uses_language_prompt_) {
            accept_online_silence(it->second.online, it->second.sample_rate,
                                  kPromptedOnlineLeftPaddingSeconds);
        }
        it->second.last_text.clear();
    } else if (it->second.offline) {
        SherpaOnnxDestroyOfflineStream(it->second.offline);
        it->second.offline =
            sherpa_recognizer_ ? SherpaOnnxCreateOfflineStream(sherpa_recognizer_) : nullptr;
        if (!it->second.offline) {
            sherpa_streams_.erase(it);
        }
    }
#endif
}

void SherpaSTT::destroy_stream(const std::string& stream_id) {
#if SHERPA_ONNX_AVAILABLE
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = sherpa_streams_.find(stream_id);
    if (it != sherpa_streams_.end()) {
        if (it->second.offline) {
            SherpaOnnxDestroyOfflineStream(it->second.offline);
        }
        if (it->second.online) {
            SherpaOnnxDestroyOnlineStream(it->second.online);
        }
        sherpa_streams_.erase(it);
        RAC_LOG_DEBUG("Sherpa.STT", "Destroyed stream: %s", stream_id.c_str());
    }
#endif
}

std::vector<std::string> SherpaSTT::get_supported_languages() const {
    if (model_type_ == STTModelType::CANARY) {
        return {"en", "es", "de", "fr"};
    }
    if (recognizer_mode_ == SherpaRecognizerMode::OnlineTransducer) {
        if (!uses_language_prompt_) {
            return {"en"};
        }
        // Nemotron 3.5's transcription-ready and broad-coverage language
        // aliases. Sherpa derives these base aliases from the locale-keyed
        // prompt_dictionary embedded in the encoder metadata.
        return {"en", "es", "fr", "it", "pt", "nl", "de", "tr", "ru", "ar", "hi", "ja", "ko", "vi",
                "uk", "pl", "sv", "cs", "nb", "da", "bg", "fi", "hr", "sk", "zh", "hu", "ro", "et"};
    }
    return {"en", "zh", "de",  "es", "ru", "ko", "fr", "ja", "pt", "tr", "pl", "ca", "nl",
            "ar", "sv", "it",  "id", "hi", "fi", "vi", "he", "uk", "el", "ms", "cs", "ro",
            "da", "hu", "ta",  "no", "th", "ur", "hr", "bg", "lt", "la", "mi", "ml", "cy",
            "sk", "te", "fa",  "lv", "bn", "sr", "az", "sl", "kn", "et", "mk", "br", "eu",
            "is", "hy", "ne",  "mn", "bs", "kk", "sq", "sw", "gl", "mr", "pa", "si", "km",
            "sn", "yo", "so",  "af", "oc", "ka", "be", "tg", "sd", "gu", "am", "yi", "lo",
            "uz", "fo", "ht",  "ps", "tk", "nn", "mt", "sa", "lb", "my", "bo", "tl", "mg",
            "as", "tt", "haw", "ln", "ha", "ba", "jw", "su"};
}

// =============================================================================
// SherpaTTS Implementation
// =============================================================================

SherpaTTS::SherpaTTS(SherpaBackend* backend) : backend_(backend) {}

SherpaTTS::~SherpaTTS() {
    try {
        unload_model();
    } catch (...) {}
}

bool SherpaTTS::is_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return model_loaded_ && sherpa_tts_ != nullptr;
}

/**
 * Returns an espeak-ng data dir path that is guaranteed to fit inside
 * espeak-ng's fixed-size internal path buffer, creating a short symlink to the
 * real directory when the real path is too long.
 *
 * ROOT CAUSE (iOS TTS abort): espeak-ng stores its data dir in a fixed
 * `char path_home[N_PATH_HOME]` buffer (N_PATH_HOME == 255 on POSIX, see
 * espeak-ng speech.h). `espeak_ng_InitializePath()` validates a candidate via
 *     snprintf(path_home, sizeof(path_home), "%s/espeak-ng-data", path);
 *     ... snprintf(path_home, sizeof(path_home), "%s", path);
 * then stat()s it. When the candidate path is >= 255 bytes snprintf TRUNCATES
 * it, the stat() of the truncated path fails, the probe returns 0, and espeak
 * falls through to the COMPILE-TIME default "/usr/share/espeak-ng-data" and
 * aborts (exit(1)) because phontab is absent there.
 *
 * The iOS sandbox model dir
 *   .../CoreSimulator/Devices/<UUID>/data/Containers/Data/Application/<UUID>/
 *   Documents/RunAnywhere/Models/Sherpa/<model>/<model>/espeak-ng-data
 * is ~278 bytes — over the limit. Android's app data dirs are short (~60-100
 * bytes) so the same code path never truncates there, which is exactly why
 * Android TTS passes with the identical espeak/sherpa code while iOS aborts.
 *
 * FIX: if the real path (or its "+/espeak-ng-data" probe form) would not fit
 * comfortably in the buffer, create a short-named symlink under the system
 * temp dir pointing at the real espeak-ng-data directory and hand espeak the
 * short path instead. Cross-platform and self-limiting: on platforms/paths
 * that already fit (Android), this returns the original path unchanged, so it
 * cannot regress the working path. On Windows symlink creation may require
 * privileges; we simply fall back to the original path there (Windows resolves
 * espeak data via the registry/default and does not hit the sandbox-length
 * problem in practice).
 */
static std::string espeak_data_dir_within_buffer_limit(const std::string& real_data_dir) {
    // espeak's buffer is char[255]; its probe appends "/espeak-ng-data" (15)
    // to the *parent*, and at synth time appends file names like "/phontab".
    // Keep a safe ceiling well under 255 so neither probe form truncates.
    constexpr size_t kEspeakPathBuffer = 255;
    constexpr size_t kSuffixHeadroom = 32;  // "/espeak-ng-data" + "/phontab" etc.
    constexpr size_t kSafeMax = kEspeakPathBuffer - kSuffixHeadroom;

    if (real_data_dir.size() <= kSafeMax) {
        return real_data_dir;  // already short enough (e.g. Android) — no-op.
    }

#ifdef _WIN32
    // Symlinks need privileges on Windows; espeak does not hit this problem
    // there. Return the original path unchanged.
    return real_data_dir;
#else
    // Pick the shortest available writable temp base. NB: on the iOS simulator
    // TMPDIR is itself a ~230-byte CoreSimulator container path, which would
    // make the symlink path overflow the very buffer we are working around (and
    // the guard below would then give up, leaving TTS broken). Prefer "/tmp"
    // (writable on the simulator, macOS and Linux; short) and fall back to
    // TMPDIR only when /tmp is not writable (e.g. a real iOS device sandbox,
    // where enlarging espeak's path_home buffer is the documented follow-up).
    std::string temp_base;
    if (access("/tmp", W_OK) == 0) {
        temp_base = "/tmp";
    } else if (const char* t = std::getenv("TMPDIR")) {
        temp_base = t;
    }
    if (temp_base.empty()) {
        temp_base = "/tmp";
    }
    while (temp_base.size() > 1 && temp_base.back() == '/') {
        temp_base.pop_back();
    }

    // Short, stable, per-real-path link name so concurrent / repeat loads reuse
    // the same link. std::hash keeps the name tiny regardless of the real path.
    const size_t key = std::hash<std::string>{}(real_data_dir);
    char link_buf[64];
    std::snprintf(link_buf, sizeof(link_buf), "%s/rae_%zx", temp_base.c_str(), key);
    std::string link_path = link_buf;

    // If the resulting symlink path would itself be too long, give up and use
    // the original path (never make things worse than the baseline).
    if (link_path.size() > kSafeMax) {
        RAC_LOG_WARNING("Sherpa.TTS",
                        "espeak data dir is %zu bytes (>%zu) but temp-dir symlink "
                        "path would also be too long (%zu) — using original path",
                        real_data_dir.size(), kSafeMax, link_path.size());
        return real_data_dir;
    }

    // Create / refresh the symlink -> real espeak-ng-data dir. symlink() fails
    // with EEXIST if the link already exists; verify it points where we expect
    // and recreate if not.
    struct stat lst;
    bool need_create = true;
    if (lstat(link_path.c_str(), &lst) == 0) {
        if (S_ISLNK(lst.st_mode)) {
            char target[1024];
            ssize_t n = readlink(link_path.c_str(), target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = '\0';
                if (real_data_dir == target) {
                    need_create = false;  // already correct
                }
            }
            if (need_create) {
                unlink(link_path.c_str());
            }
        } else {
            // A non-symlink squatting on our name — do not clobber arbitrary
            // files; fall back to the original path.
            RAC_LOG_WARNING("Sherpa.TTS",
                            "espeak symlink path %s exists and is not a symlink — "
                            "using original data dir",
                            link_path.c_str());
            return real_data_dir;
        }
    }

    if (need_create && symlink(real_data_dir.c_str(), link_path.c_str()) != 0) {
        // Could not create the short link; fall back to the (long) real path.
        RAC_LOG_WARNING("Sherpa.TTS",
                        "Failed to create short espeak symlink %s -> %s (errno=%d) — "
                        "using original data dir",
                        link_path.c_str(), real_data_dir.c_str(), errno);
        return real_data_dir;
    }

    RAC_LOG_INFO("Sherpa.TTS",
                 "espeak data dir path (%zu bytes) exceeds espeak's buffer; using "
                 "short symlink %s -> %s",
                 real_data_dir.size(), link_path.c_str(), real_data_dir.c_str());
    return link_path;
#endif
}

/**
 * Ensures espeak-ng voice files from lang/ subdirectories are also
 * accessible directly under voices/ so that espeak_SetVoiceByName()
 * can find them via the fast direct-file-lookup path.
 *
 * espeak's LoadVoice("en-us", 1) tries voices/en-us then lang/en-us
 * but NOT lang/gmw/en-US (the actual location in Piper archives).
 * The fallback (espeak_ListVoices -> directory scan) should handle
 * this but fails at runtime on iOS. This function creates copies
 * of lang voice files directly in voices/ to bypass the issue.
 */
static void ensure_espeak_voice_files(const std::string& espeak_data_dir) {
    std::string lang_dir = espeak_data_dir + "/lang";
    std::string voices_dir = espeak_data_dir + "/voices";

    RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] lang_dir=%s, voices_dir=%s", lang_dir.c_str(),
                 voices_dir.c_str());

    struct stat st;
    if (stat(lang_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        RAC_LOG_ERROR("Sherpa.TTS",
                      "[ensure_voices] lang/ directory NOT FOUND or not a dir: %s (errno=%d)",
                      lang_dir.c_str(), errno);
        return;
    }

    if (stat(voices_dir.c_str(), &st) != 0) {
#ifdef _WIN32
        int mk = _mkdir(voices_dir.c_str());
#else
        int mk = mkdir(voices_dir.c_str(), 0755);
#endif
        RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] Created voices/ dir: result=%d errno=%d", mk,
                     errno);
    } else {
        RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] voices/ dir already exists");
    }

    DIR* lang_root = opendir(lang_dir.c_str());
    if (!lang_root) {
        RAC_LOG_ERROR("Sherpa.TTS", "[ensure_voices] Failed to open lang/ dir (errno=%d)", errno);
        return;
    }

    int copied = 0;
    int skipped = 0;
    int errors = 0;
    struct dirent* family_entry;
    while ((family_entry = readdir(lang_root)) != nullptr) {
        if (family_entry->d_name[0] == '.')
            continue;

        std::string family_path = lang_dir + "/" + family_entry->d_name;
        if (stat(family_path.c_str(), &st) != 0)
            continue;

        if (S_ISREG(st.st_mode)) {
            std::string basename = family_entry->d_name;
            std::string lowercase_name;
            for (char c : basename)
                lowercase_name += (char)tolower((unsigned char)c);

            std::string dest = voices_dir + "/" + lowercase_name;
            if (stat(dest.c_str(), &st) == 0) {
                skipped++;
                continue;
            }

            FILE* src_f = fopen(family_path.c_str(), "rb");
            FILE* dst_f = fopen(dest.c_str(), "wb");
            if (src_f && dst_f) {
                char buf[4096];
                size_t n;
                bool io_ok = true;
                while ((n = fread(buf, 1, sizeof(buf), src_f)) > 0) {
                    if (fwrite(buf, 1, n, dst_f) != n) {
                        io_ok = false;
                        break;
                    }
                }
                if (io_ok && ferror(src_f) == 0) {
                    copied++;
                    RAC_LOG_DEBUG("Sherpa.TTS", "[ensure_voices] Copied: %s -> %s",
                                  family_path.c_str(), dest.c_str());
                } else {
                    errors++;
                    RAC_LOG_ERROR("Sherpa.TTS",
                                  "[ensure_voices] I/O error copying %s -> %s (errno=%d)",
                                  family_path.c_str(), dest.c_str(), errno);
                }
            } else {
                errors++;
                RAC_LOG_ERROR("Sherpa.TTS",
                              "[ensure_voices] FAILED to copy %s -> %s (src=%p dst=%p errno=%d)",
                              family_path.c_str(), dest.c_str(), (void*)src_f, (void*)dst_f, errno);
            }
            if (src_f)
                fclose(src_f);
            if (dst_f)
                fclose(dst_f);
            continue;
        }

        if (!S_ISDIR(st.st_mode))
            continue;

        RAC_LOG_DEBUG("Sherpa.TTS", "[ensure_voices] Scanning family dir: %s",
                      family_entry->d_name);
        DIR* family_dir = opendir(family_path.c_str());
        if (!family_dir)
            continue;

        struct dirent* voice_entry;
        while ((voice_entry = readdir(family_dir)) != nullptr) {
            if (voice_entry->d_name[0] == '.')
                continue;

            std::string voice_path = family_path + "/" + voice_entry->d_name;
            if (stat(voice_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
                continue;

            std::string basename = voice_entry->d_name;
            std::string lowercase_name;
            for (char c : basename)
                lowercase_name += (char)tolower((unsigned char)c);

            std::string dest = voices_dir + "/" + lowercase_name;
            if (stat(dest.c_str(), &st) == 0) {
                skipped++;
                continue;
            }

            FILE* src_f = fopen(voice_path.c_str(), "rb");
            FILE* dst_f = fopen(dest.c_str(), "wb");
            if (src_f && dst_f) {
                char buf[4096];
                size_t n;
                bool io_ok = true;
                while ((n = fread(buf, 1, sizeof(buf), src_f)) > 0) {
                    if (fwrite(buf, 1, n, dst_f) != n) {
                        io_ok = false;
                        break;
                    }
                }
                if (io_ok && ferror(src_f) == 0) {
                    copied++;
                    RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] Copied: %s -> voices/%s",
                                 voice_entry->d_name, lowercase_name.c_str());
                } else {
                    errors++;
                    RAC_LOG_ERROR("Sherpa.TTS",
                                  "[ensure_voices] I/O error: %s -> voices/%s (errno=%d)",
                                  voice_entry->d_name, lowercase_name.c_str(), errno);
                }
            } else {
                errors++;
                RAC_LOG_ERROR("Sherpa.TTS",
                              "[ensure_voices] FAILED: %s -> voices/%s (src=%p dst=%p errno=%d)",
                              voice_entry->d_name, lowercase_name.c_str(), (void*)src_f,
                              (void*)dst_f, errno);
            }
            if (src_f)
                fclose(src_f);
            if (dst_f)
                fclose(dst_f);
        }
        closedir(family_dir);
    }
    closedir(lang_root);

    RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] Done: copied=%d skipped=%d errors=%d", copied,
                 skipped, errors);

    // Dump voices/ directory contents for verification
    DIR* vdir = opendir(voices_dir.c_str());
    if (vdir) {
        RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] === voices/ directory contents ===");
        struct dirent* ve;
        int count = 0;
        while ((ve = readdir(vdir)) != nullptr) {
            if (ve->d_name[0] == '.')
                continue;
            std::string vpath = voices_dir + "/" + ve->d_name;
            struct stat vs;
            stat(vpath.c_str(), &vs);
            RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices]   [%s] %s (%lld bytes)",
                         S_ISDIR(vs.st_mode) ? "DIR" : "FILE", ve->d_name, (long long)vs.st_size);
            count++;
        }
        closedir(vdir);
        RAC_LOG_INFO("Sherpa.TTS", "[ensure_voices] === Total: %d entries ===", count);
    }
}

bool SherpaTTS::load_model(const std::string& model_path, TTSModelType model_type,
                           const nlohmann::json& config) {
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    if (sherpa_tts_) {
        SherpaOnnxDestroyOfflineTts(sherpa_tts_);
        sherpa_tts_ = nullptr;
    }

    model_type_ = model_type;
    model_dir_ = model_path;

    // Synthesis language for this model. Sherpa-ONNX's offline-TTS C-API has no
    // per-speaker language field, so we record the engine-configured language
    // (config["language"], default "en") and report it from get_voices() instead
    // of hardcoding a literal. Mirrors how SherpaSTT::load_model reads its
    // language_ from the same config key.
    language_ = "en";
    if (config.contains("language")) {
        language_ = config["language"].get<std::string>();
    }

    RAC_LOG_INFO("Sherpa.TTS", "[BUILD_V5] Loading model from: %s", model_path.c_str());

    std::string model_onnx_path;
    std::string tokens_path;
    std::string lexicon_path;
    // sherpa-onnx data_dir: the espeak-ng-data directory path itself.
    // espeak's check_data_path tries path+"/espeak-ng-data" first, then path
    // itself. Passing the espeak-ng-data dir directly works via the fallback
    // branch.
    std::string espeak_data_dir;

    struct stat path_stat;
    if (stat(model_path.c_str(), &path_stat) != 0) {
        RAC_LOG_ERROR("Sherpa.TTS", "Model path does not exist: %s", model_path.c_str());
        return false;
    }

    // Diagnostic: list top-level directory contents
    if (S_ISDIR(path_stat.st_mode)) {
        DIR* diag_dir = opendir(model_path.c_str());
        if (diag_dir) {
            RAC_LOG_INFO("Sherpa.TTS", "=== Model directory contents: %s ===", model_path.c_str());
            struct dirent* diag_entry;
            while ((diag_entry = readdir(diag_dir)) != nullptr) {
                if (diag_entry->d_name[0] == '.')
                    continue;
                // struct dirent::d_type / DT_DIR are POSIX extensions absent on
                // MinGW; stat the entry instead (portable, matches the checks
                // above).
                struct stat entry_stat;
                const std::string entry_path = model_path + "/" + diag_entry->d_name;
                const bool is_dir =
                    stat(entry_path.c_str(), &entry_stat) == 0 && S_ISDIR(entry_stat.st_mode);
                RAC_LOG_INFO("Sherpa.TTS", "  [%s] %s", is_dir ? "DIR" : "FILE",
                             diag_entry->d_name);
            }
            closedir(diag_dir);
            RAC_LOG_INFO("Sherpa.TTS", "=== End directory listing ===");
        }
    }

    if (S_ISDIR(path_stat.st_mode)) {
        // Prefer the quantized int8 model over the full-precision one when both
        // exist.
        const std::string int8_candidate = model_path + "/model.int8.onnx";
        if (stat(int8_candidate.c_str(), &path_stat) == 0) {
            model_onnx_path = int8_candidate;
            RAC_LOG_DEBUG("Sherpa.TTS", "Using int8 model: %s", model_onnx_path.c_str());
        } else {
            model_onnx_path = model_path + "/model.onnx";
        }
        tokens_path = model_path + "/tokens.txt";
        lexicon_path = model_path + "/lexicon.txt";

        if (stat(model_onnx_path.c_str(), &path_stat) != 0) {
            DIR* dir = opendir(model_path.c_str());
            if (dir) {
                struct dirent* entry;
                while ((entry = readdir(dir)) != nullptr) {
                    std::string filename = entry->d_name;
                    if (filename.size() > 5 && filename.substr(filename.size() - 5) == ".onnx") {
                        model_onnx_path = model_path + "/" + filename;
                        RAC_LOG_DEBUG("Sherpa.TTS", "Found model file: %s",
                                      model_onnx_path.c_str());
                        break;
                    }
                }
                closedir(dir);
            }
        }

        // Look for espeak-ng-data directory
        std::string candidate = model_path + "/espeak-ng-data";
        if (stat(candidate.c_str(), &path_stat) == 0 && S_ISDIR(path_stat.st_mode)) {
            espeak_data_dir = candidate;
        } else {
            candidate = model_path + "/data/espeak-ng-data";
            if (stat(candidate.c_str(), &path_stat) == 0 && S_ISDIR(path_stat.st_mode)) {
                espeak_data_dir = candidate;
            }
        }

        if (stat(lexicon_path.c_str(), &path_stat) != 0) {
            std::string alt_lexicon = model_path + "/lexicon";
            if (stat(alt_lexicon.c_str(), &path_stat) == 0) {
                lexicon_path = alt_lexicon;
            }
        }
    } else {
        model_onnx_path = model_path;

        size_t last_slash = model_path.find_last_of('/');
        if (last_slash != std::string::npos) {
            std::string dir = model_path.substr(0, last_slash);
            tokens_path = dir + "/tokens.txt";
            lexicon_path = dir + "/lexicon.txt";
            model_dir_ = dir;

            std::string candidate = dir + "/espeak-ng-data";
            if (stat(candidate.c_str(), &path_stat) == 0 && S_ISDIR(path_stat.st_mode)) {
                espeak_data_dir = candidate;
            }
        }
    }

    RAC_LOG_INFO("Sherpa.TTS", "Model ONNX: %s", model_onnx_path.c_str());
    RAC_LOG_INFO("Sherpa.TTS", "Tokens: %s", tokens_path.c_str());
    RAC_LOG_INFO("Sherpa.TTS", "espeak_data_dir: %s", espeak_data_dir.c_str());

    if (stat(model_onnx_path.c_str(), &path_stat) != 0) {
        RAC_LOG_ERROR("Sherpa.TTS", "Model ONNX file not found: %s", model_onnx_path.c_str());
        return false;
    }

    if (stat(tokens_path.c_str(), &path_stat) != 0) {
        RAC_LOG_ERROR("Sherpa.TTS", "Tokens file not found: %s", tokens_path.c_str());
        return false;
    }

    if (!espeak_data_dir.empty()) {
        // Verify key files exist
        std::string lang_gmw_dir = espeak_data_dir + "/lang/gmw";
        std::string en_us_voice = lang_gmw_dir + "/en-US";
        RAC_LOG_INFO("Sherpa.TTS", "Checking lang/gmw/en-US: %s",
                     stat(en_us_voice.c_str(), &path_stat) == 0 ? "EXISTS" : "MISSING");

        // Ensure voice files are accessible directly from voices/
        ensure_espeak_voice_files(espeak_data_dir);

        // Verify voices/en-us now exists
        std::string voices_en_us = espeak_data_dir + "/voices/en-us";
        RAC_LOG_INFO("Sherpa.TTS", "voices/en-us after ensure: %s",
                     stat(voices_en_us.c_str(), &path_stat) == 0 ? "EXISTS" : "MISSING");
    }

    SherpaOnnxOfflineTtsConfig tts_config;
    memset(&tts_config, 0, sizeof(tts_config));

    tts_config.model.vits.model = model_onnx_path.c_str();
    tts_config.model.vits.tokens = tokens_path.c_str();

    if (stat(lexicon_path.c_str(), &path_stat) == 0 && S_ISREG(path_stat.st_mode)) {
        tts_config.model.vits.lexicon = lexicon_path.c_str();
        RAC_LOG_DEBUG("Sherpa.TTS", "Using lexicon file: %s", lexicon_path.c_str());
    }

    if (!espeak_data_dir.empty()) {
        // ROOT-CAUSE FIX (iOS TTS abort): espeak-ng stores its data dir in a
        // fixed char[255] buffer and silently TRUNCATES longer paths during its
        // internal stat() probe, then aborts to "/usr/share/espeak-ng-data".
        // The iOS sandbox path here is ~278 bytes (over the limit) whereas
        // Android's app data dirs are short and always fit — which is why
        // Android TTS works with the identical sherpa/espeak code and iOS does
        // not. Hand espeak a path that fits (short symlink when necessary).
        // On Android / short paths this is a transparent no-op.
        espeak_data_dir_ = espeak_data_dir_within_buffer_limit(espeak_data_dir);

        tts_config.model.vits.data_dir = espeak_data_dir_.c_str();
        RAC_LOG_INFO("Sherpa.TTS", "Using espeak data_dir: %s", espeak_data_dir_.c_str());

        // Belt-and-braces: also export ESPEAK_DATA_PATH = parent-of(data_dir).
        // espeak_ng_InitializePath() consults getenv("ESPEAK_DATA_PATH") as a
        // fallback (via "<ESPEAK_DATA_PATH>/espeak-ng-data") BEFORE the
        // hardcoded "/usr/share" default, so this provides a second resolution
        // route through the *shortened* path. Set before
        // SherpaOnnxCreateOfflineTts so it is honored even through sherpa's
        // one-time std::call_once espeak initialization. Inert on Android (the
        // primary data_dir probe already wins) so it cannot regress that path.
        std::string espeak_parent_dir = espeak_data_dir_;
        const std::string kEspeakLeaf = "/espeak-ng-data";
        if (espeak_parent_dir.size() > kEspeakLeaf.size() &&
            espeak_parent_dir.compare(espeak_parent_dir.size() - kEspeakLeaf.size(),
                                      kEspeakLeaf.size(), kEspeakLeaf) == 0) {
            espeak_parent_dir.erase(espeak_parent_dir.size() - kEspeakLeaf.size());
        }
        if (!espeak_parent_dir.empty()) {
#ifdef _WIN32
            // POSIX setenv() is unavailable on MSVC; _putenv_s is the portable
            // equivalent. (Windows espeak resolves via the registry, so this is
            // build-portability only.)
            _putenv_s("ESPEAK_DATA_PATH", espeak_parent_dir.c_str());
#else
            setenv("ESPEAK_DATA_PATH", espeak_parent_dir.c_str(), /*overwrite=*/1);
#endif
            RAC_LOG_INFO("Sherpa.TTS", "Exported ESPEAK_DATA_PATH=%s", espeak_parent_dir.c_str());
        }
    } else {
        espeak_data_dir_ = espeak_data_dir;
        RAC_LOG_WARNING("Sherpa.TTS",
                        "espeak-ng-data NOT FOUND in model dir — Piper TTS will fail");
    }

    tts_config.model.vits.noise_scale = 0.667f;
    tts_config.model.vits.noise_scale_w = 0.8f;
    tts_config.model.vits.length_scale = 1.0f;

    const std::string tts_provider = resolve_sherpa_provider();
    tts_config.model.provider = tts_provider.c_str();
    tts_config.model.num_threads = resolve_sherpa_num_threads();
    tts_config.model.debug = 0;

    RAC_LOG_INFO("Sherpa.TTS", "Creating SherpaOnnxOfflineTts (VITS/Piper)...");

    const SherpaOnnxOfflineTts* new_tts = nullptr;
    try {
        new_tts = SherpaOnnxCreateOfflineTts(&tts_config);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("Sherpa.TTS", "Exception during TTS creation: %s", e.what());
        return false;
    } catch (...) {
        RAC_LOG_ERROR("Sherpa.TTS", "Unknown exception during TTS creation");
        return false;
    }

    if (!new_tts) {
        RAC_LOG_ERROR("Sherpa.TTS", "Failed to create SherpaOnnxOfflineTts");
        return false;
    }

    // Workaround for sherpa-onnx std::once_flag issue: espeak_Initialize is
    // only called internally on the very first SherpaOnnxCreateOfflineTts call.
    // When switching TTS models with different data_dir, destroy and recreate
    // the instance so the config (including data_dir) is applied correctly.
    if (sherpa_tts_ && sherpa_tts_ != new_tts) {
        SherpaOnnxDestroyOfflineTts(sherpa_tts_);
        sherpa_tts_ = nullptr;
    }
    sherpa_tts_ = new_tts;

    sample_rate_ = SherpaOnnxOfflineTtsSampleRate(sherpa_tts_);
    int num_speakers = SherpaOnnxOfflineTtsNumSpeakers(sherpa_tts_);

    RAC_LOG_INFO("Sherpa.TTS", "TTS model loaded successfully");
    RAC_LOG_INFO("Sherpa.TTS", "Sample rate: %d, speakers: %d", sample_rate_, num_speakers);

    voices_.clear();
    for (int i = 0; i < num_speakers; ++i) {
        VoiceInfo voice;
        voice.id = std::to_string(i);
        voice.name = "Speaker " + std::to_string(i);
        // Per-speaker language is not exposed by the sherpa-onnx TTS C-API; use
        // the engine-configured synthesis language (see language_ above) so
        // get_languages() reflects the loaded model rather than a fixed "en".
        voice.language = language_;
        voice.sample_rate = sample_rate_;
        voices_.push_back(voice);
    }

    model_loaded_ = true;
    return true;

#else
    RAC_LOG_ERROR("Sherpa.TTS", "Sherpa-ONNX not available - TTS disabled");
    return false;
#endif
}

bool SherpaTTS::is_model_loaded() const {
    return model_loaded_;
}

bool SherpaTTS::unload_model() {
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    model_loaded_ = false;

    // Previously a warning logged when active_synthesis_count_ > 0
    // here, but serializing synthesize() under mutex_ for its entire
    // duration and unload_model() takes the same mutex on entry — so no
    // synthesize() can be in flight when we reach this point. The counter and
    // its SynthesisGuard RAII helper inside synthesize() are now dead and the
    // warning was unreachable; both are removed.
    voices_.clear();

    if (sherpa_tts_) {
        SherpaOnnxDestroyOfflineTts(sherpa_tts_);
        sherpa_tts_ = nullptr;
    }
#else
    model_loaded_ = false;
    voices_.clear();
#endif

    return true;
}

TTSModelType SherpaTTS::get_model_type() const {
    return model_type_;
}

TTSResult SherpaTTS::synthesize(const TTSRequest& request) {
    TTSResult result;

#if SHERPA_ONNX_AVAILABLE
    // Serialize synthesize() under mutex_ across the entire
    // call. Previously the lock was scoped only around the sherpa_tts_ read,
    // so overlapping synthesize() invocations could clobber each other's
    // cancel signals — call #2's `cancel_requested_.store(false, ...)` at
    // entry would erase a cancel intended for an in-flight call #1, and #1
    // would then emit audio the SDK had explicitly stopped. Holding mutex_
    // for the whole call makes per-voice synthesize serial; cancel() and the
    // post-generate drop still work because cancel() only writes the atomic
    // flag (no lock) and we read the flag after the blocking generator
    // returns. NOTE: synthesize() on a single SherpaTTS instance is no
    // longer parallelism-safe — concurrent callers queue.
    std::lock_guard<std::mutex> lock(mutex_);

    // The former SynthesisGuard RAII helper (and the matching
    // active_synthesis_count_ atomic + warning in unload_model()) used to track
    // concurrent synthesize() callers. Now that synthesize()
    // holds mutex_ across its full duration, at most one synthesize() can be
    // running at a time and unload_model() must wait for it to release the
    // mutex before tearing the model down — so the counter could only ever be
    // 0 when observed under the same mutex. Both the guard and the warning are
    // dead and have been removed.

    // Snapshot the cancel epoch BEFORE clearing
    // cancel_requested_ so a stop issued between the previous synthesize()'s
    // post-generate drop and this call's lock acquisition is still observed.
    // cancel() (lock-free) bumps cancel_epoch_ on every invocation; if the
    // post-generate check sees the epoch has advanced past entry_epoch we
    // honor the cancel even if cancel_requested_ happened to be set/cleared
    // in between by an unrelated reset.
    const uint64_t entry_epoch = cancel_epoch_.load(std::memory_order_acquire);

    // Clear any stale cancel signal from a prior
    // synthesis so cancel() observed during THIS call's blocking
    // generation is what we react to. With the mutex held across the whole
    // call, this reset cannot race a concurrent synthesize().
    cancel_requested_.store(false, std::memory_order_release);

    if (!sherpa_tts_ || !model_loaded_) {
        RAC_LOG_ERROR("Sherpa.TTS", "TTS not ready for synthesis");
        return result;
    }

    const SherpaOnnxOfflineTts* tts_ptr = sherpa_tts_;

    RAC_LOG_INFO("Sherpa.TTS", "Synthesizing: \"%s...\"", request.text.substr(0, 50).c_str());

    int speaker_id = 0;
    if (!request.voice_id.empty()) {
        try {
            speaker_id = std::stoi(request.voice_id);
        } catch (...) {}
    }

    float speed = request.speed_rate > 0 ? request.speed_rate : 1.0f;

    RAC_LOG_DEBUG("Sherpa.TTS", "Speaker ID: %d, Speed: %.2f", speaker_id, speed);

    const SherpaOnnxGeneratedAudio* audio = nullptr;
    try {
        // Prefer GenerationConfig when the vendor header exposes it. Older header
        // trees fall back to OfflineTtsGenerateWithProgressCallbackWithArg.
#if defined(SHERPA_HEADER_HAS_GENERATION_CONFIG) && SHERPA_HEADER_HAS_GENERATION_CONFIG
        SherpaOnnxGenerationConfig generation_config{};
        generation_config.sid = speaker_id;
        generation_config.speed = speed;
        audio = SherpaOnnxOfflineTtsGenerateWithConfig(
            tts_ptr, request.text.c_str(), &generation_config,
            [](const float*, int32_t, float, void* user_data) -> int32_t {
                const auto* cancelled = static_cast<const std::atomic<bool>*>(user_data);
                return cancelled->load(std::memory_order_acquire) ? 0 : 1;
            },
            &cancel_requested_);
#else
        audio = SherpaOnnxOfflineTtsGenerateWithProgressCallbackWithArg(
            tts_ptr, request.text.c_str(), speaker_id, speed,
            [](const float*, int32_t, float, void* user_data) -> int32_t {
                const auto* cancelled = static_cast<const std::atomic<bool>*>(user_data);
                return cancelled->load(std::memory_order_acquire) ? 0 : 1;
            },
            &cancel_requested_);
#endif
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("Sherpa.TTS", "Exception during TTS synthesis: %s", e.what());
        RAC_LOG_ERROR("Sherpa.TTS", "Model dir: %s, espeak data was: %s", model_dir_.c_str(),
                      espeak_data_dir_.empty() ? "<EMPTY/NOT SET>" : espeak_data_dir_.c_str());
        return result;
    } catch (...) {
        RAC_LOG_ERROR("Sherpa.TTS", "Unknown exception during TTS synthesis");
        return result;
    }

    if (!audio || audio->n <= 0) {
        RAC_LOG_ERROR("Sherpa.TTS",
                      "Synthesis returned null/empty audio. Model dir: %s, espeak data: %s",
                      model_dir_.c_str(),
                      espeak_data_dir_.empty() ? "<EMPTY/NOT SET>" : espeak_data_dir_.c_str());
        return result;
    }

    // Drop the post-stop
    // result if cancel() fired while Sherpa-ONNX generation was running
    // OR before we acquired the mutex (epoch bumped past entry_epoch). We
    // The progress callback requests an early stop, and this postcondition also
    // covers models that only invoke the callback after a large generation
    // unit. Empty audio_samples makes the wrapper return an inference failure
    // instead of delivering post-cancel audio.
    if (cancel_requested_.load(std::memory_order_acquire) ||
        cancel_epoch_.load(std::memory_order_acquire) != entry_epoch) {
        int dropped_samples = audio->n;
        SherpaOnnxDestroyOfflineTtsGeneratedAudio(audio);
        RAC_LOG_WARNING("Sherpa.TTS",
                        "Dropping %d-sample synthesis result; cancel was "
                        "requested during Sherpa-ONNX TTS generation",
                        dropped_samples);
        return result;
    }

    RAC_LOG_INFO("Sherpa.TTS", "Generated %d samples at %d Hz", audio->n, audio->sample_rate);

    result.audio_samples.assign(audio->samples, audio->samples + audio->n);
    result.sample_rate = audio->sample_rate;
    result.duration_ms =
        (static_cast<double>(audio->n) / static_cast<double>(audio->sample_rate)) * 1000.0;

    SherpaOnnxDestroyOfflineTtsGeneratedAudio(audio);

    RAC_LOG_INFO("Sherpa.TTS", "Synthesis complete. Duration: %.2fs",
                 (result.duration_ms / 1000.0));

#else
    RAC_LOG_ERROR("Sherpa.TTS", "Sherpa-ONNX not available");
#endif

    return result;
}

bool SherpaTTS::supports_streaming() const {
    return false;
}

void SherpaTTS::cancel() {
    // Bump epoch BEFORE setting the flag so that
    // synthesize()'s post-generate check, which reads epoch with acquire
    // ordering after a release on cancel_requested_, always observes the
    // epoch increment when it sees the flag. The flag preserves the original
    // wake-the-generator semantics for callers that only inspect it.
    cancel_epoch_.fetch_add(1, std::memory_order_acq_rel);
    cancel_requested_.store(true, std::memory_order_release);
}

std::vector<VoiceInfo> SherpaTTS::get_voices() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return voices_;
}

// =============================================================================
// SherpaVAD Implementation - Silero VAD via Sherpa-ONNX
// =============================================================================

SherpaVAD::SherpaVAD(SherpaBackend* backend) : backend_(backend) {}

SherpaVAD::~SherpaVAD() {
    unload_model();
}

#if SHERPA_ONNX_AVAILABLE
// VADConfig.padding_ms default mirrors the struct definition in
// sherpa_backend.h (currently 30). Used to detect non-default values that the
// caller may have set expecting them to take effect — they won't, since the
// Sherpa SilerVad ABI has no equivalent slot.
static constexpr int kSherpaVadDefaultPaddingMs = 30;

namespace {

constexpr int32_t kSherpaVadDefaultWindowSize = 512;

int32_t derive_sherpa_vad_window_size(const VADConfig& config) {
    const int derived_window = (config.window_size_ms * config.sample_rate) / 1000;
    return derived_window > 0 ? derived_window : kSherpaVadDefaultWindowSize;
}

}  // namespace

void SherpaVAD::fill_sherpa_vad_config_locked(const VADConfig& config,
                                              SherpaOnnxVadModelConfig& out) const {
    // Translate VADConfig (ms-based, schema-aligned with Swift/Kotlin/Dart) into
    // the Sherpa-ONNX SilerVadModelConfig (seconds / samples). Single source of
    // truth used by both load_model() and configure_vad() so non-threshold
    // fields are no longer silently dropped on the rebuild path.
    //
    // VADConfig.padding_ms (used by other backends to extend
    // detected speech segments) has no equivalent slot in
    // SherpaOnnxSileroVadModelConfig — Sherpa's SilerVad C ABI exposes only
    // threshold / min_silence_duration / min_speech_duration / window_size /
    // max_speech_duration. We therefore intentionally do NOT thread padding_ms
    // through to the detector; configure_vad() emits a one-time warning if a
    // non-default value is observed so callers can detect the silent drop.
    memset(&out, 0, sizeof(out));

    out.silero_vad.model = model_path_.c_str();
    out.silero_vad.threshold = config.threshold;
    // VADConfig durations are in milliseconds; SilerVAD expects seconds.
    out.silero_vad.min_silence_duration =
        static_cast<float>(config.min_silence_duration_ms) / 1000.0f;
    out.silero_vad.min_speech_duration =
        static_cast<float>(config.min_speech_duration_ms) / 1000.0f;
    // max_speech_duration is not exposed via VADConfig; keep the prior default.
    out.silero_vad.max_speech_duration = 15.0f;
    // SilerVAD's window_size is in samples. Derive it from window_size_ms at
    // the configured sample rate so a caller who passes the Silero-native
    // window (e.g. 32 ms @ 16 kHz) gets the canonical 512-sample window.
    out.silero_vad.window_size = derive_sherpa_vad_window_size(config);
    out.sample_rate = config.sample_rate > 0 ? config.sample_rate : 16000;
    out.num_threads = resolve_sherpa_num_threads();
    out.debug = 0;
    // Provider string must outlive the Sherpa create call that consumes `out`.
    // fill_* is only used with an immediate CreateVoiceActivityDetector, and
    // "cpu"/"webgpu" are stable literals from resolve — keep a process-local
    // copy for the C API's const char* lifetime.
    static thread_local std::string vad_provider;
    vad_provider = resolve_sherpa_provider();
    out.provider = vad_provider.c_str();
}
#endif

bool SherpaVAD::is_ready() const {
    return model_loaded_;
}

bool SherpaVAD::is_speech_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_is_speech_;
}

bool SherpaVAD::load_model(const std::string& model_path, VADModelType model_type,
                           const nlohmann::json& config) {
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    // Destroy previous instance if any
    if (sherpa_vad_) {
        SherpaOnnxDestroyVoiceActivityDetector(sherpa_vad_);
        sherpa_vad_ = nullptr;
    }
    destroy_override_detector_locked();

    // Resolve model_path: if it's a directory, find the .onnx file inside
    model_path_ = model_path;
    struct stat path_stat;
    if (stat(model_path.c_str(), &path_stat) == 0 && S_ISDIR(path_stat.st_mode)) {
        // Collect every `.onnx` filename and sort lexicographically so the
        // choice is deterministic across runs (readdir() order is
        // filesystem-dependent and not stable).
        std::vector<std::string> candidates;
        DIR* dir = opendir(model_path.c_str());
        if (dir) {
            struct dirent* entry;
            while ((entry = readdir(dir)) != nullptr) {
                std::string filename = entry->d_name;
                if (filename.size() > 5 && filename.substr(filename.size() - 5) == ".onnx") {
                    candidates.push_back(std::move(filename));
                }
            }
            closedir(dir);
        }
        if (!candidates.empty()) {
            std::sort(candidates.begin(), candidates.end());
            model_path_ = model_path + "/" + candidates.front();
            RAC_LOG_DEBUG("Sherpa.VAD", "Found VAD model file: %s (%zu candidate%s)",
                          model_path_.c_str(), candidates.size(),
                          candidates.size() == 1 ? "" : "s");
        } else {
            RAC_LOG_ERROR("Sherpa.VAD", "No .onnx file found in directory: %s", model_path.c_str());
            return false;
        }
    }

    // Hydrate `config_` from the JSON config first so the helper sees every
    // VADConfig field. Defaults match the struct definition in
    // sherpa_backend.h (VADConfig).
    if (config.contains("energy_threshold")) {
        config_.threshold = config["energy_threshold"].get<float>();
    }
    if (config.contains("min_speech_duration_ms")) {
        config_.min_speech_duration_ms = config["min_speech_duration_ms"].get<int>();
    }
    if (config.contains("min_silence_duration_ms")) {
        config_.min_silence_duration_ms = config["min_silence_duration_ms"].get<int>();
    }
    if (config.contains("window_size_ms")) {
        config_.window_size_ms = config["window_size_ms"].get<int>();
    }
    if (config.contains("sample_rate")) {
        config_.sample_rate = config["sample_rate"].get<int>();
    }

    SherpaOnnxVadModelConfig vad_config;
    fill_sherpa_vad_config_locked(config_, vad_config);

    try {
        sherpa_vad_ = SherpaOnnxCreateVoiceActivityDetector(&vad_config, 30.0f);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("Sherpa.VAD", "SherpaOnnxCreateVoiceActivityDetector threw: %s", e.what());
        return false;
    } catch (...) {
        RAC_LOG_ERROR("Sherpa.VAD", "SherpaOnnxCreateVoiceActivityDetector threw");
        return false;
    }
    if (!sherpa_vad_) {
        RAC_LOG_ERROR("Sherpa.VAD", "Failed to create Silero VAD detector from: %s",
                      model_path.c_str());
        return false;
    }

    RAC_LOG_INFO("Sherpa.VAD", "Silero VAD loaded: %s (threshold=%.2f)", model_path.c_str(),
                 vad_config.silero_vad.threshold);
    model_loaded_ = true;
    return true;
#else
    model_loaded_ = true;
    return true;
#endif
}

bool SherpaVAD::is_model_loaded() const {
    return model_loaded_;
}

bool SherpaVAD::unload_model() {
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    if (sherpa_vad_) {
        SherpaOnnxDestroyVoiceActivityDetector(sherpa_vad_);
        sherpa_vad_ = nullptr;
    }
    destroy_override_detector_locked();
#endif

    pending_samples_.clear();
    last_is_speech_ = false;
    model_loaded_ = false;
    return true;
}

bool SherpaVAD::configure_vad(const VADConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);

    const VADConfig old_config = config_;
    config_ = config;

#if SHERPA_ONNX_AVAILABLE
    // Sherpa SilerVad has no padding equivalent. Warn (once per
    // change) when the caller passes a non-default padding_ms so the silent drop
    // is observable in logs. Intentionally NOT failing the call: this matches
    // the other VAD backends' best-effort posture and keeps configure_vad a
    // total function. padding_ms is also deliberately excluded from
    // detector_changed below since a rebuild can't apply a value Sherpa won't
    // accept.
    if (config_.padding_ms != kSherpaVadDefaultPaddingMs &&
        config_.padding_ms != old_config.padding_ms) {
        RAC_LOG_WARNING("Sherpa.VAD",
                        "configure_vad: VADConfig.padding_ms=%d has no equivalent in "
                        "Sherpa-ONNX SilerVad and will be ignored (default=%d)",
                        config_.padding_ms, kSherpaVadDefaultPaddingMs);
    }

    // Sherpa-ONNX's SilerVAD captures every parameter at detector construction
    // and exposes no setters, so a configure_vad() that only mutates `config_`
    // round-trips through the service layer as a successful no-op while the
    // model-based VAD decision still uses the original parameters. Rebuild the
    // live detector whenever any field that
    // affects detection actually changes so the new values affect subsequent
    // process() calls. Previously only `threshold` was
    // considered, and the rebuild path hardcoded every other field — now the
    // full VADConfig snapshot is threaded through fill_sherpa_vad_config_locked.
    // padding_ms is omitted by design; see helper comment.
    const bool detector_changed =
        old_config.threshold != config_.threshold ||
        old_config.min_speech_duration_ms != config_.min_speech_duration_ms ||
        old_config.min_silence_duration_ms != config_.min_silence_duration_ms ||
        old_config.window_size_ms != config_.window_size_ms ||
        old_config.sample_rate != config_.sample_rate;

    if (sherpa_vad_ != nullptr && !model_path_.empty() && detector_changed) {
        SherpaOnnxVadModelConfig vad_config;
        fill_sherpa_vad_config_locked(config_, vad_config);

        const SherpaOnnxVoiceActivityDetector* new_vad = nullptr;
        try {
            new_vad = SherpaOnnxCreateVoiceActivityDetector(&vad_config, 30.0f);
        } catch (const std::exception& e) {
            RAC_LOG_ERROR("Sherpa.VAD",
                          "configure_vad: failed to recreate VAD detector with "
                          "threshold=%.2f: %s",
                          config_.threshold, e.what());
            config_ = old_config;
            return false;
        } catch (...) {
            RAC_LOG_ERROR("Sherpa.VAD",
                          "configure_vad: failed to recreate VAD detector with "
                          "threshold=%.2f",
                          config_.threshold);
            config_ = old_config;
            return false;
        }
        if (!new_vad) {
            RAC_LOG_ERROR("Sherpa.VAD",
                          "configure_vad: SherpaOnnxCreateVoiceActivityDetector "
                          "returned null for threshold=%.2f",
                          config_.threshold);
            config_ = old_config;
            return false;
        }

        SherpaOnnxDestroyVoiceActivityDetector(sherpa_vad_);
        sherpa_vad_ = new_vad;
        // The override detector was built from the previous config snapshot.
        destroy_override_detector_locked();
        pending_samples_.clear();
        last_is_speech_ = false;
        RAC_LOG_INFO("Sherpa.VAD",
                     "VAD detector recreated: threshold=%.2f (was %.2f), "
                     "min_speech_ms=%d (was %d), min_silence_ms=%d (was %d), "
                     "window_ms=%d (was %d), sample_rate=%d (was %d)",
                     config_.threshold, old_config.threshold, config_.min_speech_duration_ms,
                     old_config.min_speech_duration_ms, config_.min_silence_duration_ms,
                     old_config.min_silence_duration_ms, config_.window_size_ms,
                     old_config.window_size_ms, config_.sample_rate, old_config.sample_rate);
    }
#endif

    return true;
}

#if SHERPA_ONNX_AVAILABLE
void SherpaVAD::destroy_override_detector_locked() {
    if (override_vad_) {
        SherpaOnnxDestroyVoiceActivityDetector(override_vad_);
        override_vad_ = nullptr;
    }
    override_threshold_ = -1.0f;
}

const SherpaOnnxVoiceActivityDetector*
SherpaVAD::create_detector_locked(const VADConfig& config) const {
    SherpaOnnxVadModelConfig vad_config;
    fill_sherpa_vad_config_locked(config, vad_config);
    try {
        return SherpaOnnxCreateVoiceActivityDetector(&vad_config, 30.0f);
    } catch (const std::exception& e) {
        RAC_LOG_ERROR("Sherpa.VAD",
                      "failed to create VAD detector with threshold=%.2f: %s",
                      config.threshold, e.what());
    } catch (...) {
        RAC_LOG_ERROR("Sherpa.VAD", "failed to create VAD detector with threshold=%.2f",
                      config.threshold);
    }
    return nullptr;
}

void SherpaVAD::feed_detectors_locked(const SherpaOnnxVoiceActivityDetector* primary,
                                      const SherpaOnnxVoiceActivityDetector* secondary,
                                      const std::vector<float>& audio_samples,
                                      bool use_secondary_result, VADResult* out_result) {
    if (!primary || audio_samples.empty())
        return;

    const int32_t window_size = derive_sherpa_vad_window_size(config_);

    // Append incoming audio to the pending buffer.
    // Audio capture may deliver chunks smaller than Silero's configured window.
    pending_samples_.insert(pending_samples_.end(), audio_samples.begin(), audio_samples.end());

    // Feed complete configured windows to every active detector.
    // Use offset tracking instead of repeated front-erase (O(n) per erase).
    size_t consumed = 0;
    while (consumed + window_size <= pending_samples_.size()) {
        const float* window = pending_samples_.data() + consumed;
        SherpaOnnxVoiceActivityDetectorAcceptWaveform(primary, window, window_size);
        if (secondary) {
            SherpaOnnxVoiceActivityDetectorAcceptWaveform(secondary, window, window_size);
        }
        consumed += window_size;
    }
    if (consumed > 0) {
        pending_samples_.erase(pending_samples_.begin(),
                               pending_samples_.begin() + static_cast<ptrdiff_t>(consumed));
    }

    // Every live detector sees the same windows so their streaming state stays
    // aligned; the caller picks which decision this request reports.
    const auto* deciding = (use_secondary_result && secondary) ? secondary : primary;
    out_result->is_speech = SherpaOnnxVoiceActivityDetectorDetected(deciding) != 0;
    out_result->probability = out_result->is_speech ? 1.0f : 0.0f;
    // Cache for is_speech_active() so lifecycle/state queries reflect the
    // detector's actual frame state, not is_ready() (model-loaded flag).
    last_is_speech_ = out_result->is_speech;

    // Drain any completed speech segments (keeps internal queue from growing)
    const SherpaOnnxVoiceActivityDetector* detectors[] = {primary, secondary};
    for (const auto* detector : detectors) {
        if (!detector)
            continue;
        while (SherpaOnnxVoiceActivityDetectorEmpty(detector) == 0) {
            const SherpaOnnxSpeechSegment* seg =
                SherpaOnnxVoiceActivityDetectorFront(detector);
            if (seg) {
                SherpaOnnxDestroySpeechSegment(seg);
            }
            SherpaOnnxVoiceActivityDetectorPop(detector);
        }
    }
}
#endif

VADResult SherpaVAD::process(const std::vector<float>& audio_samples, int sample_rate) {
    (void)sample_rate;
    std::lock_guard<std::mutex> lock(mutex_);
    VADResult result;

#if SHERPA_ONNX_AVAILABLE
    if (!sherpa_vad_ || audio_samples.empty()) {
        return result;
    }
    feed_detectors_locked(sherpa_vad_, override_vad_, audio_samples, false, &result);
#endif

    return result;
}

bool SherpaVAD::process_with_threshold(const std::vector<float>& audio_samples, int sample_rate,
                                       float threshold, VADResult* out_result) {
    (void)sample_rate;
    if (!out_result)
        return false;
    *out_result = {};
    std::lock_guard<std::mutex> lock(mutex_);

#if SHERPA_ONNX_AVAILABLE
    if (!sherpa_vad_ || audio_samples.empty()) {
        return true;
    }
    if (threshold == config_.threshold) {
        feed_detectors_locked(sherpa_vad_, override_vad_, audio_samples, false, out_result);
        return true;
    }
    if (!override_vad_ || override_threshold_ != threshold) {
        VADConfig override_config = config_;
        override_config.threshold = threshold;
        const auto* created = create_detector_locked(override_config);
        if (!created) {
            return false;
        }
        destroy_override_detector_locked();
        override_vad_ = created;
        override_threshold_ = threshold;
    }
    // Keep the persistent detector fed so its streaming state stays current;
    // the temporary detector produces this request's decision.
    feed_detectors_locked(sherpa_vad_, override_vad_, audio_samples, true, out_result);
    return true;
#else
    (void)audio_samples;
    (void)threshold;
    return true;
#endif
}

void SherpaVAD::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
#if SHERPA_ONNX_AVAILABLE
    if (sherpa_vad_) {
        SherpaOnnxVoiceActivityDetectorReset(sherpa_vad_);
    }
    if (override_vad_) {
        SherpaOnnxVoiceActivityDetectorReset(override_vad_);
    }
#endif
    pending_samples_.clear();
    last_is_speech_ = false;
}

VADConfig SherpaVAD::get_vad_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

}  // namespace runanywhere

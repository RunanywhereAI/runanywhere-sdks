/**
 * @file test_llm.cpp
 * @brief Integration tests for LLM via direct LlamaCPP backend API.
 *
 * Tests model loading, text generation (sync + streaming), cancellation,
 * model info, and unload/reload lifecycle using rac_llm_llamacpp_* APIs.
 */

#include "test_common.h"
#include "test_config.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

#include "rac/backends/rac_llm_llamacpp.h"
#include "rac/core/rac_core.h"
#include "rac/core/rac_platform_adapter.h"

// =============================================================================
// Minimal test platform adapter
// =============================================================================

static void test_log_callback(rac_log_level_t /*level*/, const char* /*category*/,
                              const char* /*message*/, void* /*ctx*/) {
    // silent during tests
}

static int64_t test_now_ms(void* /*ctx*/) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// No-op mandatory-slot stubs. rac_init fail-fasts on any NULL mandatory slot.
static rac_bool_t test_file_exists(const char* /*path*/, void* /*ctx*/) {
    return RAC_FALSE;
}
static rac_result_t test_file_read(const char* /*path*/, void** /*out_data*/, size_t* /*out_size*/,
                                   void* /*ctx*/) {
    return RAC_ERROR_FILE_NOT_FOUND;
}
static rac_result_t test_file_write(const char* /*path*/, const void* /*data*/, size_t /*size*/,
                                    void* /*ctx*/) {
    return RAC_SUCCESS;
}
static rac_result_t test_file_delete(const char* /*path*/, void* /*ctx*/) {
    return RAC_SUCCESS;
}
static rac_result_t test_secure_get(const char* /*key*/, char** /*out_value*/, void* /*ctx*/) {
    return RAC_ERROR_FILE_NOT_FOUND;
}
static rac_result_t test_secure_set(const char* /*key*/, const char* /*value*/, void* /*ctx*/) {
    return RAC_SUCCESS;
}
static rac_result_t test_secure_delete(const char* /*key*/, void* /*ctx*/) {
    return RAC_SUCCESS;
}

static rac_platform_adapter_t make_test_adapter() {
    rac_platform_adapter_t adapter = {};
    adapter.abi_version = RAC_PLATFORM_ADAPTER_ABI_VERSION;
    adapter.struct_size = static_cast<uint32_t>(sizeof(rac_platform_adapter_t));
    adapter.file_exists = test_file_exists;
    adapter.file_read = test_file_read;
    adapter.file_write = test_file_write;
    adapter.file_delete = test_file_delete;
    adapter.secure_get = test_secure_get;
    adapter.secure_set = test_secure_set;
    adapter.secure_delete = test_secure_delete;
    adapter.log = test_log_callback;
    adapter.now_ms = test_now_ms;
    return adapter;
}

static const rac_platform_adapter_t test_adapter = make_test_adapter();

static rac_config_t make_test_config() {
    rac_config_t config = {};
    config.platform_adapter = &test_adapter;
    config.log_level = RAC_LOG_WARNING;
    config.log_tag = "TEST_LLM";
    config.reserved = nullptr;
    return config;
}

// =============================================================================
// Setup / Teardown
// =============================================================================

static bool setup() {
    rac_config_t config = make_test_config();
    if (rac_init(&config) != RAC_SUCCESS)
        return false;
    rac_backend_llamacpp_register();
    return true;
}

static void teardown() {
    rac_shutdown();
}

// =============================================================================
// Test: create and destroy with valid model path
// =============================================================================

static TestResult test_create_destroy() {
    TestResult result;
    result.test_name = "create_destroy";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");
    ASSERT_TRUE(handle != nullptr, "handle should not be NULL");

    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: create with invalid path returns error
// =============================================================================

static TestResult test_create_invalid_path() {
    if (!setup()) {
        TestResult r;
        r.test_name = "create_invalid_path";
        r.passed = false;
        r.details = "setup() failed";
        return r;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create("/nonexistent.gguf", nullptr, &handle);
    ASSERT_TRUE(rc != RAC_SUCCESS, "create with invalid path should return an error");

    // Handle may or may not be NULL depending on implementation; destroy if non-NULL
    if (handle) {
        rac_llm_llamacpp_destroy(handle);
    }

    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: is_model_loaded returns RAC_TRUE after create
// =============================================================================

static TestResult test_is_model_loaded() {
    TestResult result;
    result.test_name = "is_model_loaded";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    rac_bool_t loaded = rac_llm_llamacpp_is_model_loaded(handle);
    ASSERT_EQ(loaded, RAC_TRUE, "model should be loaded after create");

    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: simple synchronous generation
// =============================================================================

static TestResult test_generate_simple() {
    TestResult result;
    result.test_name = "generate_simple";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    rac_llm_options_t opts = RAC_LLM_OPTIONS_DEFAULT;
    rac_llm_result_t gen_result = {};
    {
        ScopedTimer timer("llm_generate");
        // Exercise canonical generation defaults without overriding the budget.
        rc = rac_llm_llamacpp_generate(
            handle, "/no_think\nWhat is 2+2? Reply with only the answer.", &opts, &gen_result);
    }
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_generate should succeed");
    ASSERT_TRUE(gen_result.text != nullptr, "result text should not be NULL");
    ASSERT_TRUE(std::strlen(gen_result.text) > 0, "result text should not be empty");
    ASSERT_TRUE(gen_result.completion_tokens > 0, "completion_tokens should be > 0");
    bool answers_four = false;
    for (const char* p = gen_result.text; (p = std::strchr(p, '4')) != nullptr; ++p) {
        const bool left_digit =
            p > gen_result.text && std::isdigit(static_cast<unsigned char>(p[-1]));
        const bool right_digit = std::isdigit(static_cast<unsigned char>(p[1]));
        if (!left_digit && !right_digit) {
            answers_four = true;
            break;
        }
    }
    ASSERT_TRUE(answers_four, "default generation should answer the arithmetic question");
    if (RAC_LLM_OPTIONS_DEFAULT.max_tokens > 0) {
        ASSERT_TRUE(gen_result.completion_tokens <= RAC_LLM_OPTIONS_DEFAULT.max_tokens,
                    "default generation should respect its token budget");
    }

    std::cout << "  Generated: " << gen_result.text << "\n";
    std::cout << "  Tokens: prompt=" << gen_result.prompt_tokens
              << " completion=" << gen_result.completion_tokens
              << " tps=" << gen_result.tokens_per_second << "\n";

    rac_llm_result_free(&gen_result);
    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: streaming generation
// =============================================================================

struct StreamCallbackData {
    int token_count = 0;
    bool got_final = false;
};

static rac_bool_t stream_callback(const char* token, rac_bool_t is_final,
                                  int32_t /*tokens_in_delta*/, void* user_data) {
    auto* data = static_cast<StreamCallbackData*>(user_data);
    if (token && std::strlen(token) > 0) {
        data->token_count++;
    }
    if (is_final == RAC_TRUE) {
        data->got_final = true;
    }
    return RAC_TRUE;  // continue
}

static TestResult test_generate_stream() {
    TestResult result;
    result.test_name = "generate_stream";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    rac_llm_options_t opts = RAC_LLM_OPTIONS_DEFAULT;
    opts.max_tokens = 50;

    StreamCallbackData cb_data;
    {
        ScopedTimer timer("llm_generate_stream");
        rc = rac_llm_llamacpp_generate_stream(handle, "What is 2+2? Answer briefly.", &opts,
                                              stream_callback, &cb_data);
    }
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_generate_stream should succeed");
    ASSERT_TRUE(cb_data.token_count > 0, "should have received at least one token");
    ASSERT_TRUE(cb_data.got_final, "should have received the final token callback");

    std::cout << "  Streamed " << cb_data.token_count << " tokens\n";

    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: cancel generation via callback returning RAC_FALSE
// =============================================================================

struct CancelCallbackData {
    int token_count = 0;
};

static rac_bool_t cancel_callback(const char* /*token*/, rac_bool_t /*is_final*/,
                                  int32_t /*tokens_in_delta*/, void* user_data) {
    auto* data = static_cast<CancelCallbackData*>(user_data);
    data->token_count++;
    // Stop after 3 tokens
    if (data->token_count >= 3) {
        return RAC_FALSE;  // request cancellation
    }
    return RAC_TRUE;
}

static TestResult test_cancel_generation() {
    TestResult result;
    result.test_name = "cancel_generation";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    rac_llm_options_t opts = RAC_LLM_OPTIONS_DEFAULT;
    opts.max_tokens = 200;

    CancelCallbackData cb_data;
    rc = rac_llm_llamacpp_generate_stream(handle, "Write a long story about space exploration.",
                                          &opts, cancel_callback, &cb_data);
    // The return code may be RAC_SUCCESS or RAC_ERROR_CANCELLED depending on implementation
    ASSERT_TRUE(cb_data.token_count >= 1, "callback should have been called at least once");

    std::cout << "  Cancelled after " << cb_data.token_count << " tokens\n";

    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: get model info as JSON
// =============================================================================

static TestResult test_get_model_info() {
    TestResult result;
    result.test_name = "get_model_info";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    char* json = nullptr;
    rc = rac_llm_llamacpp_get_model_info(handle, &json);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_get_model_info should succeed");
    ASSERT_TRUE(json != nullptr, "model info JSON should not be NULL");
    ASSERT_TRUE(std::strlen(json) > 0, "model info JSON should not be empty");

    std::cout << "  Model info: " << json << "\n";

    rac_free(json);
    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: unload and reload model
// =============================================================================

static TestResult test_unload_reload() {
    TestResult result;
    result.test_name = "unload_reload";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    // Verify initially loaded
    ASSERT_EQ(rac_llm_llamacpp_is_model_loaded(handle), RAC_TRUE,
              "model should be loaded after create");

    // Direct unload is intentionally a no-op for the legacy llama.cpp handle:
    // teardown is owned by destroy, while the commons component lifecycle handles
    // model cleanup at the service layer.
    rc = rac_llm_llamacpp_unload_model(handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "legacy unload is a successful no-op");
    ASSERT_EQ(rac_llm_llamacpp_is_model_loaded(handle), RAC_TRUE,
              "legacy unload keeps the model loaded until destroy");

    // Reload is not supported via a dedicated load_model API here — LlamaCpp
    // loads the model during create(). To reload, callers destroy and re-create.
    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: multi-turn memory — history reaches the model
//
// rac_llm_options_t.history is alternating user/assistant turns; the engine
// renders {system_prompt, history, prompt} via the chat template
// (rac_llm_llamacpp.cpp). A fact planted in an earlier user turn must be
// recalled when asked in the current prompt — proving history is threaded and
// not silently dropped. This is the C-ABI regression guard for the Apple
// "no memory" chat bug (which was really the Swift MLX runtime ignoring these
// same fields; llama.cpp reads them here).
// =============================================================================

static std::string to_lower(const std::string& in) {
    std::string out = in;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

static TestResult test_generate_with_history() {
    TestResult result;
    result.test_name = "generate_with_history";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    // Alternating user/assistant. history[0] plants the fact.
    const char* history[] = {
        "My name is Oliver. Please remember it.",
        "Of course, I will remember that your name is Oliver.",
    };
    rac_llm_options_t opts = RAC_LLM_OPTIONS_DEFAULT;
    opts.max_tokens = 48;
    opts.temperature = 0.0f;  // greedy → deterministic recall
    opts.history = history;
    opts.n_history = 2;

    rac_llm_result_t gen_result = {};
    {
        ScopedTimer timer("llm_generate_with_history");
        // This calls the raw llama.cpp backend, which (unlike the rac_llm service
        // layer) does not inject the no-think directive for disable_thinking. The
        // default test model (Qwen3) is a reasoning model, so without it the whole
        // 48-token budget is spent inside a <think> block and the name never
        // appears. Prepend Qwen's "/no_think" control token so it answers directly;
        // this test verifies history threading, not reasoning.
        rc = rac_llm_llamacpp_generate(
            handle, "/no_think\nWhat is my name? Reply with only my name.", &opts, &gen_result);
    }
    ASSERT_EQ(rc, RAC_SUCCESS, "generate with history should succeed");
    ASSERT_TRUE(gen_result.text != nullptr, "result text should not be NULL");

    const std::string answer = gen_result.text ? gen_result.text : "";
    std::cout << "  With-history answer: " << answer << "\n";
    ASSERT_TRUE(to_lower(answer).find("oliver") != std::string::npos,
                "model must recall the name planted in history");

    rac_llm_result_free(&gen_result);
    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Test: context overflow — long conversation must not fail
//
// A small context (512) plus a history far larger than it would, pre-fix,
// tokenize past n_ctx and make llama.cpp's decode fail ("inference failed").
// The sliding-window fit in llamacpp_backend.cpp drops the oldest history
// turns until the prompt fits, so generation still succeeds. This is the
// regression guard for the "long conversation beyond context length" bug.
// =============================================================================

static TestResult test_generate_history_overflow() {
    TestResult result;
    result.test_name = "generate_history_overflow";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }

    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    // Small context so a modest history is guaranteed to overflow it.
    rac_llm_llamacpp_config_t config = RAC_LLM_LLAMACPP_CONFIG_DEFAULT;
    config.context_size = 512;

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), &config, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create (ctx=512) should succeed");

    // ~40 turns of filler → well over 512 tokens of history. Owned storage
    // (the options array is const char* const*, pointing into these strings).
    std::vector<std::string> turns;
    for (int i = 0; i < 40; ++i) {
        turns.push_back("This is filler conversation turn number " + std::to_string(i) +
                        " intended purely to consume context window space so the total prompt "
                        "exceeds the model's configured context length of five hundred tokens.");
    }
    std::vector<const char*> history;
    history.reserve(turns.size());
    for (const auto& turn : turns) {
        history.push_back(turn.c_str());
    }

    rac_llm_options_t opts = RAC_LLM_OPTIONS_DEFAULT;
    opts.max_tokens = 32;
    opts.temperature = 0.0f;
    opts.history = history.data();
    opts.n_history = static_cast<int32_t>(history.size());

    rac_llm_result_t gen_result = {};
    {
        ScopedTimer timer("llm_generate_history_overflow");
        rc = rac_llm_llamacpp_generate(handle, "Please say hello.", &opts, &gen_result);
    }
    // The key assertion: the sliding-window fit keeps this from failing.
    ASSERT_EQ(rc, RAC_SUCCESS, "overflowing history must be trimmed, not fail generation");
    ASSERT_TRUE(gen_result.text != nullptr, "result text should not be NULL");
    ASSERT_TRUE(gen_result.completion_tokens > 0, "should still generate after trimming");

    std::cout << "  Overflow-trimmed answer: " << (gen_result.text ? gen_result.text : "") << "\n";

    rac_llm_result_free(&gen_result);
    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

struct CacheStreamData {
    bool cancel_on_data = false;
    bool cancellation_requested = false;
};

static rac_bool_t cache_stream_callback(const char* token, rac_bool_t /*is_final*/,
                                        int32_t /*tokens_in_delta*/, void* user_data) {
    auto* data = static_cast<CacheStreamData*>(user_data);
    if (data->cancel_on_data && token != nullptr && token[0] != '\0') {
        data->cancellation_requested = true;
        return RAC_FALSE;
    }
    return RAC_TRUE;
}

static rac_result_t generate_for_cache(rac_handle_t handle, const std::string& prompt,
                                       rac_llm_options_t* options, bool cancel_on_data,
                                       rac_llm_token_counts_t* counts,
                                       bool* cancellation_requested = nullptr) {
    CacheStreamData callback_data;
    callback_data.cancel_on_data = cancel_on_data;
    const rac_result_t generation_result = rac_llm_llamacpp_generate_stream(
        handle, prompt.c_str(), options, cache_stream_callback, &callback_data);
    if (cancellation_requested != nullptr) {
        *cancellation_requested = callback_data.cancellation_requested;
    }
    const rac_result_t counts_result = rac_llm_llamacpp_get_stream_token_counts(handle, counts);
    return counts_result == RAC_SUCCESS ? generation_result : counts_result;
}

// =============================================================================
// Test: prompt-prefix KV reuse and invalidation
// =============================================================================

static TestResult test_prompt_prefix_cache() {
    TestResult result;
    result.test_name = "prompt_prefix_cache";

    std::string model_path = test_config::get_llm_model_path();
    if (!test_config::require_model(model_path, result.test_name, result)) {
        return result;
    }
    if (!setup()) {
        result.passed = false;
        result.details = "setup() failed";
        return result;
    }

    rac_handle_t handle = nullptr;
    rac_result_t rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "rac_llm_llamacpp_create should succeed");

    rac_llm_options_t options = RAC_LLM_OPTIONS_DEFAULT;
    options.max_tokens = 1;
    options.temperature = 0.0f;

    const std::string base = "Repeat this exact cache test phrase and answer with one word.";
    const std::string extended = base + " The extension makes only the prompt suffix new.";
    const std::string divergent =
        "A completely different request should retain only template-level prefix tokens.";

    rac_llm_token_counts_t first = {};
    rc = generate_for_cache(handle, base, &options, false, &first);
    ASSERT_EQ(rc, RAC_SUCCESS, "initial generation should succeed");
    ASSERT_EQ(first.cached_prompt_tokens, 0, "initial generation should not reuse prompt KV");

    rac_llm_token_counts_t exact = {};
    rc = generate_for_cache(handle, base, &options, false, &exact);
    ASSERT_EQ(rc, RAC_SUCCESS, "exact-repeat generation should succeed");
    ASSERT_EQ(exact.prompt_tokens, first.prompt_tokens,
              "exact repeat should preserve full logical prompt count");
    ASSERT_EQ(exact.cached_prompt_tokens, exact.prompt_tokens,
              "exact repeat should reuse the complete prompt");

    options.top_k = 7;
    rac_llm_token_counts_t sampling_changed = {};
    rc = generate_for_cache(handle, base, &options, false, &sampling_changed);
    ASSERT_EQ(rc, RAC_SUCCESS, "sampling-change generation should succeed");
    ASSERT_EQ(sampling_changed.cached_prompt_tokens, sampling_changed.prompt_tokens,
              "sampling changes must not invalidate prompt KV");

    rac_llm_token_counts_t partial = {};
    rc = generate_for_cache(handle, extended, &options, false, &partial);
    ASSERT_EQ(rc, RAC_SUCCESS, "extended-prefix generation should succeed");
    ASSERT_TRUE(partial.cached_prompt_tokens > 0,
                "extended prompt should reuse a non-empty prefix");
    ASSERT_TRUE(partial.cached_prompt_tokens < partial.prompt_tokens,
                "extended prompt should decode only its new suffix");

    rac_llm_token_counts_t diverged = {};
    rc = generate_for_cache(handle, divergent, &options, false, &diverged);
    ASSERT_EQ(rc, RAC_SUCCESS, "divergent generation should succeed");
    ASSERT_TRUE(diverged.cached_prompt_tokens < partial.cached_prompt_tokens,
                "divergent prompt should reuse less KV than a partial extension");

    rac_llm_token_counts_t reprime = {};
    rc = generate_for_cache(handle, extended, &options, false, &reprime);
    ASSERT_EQ(rc, RAC_SUCCESS, "long-prompt reprime should succeed");

    rac_llm_token_counts_t shorter = {};
    rc = generate_for_cache(handle, base, &options, false, &shorter);
    ASSERT_EQ(rc, RAC_SUCCESS, "shorter-prefix generation should succeed");
    ASSERT_TRUE(shorter.cached_prompt_tokens > 0, "shorter prompt should retain its shared prefix");
    ASSERT_TRUE(shorter.cached_prompt_tokens < shorter.prompt_tokens,
                "shorter prompt should re-decode its final token for correct logits");

    options.max_tokens = 64;
    bool cancellation_requested = false;
    rac_llm_token_counts_t cancelled = {};
    rc = generate_for_cache(handle, base, &options, true, &cancelled, &cancellation_requested);
    ASSERT_TRUE(cancellation_requested, "stream callback should request cancellation");
    ASSERT_TRUE(rc != RAC_SUCCESS, "cancelled stream should report a generation error");

    options.max_tokens = 1;
    rac_llm_token_counts_t after_cancel = {};
    rc = generate_for_cache(handle, base, &options, false, &after_cancel);
    ASSERT_EQ(rc, RAC_SUCCESS, "generation after cancellation should succeed");
    ASSERT_EQ(after_cancel.cached_prompt_tokens, after_cancel.prompt_tokens,
              "proven cancellation cleanup should retain complete prompt KV");

    rac_llm_llamacpp_destroy(handle);
    handle = nullptr;
    rc = rac_llm_llamacpp_create(model_path.c_str(), nullptr, &handle);
    ASSERT_EQ(rc, RAC_SUCCESS, "model reload should succeed");

    rac_llm_token_counts_t after_reload = {};
    rc = generate_for_cache(handle, base, &options, false, &after_reload);
    ASSERT_EQ(rc, RAC_SUCCESS, "generation after reload should succeed");
    ASSERT_EQ(after_reload.cached_prompt_tokens, 0,
              "model reload should invalidate the prompt cache");

    rac_llm_llamacpp_destroy(handle);
    teardown();
    return TEST_PASS();
}

// =============================================================================
// Main: register tests and dispatch via CLI args
// =============================================================================

int main(int argc, char** argv) {
    TestSuite suite("llm");

    suite.add("create_destroy", test_create_destroy);
    suite.add("create_invalid_path", test_create_invalid_path);
    suite.add("is_model_loaded", test_is_model_loaded);
    suite.add("generate_simple", test_generate_simple);
    suite.add("generate_stream", test_generate_stream);
    suite.add("cancel_generation", test_cancel_generation);
    suite.add("get_model_info", test_get_model_info);
    suite.add("unload_reload", test_unload_reload);
    suite.add("generate_with_history", test_generate_with_history);
    suite.add("generate_history_overflow", test_generate_history_overflow);
    suite.add("prompt_prefix_cache", test_prompt_prefix_cache);

    return suite.run(argc, argv);
}

/**
 * @file test_download_orchestrator.cpp
 * @brief Unit tests for download orchestrator utilities.
 *
 * Tests rac_find_model_path_after_extraction(), rac_download_compute_destination(),
 * and rac_download_requires_extraction() from rac_download_orchestrator.h.
 *
 * No ML backend or platform adapter needed — these are pure utility functions.
 */

#include "test_common.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "rac/core/rac_core.h"
#include "rac/foundation/rac_sha256.h"
#include "rac/infrastructure/download/rac_download_orchestrator.h"
#include "../src/infrastructure/download/download_progress_internal.h"
#include "rac/infrastructure/http/rac_http_transport.h"
#include "rac/infrastructure/model_management/rac_model_paths.h"
#include "rac/infrastructure/model_management/rac_model_types.h"

#ifdef RAC_HAVE_PROTOBUF
#include "download_service.pb.h"
#endif

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

// =============================================================================
// Test helpers
// =============================================================================

/** Create a unique temporary directory for test artifacts. */
static std::string create_temp_dir(const std::string& suffix) {
#ifdef _WIN32
    char tmp_path[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp_path);
    char tmp_dir[MAX_PATH];
    snprintf(tmp_dir, sizeof(tmp_dir), "%srac_dl_test_%s_%d", tmp_path, suffix.c_str(), getpid());
    _mkdir(tmp_dir);
    return std::string(tmp_dir);
#else
    char tmpl[256];
    snprintf(tmpl, sizeof(tmpl), "/tmp/rac_dl_test_%s_XXXXXX", suffix.c_str());
    char* result = mkdtemp(tmpl);
    if (!result) {
        std::cerr << "Failed to create temp dir: " << tmpl << "\n";
        return "";
    }
    return {result};
#endif
}

/** Recursively remove a directory. */
static void remove_dir(const std::string& path) {
#ifdef _WIN32
    std::string cmd = "rmdir /s /q \"" + path + "\" 2>nul";
#else
    std::string cmd = "rm -rf \"" + path + "\"";
#endif
    system(cmd.c_str());
}

/** Create a directory (like mkdir -p). */
static void mkdir_p(const std::string& path) {
#ifdef _WIN32
    // Windows `mkdir` creates intermediate dirs automatically; no -p equivalent needed.
    std::string cmd = "mkdir \"" + path + "\" 2>nul";
#else
    std::string cmd = "mkdir -p \"" + path + "\"";
#endif
    system(cmd.c_str());
}

/** Write a dummy file. */
static void write_dummy_file(const std::string& path, const std::string& content = "model data") {
    std::ofstream f(path, std::ios::binary);
    f << content;
}

// =============================================================================
// Tests: rac_download_requires_extraction
// =============================================================================

static TestResult test_requires_extraction_tar_gz() {
    TestResult r;
    r.test_name = "requires_extraction_tar_gz";

    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.tar.gz") == RAC_TRUE,
                ".tar.gz should require extraction");
    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.tgz") == RAC_TRUE,
                ".tgz should require extraction");

    r.passed = true;
    return r;
}

static TestResult test_requires_extraction_tar_bz2() {
    TestResult r;
    r.test_name = "requires_extraction_tar_bz2";

    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.tar.bz2") == RAC_TRUE,
                ".tar.bz2 should require extraction");
    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.tbz2") == RAC_TRUE,
                ".tbz2 should require extraction");

    r.passed = true;
    return r;
}

static TestResult test_requires_extraction_zip() {
    TestResult r;
    r.test_name = "requires_extraction_zip";

    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.zip") == RAC_TRUE,
                ".zip should require extraction");

    r.passed = true;
    return r;
}

static TestResult test_requires_extraction_no_archive() {
    TestResult r;
    r.test_name = "requires_extraction_no_archive";

    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.gguf") == RAC_FALSE,
                ".gguf should NOT require extraction");
    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.onnx") == RAC_FALSE,
                ".onnx should NOT require extraction");
    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.bin") == RAC_FALSE,
                ".bin should NOT require extraction");
    ASSERT_TRUE(rac_download_requires_extraction(nullptr) == RAC_FALSE,
                "NULL URL should NOT require extraction");

    r.passed = true;
    return r;
}

static TestResult test_requires_extraction_url_with_query() {
    TestResult r;
    r.test_name = "requires_extraction_url_with_query";

    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.tar.gz?token=abc") ==
                    RAC_TRUE,
                ".tar.gz with query string should require extraction");
    ASSERT_TRUE(rac_download_requires_extraction("https://example.com/model.gguf?v=2") == RAC_FALSE,
                ".gguf with query string should NOT require extraction");

    r.passed = true;
    return r;
}

// =============================================================================
// Tests: rac_find_model_path_after_extraction
// =============================================================================

static TestResult test_find_model_single_gguf() {
    TestResult r;
    r.test_name = "find_model_single_gguf";

    std::string dir = create_temp_dir("gguf");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    // Create a single .gguf file at root
    write_dummy_file(dir + "/llama-7b.gguf");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_SINGLE_FILE_NESTED, RAC_FRAMEWORK_LLAMACPP,
        RAC_MODEL_FORMAT_GGUF, out_path, sizeof(out_path));

    ASSERT_TRUE(result == RAC_SUCCESS, "Should find model path");

    std::string found(out_path);
    ASSERT_TRUE(found.find("llama-7b.gguf") != std::string::npos, "Should find the .gguf file");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_nested_gguf() {
    TestResult r;
    r.test_name = "find_model_nested_gguf";

    std::string dir = create_temp_dir("nested_gguf");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    // Create a .gguf file nested one level deep (common archive pattern)
    mkdir_p(dir + "/model-folder");
    write_dummy_file(dir + "/model-folder/model.gguf");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_SINGLE_FILE_NESTED, RAC_FRAMEWORK_LLAMACPP,
        RAC_MODEL_FORMAT_GGUF, out_path, sizeof(out_path));

    ASSERT_TRUE(result == RAC_SUCCESS, "Should find nested model path");

    std::string found(out_path);
    ASSERT_TRUE(found.find("model.gguf") != std::string::npos, "Should find the nested .gguf file");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_nested_directory() {
    TestResult r;
    r.test_name = "find_model_nested_directory";

    std::string dir = create_temp_dir("nested_dir");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    // Sherpa-ONNX pattern: archive extracts to a single subdirectory
    mkdir_p(dir + "/vits-piper-en_US-libritts_r-medium");
    write_dummy_file(dir + "/vits-piper-en_US-libritts_r-medium/model.onnx");
    write_dummy_file(dir + "/vits-piper-en_US-libritts_r-medium/tokens.txt");
    write_dummy_file(dir + "/vits-piper-en_US-libritts_r-medium/lexicon.txt");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_NESTED_DIRECTORY, RAC_FRAMEWORK_ONNX,
        RAC_MODEL_FORMAT_ONNX, out_path, sizeof(out_path));

    ASSERT_TRUE(result == RAC_SUCCESS, "Should find nested directory");

    std::string found(out_path);
    ASSERT_TRUE(found.find("vits-piper-en_US-libritts_r-medium") != std::string::npos,
                "Should return the nested subdirectory path");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_directory_based_onnx() {
    TestResult r;
    r.test_name = "find_model_directory_based_onnx";

    std::string dir = create_temp_dir("onnx_dir");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    // ONNX directory-based model: multiple files at root
    write_dummy_file(dir + "/encoder.onnx");
    write_dummy_file(dir + "/decoder.onnx");
    write_dummy_file(dir + "/tokens.txt");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_DIRECTORY_BASED, RAC_FRAMEWORK_ONNX,
        RAC_MODEL_FORMAT_ONNX, out_path, sizeof(out_path));

    ASSERT_TRUE(result == RAC_SUCCESS, "Should succeed for directory-based model");

    // For ONNX directory-based, should return the directory itself
    std::string found(out_path);
    ASSERT_TRUE(found == dir, "Should return the extraction directory for directory-based ONNX");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_skips_hidden_files() {
    TestResult r;
    r.test_name = "find_model_skips_hidden_files";

    std::string dir = create_temp_dir("hidden");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    // Create macOS resource fork and hidden files (should be ignored)
    write_dummy_file(dir + "/._model.gguf");
    mkdir_p(dir + "/.DS_Store");
    mkdir_p(dir + "/__MACOSX");
    // Real model in subdirectory
    mkdir_p(dir + "/model-dir");
    write_dummy_file(dir + "/model-dir/real-model.gguf");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_SINGLE_FILE_NESTED, RAC_FRAMEWORK_LLAMACPP,
        RAC_MODEL_FORMAT_GGUF, out_path, sizeof(out_path));

    ASSERT_TRUE(result == RAC_SUCCESS, "Should find real model file");

    std::string found(out_path);
    ASSERT_TRUE(found.find("real-model.gguf") != std::string::npos,
                "Should find the real model, not hidden files");
    ASSERT_TRUE(found.find("._model") == std::string::npos,
                "Should NOT match macOS resource fork files");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_unknown_structure() {
    TestResult r;
    r.test_name = "find_model_unknown_structure";

    std::string dir = create_temp_dir("unknown");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    // Single .bin file at root
    write_dummy_file(dir + "/model.bin");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_UNKNOWN, RAC_FRAMEWORK_LLAMACPP, RAC_MODEL_FORMAT_BIN,
        out_path, sizeof(out_path));

    ASSERT_TRUE(result == RAC_SUCCESS, "Should find model with unknown structure");

    std::string found(out_path);
    ASSERT_TRUE(found.find("model.bin") != std::string::npos, "Should find the .bin model file");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_empty_dir() {
    TestResult r;
    r.test_name = "find_model_empty_dir";

    std::string dir = create_temp_dir("empty");
    ASSERT_TRUE(!dir.empty(), "Failed to create temp dir");

    char out_path[4096];
    rac_result_t result = rac_find_model_path_after_extraction(
        dir.c_str(), RAC_ARCHIVE_STRUCTURE_SINGLE_FILE_NESTED, RAC_FRAMEWORK_LLAMACPP,
        RAC_MODEL_FORMAT_GGUF, out_path, sizeof(out_path));

    // Should still succeed (returns the directory itself as fallback)
    ASSERT_TRUE(result == RAC_SUCCESS, "Should succeed even for empty dir");

    remove_dir(dir);
    r.passed = true;
    return r;
}

static TestResult test_find_model_null_args() {
    TestResult r;
    r.test_name = "find_model_null_args";

    char out_path[4096];

    ASSERT_TRUE(rac_find_model_path_after_extraction(nullptr, RAC_ARCHIVE_STRUCTURE_UNKNOWN,
                                                     RAC_FRAMEWORK_LLAMACPP, RAC_MODEL_FORMAT_GGUF,
                                                     out_path, sizeof(out_path)) ==
                    RAC_ERROR_INVALID_ARGUMENT,
                "NULL extracted_dir should return INVALID_ARGUMENT");

    ASSERT_TRUE(rac_find_model_path_after_extraction("/tmp", RAC_ARCHIVE_STRUCTURE_UNKNOWN,
                                                     RAC_FRAMEWORK_LLAMACPP, RAC_MODEL_FORMAT_GGUF,
                                                     nullptr, 0) == RAC_ERROR_INVALID_ARGUMENT,
                "NULL out_path should return INVALID_ARGUMENT");

    r.passed = true;
    return r;
}

// =============================================================================
// Tests: rac_download_compute_destination
// =============================================================================

static TestResult test_compute_destination_needs_base_dir() {
    TestResult r;
    r.test_name = "compute_destination_needs_base_dir";

    // Set up base dir for model paths
    std::string base_dir = create_temp_dir("base");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");

    rac_model_paths_set_base_dir(base_dir.c_str());

    char out_path[4096];
    rac_bool_t needs_extraction = RAC_FALSE;

    rac_result_t result = rac_download_compute_destination(
        "test-model", "https://example.com/model.gguf", RAC_FRAMEWORK_LLAMACPP,
        RAC_MODEL_FORMAT_GGUF, out_path, sizeof(out_path), &needs_extraction);

    ASSERT_TRUE(result == RAC_SUCCESS, "Should compute destination successfully");
    ASSERT_TRUE(needs_extraction == RAC_FALSE, ".gguf should not need extraction");

    std::string path(out_path);
    ASSERT_TRUE(path.find("model.gguf") != std::string::npos, "Should contain the filename");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_compute_destination_archive() {
    TestResult r;
    r.test_name = "compute_destination_archive";

    std::string base_dir = create_temp_dir("base_archive");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");

    rac_model_paths_set_base_dir(base_dir.c_str());

    char out_path[4096];
    rac_bool_t needs_extraction = RAC_FALSE;

    rac_result_t result = rac_download_compute_destination(
        "sherpa-model", "https://example.com/sherpa-model.tar.bz2", RAC_FRAMEWORK_ONNX,
        RAC_MODEL_FORMAT_ONNX, out_path, sizeof(out_path), &needs_extraction);

    ASSERT_TRUE(result == RAC_SUCCESS, "Should compute destination for archive");
    ASSERT_TRUE(needs_extraction == RAC_TRUE, ".tar.bz2 should need extraction");

    std::string path(out_path);
    ASSERT_TRUE(path.find("Downloads") != std::string::npos ||
                    path.find("download") != std::string::npos,
                "Archive should download to downloads/temp directory");
    ASSERT_TRUE(path.find(".tar.bz2") != std::string::npos, "Should preserve archive extension");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_compute_destination_null_args() {
    TestResult r;
    r.test_name = "compute_destination_null_args";

    char out_path[4096];
    rac_bool_t needs_extraction = RAC_FALSE;

    ASSERT_TRUE(rac_download_compute_destination(nullptr, "url", RAC_FRAMEWORK_LLAMACPP,
                                                 RAC_MODEL_FORMAT_GGUF, out_path, sizeof(out_path),
                                                 &needs_extraction) == RAC_ERROR_INVALID_ARGUMENT,
                "NULL model_id should return INVALID_ARGUMENT");

    r.passed = true;
    return r;
}

#ifdef RAC_HAVE_PROTOBUF
// =============================================================================
// Tests: proto-byte download workflow ABI
// =============================================================================

namespace {
namespace rav1 = ::runanywhere::v1;

std::vector<uint8_t> fake_payload(size_t n) {
    std::vector<uint8_t> bytes(n);
    for (size_t i = 0; i < n; ++i) {
        bytes[i] = static_cast<uint8_t>((i * 13) & 0xff);
    }
    return bytes;
}

struct FakeTransport {
    std::vector<uint8_t> payload = fake_payload(static_cast<size_t>(256) * 1024);
    int sleep_ms_per_chunk = 0;
    std::atomic<int> active_streams{0};
    std::atomic<int> max_active_streams{0};
    // Optional gate for "/fail" streams so a test can keep the worker from
    // delivering its terminal failure before startup progress is emitted.
    std::mutex fail_gate_mutex;
    std::condition_variable fail_gate_cv;
    bool gate_fail_streams = false;
    bool fail_gate_open = false;
    // Optional success-path gate: a matching URL delivers one chunk, signals
    // success_gate_waiting, then blocks until the test opens the gate.
    std::mutex success_gate_mutex;
    std::condition_variable success_gate_cv;
    std::string success_gate_url;
    bool success_gate_enabled = false;
    bool success_gate_open = false;
    bool success_gate_waiting = false;
    // Flaky-mode accounting for "/flaky" URLs (transient-retry coverage). Each
    // distinct URL fails its FIRST fresh-stream attempt with a mid-transfer
    // network drop (after flushing a prefix to the ".part" sidecar), then every
    // subsequent attempt — a resume — succeeds. Shared across the parallel
    // worker threads, so the bookkeeping is mutex-guarded and observable.
    std::mutex flaky_mutex;
    std::set<std::string> flaky_urls_failed_once;  // URLs that already took their fail
    int stream_attempts = 0;                       // total fresh-stream calls seen
    int resume_attempts = 0;                       // total resume calls seen
};

struct ScopedActiveFakeStream {
    explicit ScopedActiveFakeStream(FakeTransport* fake) : fake(fake) {
        const int active = fake->active_streams.fetch_add(1) + 1;
        int observed = fake->max_active_streams.load();
        while (active > observed &&
               !fake->max_active_streams.compare_exchange_weak(observed, active)) {}
    }
    ~ScopedActiveFakeStream() { fake->active_streams.fetch_sub(1); }

    FakeTransport* fake;
};

// The prefix a "/flaky" stream flushes to disk before the simulated drop. Small
// enough to leave a real resume tail; a multiple of the 8 KiB chunk size so the
// partial ends on a chunk boundary (mirrors a socket teardown between chunks).
constexpr size_t kFlakyPrefixBytes = static_cast<size_t>(64) * 1024;

rac_bool_t fake_send_chunk(rac_http_body_chunk_fn cb, void* cb_user_data,
                           const std::vector<uint8_t>& payload, size_t start, size_t chunk_size,
                           int sleep_ms) {
    uint64_t delivered = 0;
    for (size_t offset = start; offset < payload.size(); offset += chunk_size) {
        size_t n = std::min(chunk_size, payload.size() - offset);
        delivered += n;
        if (cb(payload.data() + offset, n, delivered, static_cast<uint64_t>(payload.size() - start),
               cb_user_data) == RAC_FALSE) {
            return RAC_FALSE;
        }
        if (sleep_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        }
    }
    return RAC_TRUE;
}

// Deliver only [start, start+limit) of the payload, then stop. Returns true if
// the whole limited range was delivered without the callback cancelling — used
// to flush a partial prefix before a simulated network drop.
bool fake_send_prefix(rac_http_body_chunk_fn cb, void* cb_user_data,
                      const std::vector<uint8_t>& payload, size_t start, size_t limit,
                      size_t chunk_size) {
    const size_t end = std::min(payload.size(), start + limit);
    uint64_t delivered = 0;
    for (size_t offset = start; offset < end; offset += chunk_size) {
        size_t n = std::min(chunk_size, end - offset);
        delivered += n;
        if (cb(payload.data() + offset, n, delivered, static_cast<uint64_t>(payload.size() - start),
               cb_user_data) == RAC_FALSE) {
            return false;
        }
    }
    return true;
}

rac_result_t fake_request_send(void*, const rac_http_request_t*, rac_http_response_t* out_resp) {
    if (!out_resp) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    out_resp->status = 200;
    return RAC_SUCCESS;
}

rac_result_t fake_request_stream(void* user_data, const rac_http_request_t* req,
                                 rac_http_body_chunk_fn cb, void* cb_user_data,
                                 rac_http_response_t* out_resp_meta) {
    auto* fake = static_cast<FakeTransport*>(user_data);
    if (!fake || !req || !req->url || !cb || !out_resp_meta) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    std::string url(req->url);
    if (url.find("/network") != std::string::npos) {
        return RAC_ERROR_NETWORK_ERROR;
    }
    if (url.find("/fail") != std::string::npos) {
        {
            std::unique_lock<std::mutex> lock(fake->fail_gate_mutex);
            if (fake->gate_fail_streams) {
                fake->fail_gate_cv.wait(lock, [&] { return fake->fail_gate_open; });
            }
        }
        out_resp_meta->status = 500;
        return RAC_SUCCESS;
    }
    ScopedActiveFakeStream active_stream(fake);
    {
        std::lock_guard<std::mutex> lock(fake->flaky_mutex);
        fake->stream_attempts++;
    }
    // Transient-failure simulation: the first fresh-stream attempt for each
    // distinct "/flaky" URL flushes a prefix to the ".part" sidecar and then
    // reports a network drop, so the orchestrator's bounded resume-retry loop
    // has to re-drive the transfer (via the resume path) to complete.
    if (url.find("/flaky") != std::string::npos) {
        bool should_fail = false;
        {
            std::lock_guard<std::mutex> lock(fake->flaky_mutex);
            should_fail = fake->flaky_urls_failed_once.insert(url).second;
        }
        if (should_fail) {
            out_resp_meta->status = 200;
            // Flush a real prefix, then drop the connection mid-transfer.
            (void)fake_send_prefix(cb, cb_user_data, fake->payload, 0, kFlakyPrefixBytes, 8192);
            return RAC_ERROR_NETWORK_ERROR;
        }
        // A retried "/flaky" fresh stream (no partial on disk yet) succeeds.
        out_resp_meta->status = 200;
        return fake_send_chunk(cb, cb_user_data, fake->payload, 0, 8192,
                               fake->sleep_ms_per_chunk) == RAC_TRUE
                   ? RAC_SUCCESS
                   : RAC_ERROR_CANCELLED;
    }
    out_resp_meta->status = 200;
    if (fake->success_gate_enabled &&
        url.find(fake->success_gate_url) != std::string::npos) {
        if (!fake_send_prefix(cb, cb_user_data, fake->payload, 0, 8192, 8192)) {
            return RAC_ERROR_CANCELLED;
        }
        {
            std::unique_lock<std::mutex> lock(fake->success_gate_mutex);
            fake->success_gate_waiting = true;
            fake->success_gate_cv.notify_all();
            fake->success_gate_cv.wait(lock, [&] { return fake->success_gate_open; });
        }
        return fake_send_chunk(cb, cb_user_data, fake->payload, 8192, 8192,
                               fake->sleep_ms_per_chunk) == RAC_TRUE
                   ? RAC_SUCCESS
                   : RAC_ERROR_CANCELLED;
    }
    return fake_send_chunk(cb, cb_user_data, fake->payload, 0, 8192, fake->sleep_ms_per_chunk) ==
                   RAC_TRUE
               ? RAC_SUCCESS
               : RAC_ERROR_CANCELLED;
}

rac_result_t fake_request_resume(void* user_data, const rac_http_request_t* req,
                                 uint64_t resume_from_byte, rac_http_body_chunk_fn cb,
                                 void* cb_user_data, rac_http_response_t* out_resp_meta) {
    auto* fake = static_cast<FakeTransport*>(user_data);
    if (!fake || !req || !req->url || !cb || !out_resp_meta) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    {
        std::lock_guard<std::mutex> lock(fake->flaky_mutex);
        fake->resume_attempts++;
    }
    out_resp_meta->status = 206;
    size_t start = std::min<size_t>(static_cast<size_t>(resume_from_byte), fake->payload.size());
    std::string url(req->url);
    if (fake->success_gate_enabled &&
        url.find(fake->success_gate_url) != std::string::npos) {
        {
            std::unique_lock<std::mutex> lock(fake->success_gate_mutex);
            fake->success_gate_waiting = true;
            fake->success_gate_cv.notify_all();
            fake->success_gate_cv.wait(lock, [&] { return fake->success_gate_open; });
        }
    }
    return fake_send_chunk(cb, cb_user_data, fake->payload, start, 8192,
                           fake->sleep_ms_per_chunk) == RAC_TRUE
               ? RAC_SUCCESS
               : RAC_ERROR_CANCELLED;
}

rac_http_transport_ops_t fake_ops = {
    fake_request_send, fake_request_stream, fake_request_resume, nullptr, nullptr,
};

struct ScopedFakeTransport {
    explicit ScopedFakeTransport(FakeTransport* fake) {
        rac_http_transport_register(&fake_ops, fake);
    }
    ~ScopedFakeTransport() { rac_http_transport_register(nullptr, nullptr); }
};

std::string serialize_msg(const google::protobuf::MessageLite& msg) {
    std::string bytes;
    (void)msg.SerializeToString(&bytes);
    return bytes;
}

bool parse_plan(const rac_proto_buffer_t& buffer, rav1::DownloadPlanResult* out) {
    return out != nullptr && buffer.status == RAC_SUCCESS && buffer.data != nullptr &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

bool parse_start(const rac_proto_buffer_t& buffer, rav1::DownloadStartResult* out) {
    return out != nullptr && buffer.status == RAC_SUCCESS && buffer.data != nullptr &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

bool parse_cancel(const rac_proto_buffer_t& buffer, rav1::DownloadCancelResult* out) {
    return out != nullptr && buffer.status == RAC_SUCCESS && buffer.data != nullptr &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

// parse_resume (rav1::DownloadResumeResult) deleted: DownloadResumeRequest /
// DownloadResumeResult were removed from idl/download_service.proto.
// Starting a download IS resuming it now -- rac_download_start_proto always
// continues from any valid on-disk partial automatically.

rav1::ModelInfo make_download_model(const std::string& model_id, const std::string& url,
                                    int64_t size) {
    rav1::ModelInfo model;
    model.set_id(model_id);
    model.set_download_url(url);
    model.set_download_size_bytes(size);
    model.set_framework(rav1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_format(rav1::MODEL_FORMAT_GGUF);
    return model;
}

bool make_plan(const std::string& model_id, const std::string& url, int64_t size,
               rav1::DownloadPlanResult* out_plan) {
    rav1::DownloadPlanRequest request;
    request.set_model_id(model_id);
    *request.mutable_model() = make_download_model(model_id, url, size);
    std::string bytes = serialize_msg(request);

    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    rac_result_t rc = rac_download_plan_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                              bytes.size(), &buffer);
    bool ok = (rc == RAC_SUCCESS && parse_plan(buffer, out_plan));
    rac_proto_buffer_free(&buffer);
    return ok;
}

// `resume` parameter removed: DownloadStartRequest.resume (former tag 3) was
// reserved -- starting a download IS resuming it now, there is no separate
// resume verb (rac_download_start_proto always picks up on-disk partials).
bool start_from_plan(const rav1::DownloadPlanResult& plan,
                     rav1::DownloadStartResult* out_start) {
    rav1::DownloadStartRequest request;
    request.set_model_id(plan.model_id());
    *request.mutable_plan() = plan;
    std::string bytes = serialize_msg(request);

    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    rac_result_t rc = rac_download_start_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                               bytes.size(), &buffer);
    bool ok = (rc == RAC_SUCCESS && parse_start(buffer, out_start));
    rac_proto_buffer_free(&buffer);
    return ok;
}

bool cancel_task(const std::string& task_id, bool delete_partial, rav1::DownloadCancelResult* out) {
    rav1::DownloadCancelRequest request;
    request.set_task_id(task_id);
    request.set_delete_partial_bytes(delete_partial);
    const std::string bytes = serialize_msg(request);

    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    const bool ok = rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                              bytes.size(), &buffer) == RAC_SUCCESS &&
                    parse_cancel(buffer, out);
    rac_proto_buffer_free(&buffer);
    return ok;
}

bool poll_progress(const std::string& task_id, rav1::DownloadProgress* out_progress) {
    rav1::DownloadSubscribeRequest request;
    request.set_task_id(task_id);
    std::string bytes = serialize_msg(request);

    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    rac_result_t rc = rac_download_progress_poll_proto(
        reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &buffer);
    bool ok = rc == RAC_SUCCESS && buffer.status == RAC_SUCCESS && buffer.data != nullptr &&
              out_progress->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
    rac_proto_buffer_free(&buffer);
    return ok;
}

bool wait_for_terminal(const std::string& task_id, rav1::DownloadProgress* out_progress) {
    for (int i = 0; i < 250; ++i) {
        if (poll_progress(task_id, out_progress)) {
            auto state = out_progress->state();
            if (state == rav1::DOWNLOAD_STATE_COMPLETED || state == rav1::DOWNLOAD_STATE_FAILED ||
                state == rav1::DOWNLOAD_STATE_CANCELLED) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// Like wait_for_terminal but with a caller-chosen budget. The bounded
// resume-retry loop (execute_stream_with_retry) backs off 500ms + 1s + 2s
// between its 4 attempts, so a permanently-failing transfer needs >3.5s to
// exhaust the budget and terminate — longer than the default 2.5s poll.
bool wait_for_terminal_ms(const std::string& task_id, int max_wait_ms,
                          rav1::DownloadProgress* out_progress) {
    const int iterations = std::max(1, max_wait_ms / 10);
    for (int i = 0; i < iterations; ++i) {
        if (poll_progress(task_id, out_progress)) {
            auto state = out_progress->state();
            if (state == rav1::DOWNLOAD_STATE_COMPLETED || state == rav1::DOWNLOAD_STATE_FAILED ||
                state == rav1::DOWNLOAD_STATE_CANCELLED) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool wait_for_state(const std::string& task_id, rav1::DownloadState expected,
                    rav1::DownloadProgress* out_progress) {
    for (int i = 0; i < 250; ++i) {
        if (poll_progress(task_id, out_progress) && out_progress->state() == expected) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct ProgressCapture {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<rav1::DownloadProgress> events;
};

void progress_capture_cb(const uint8_t* bytes, size_t size, void* user_data);

struct ScopedProgressCallback {
    explicit ScopedProgressCallback(ProgressCapture* capture) {
        rac_download_set_progress_proto_callback(progress_capture_cb, capture);
    }
    ~ScopedProgressCallback() { rac_download_set_progress_proto_callback(nullptr, nullptr); }
};

void progress_capture_cb(const uint8_t* bytes, size_t size, void* user_data) {
    auto* capture = static_cast<ProgressCapture*>(user_data);
    rav1::DownloadProgress progress;
    if (!capture || !bytes || !progress.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(capture->mutex);
        capture->events.push_back(progress);
    }
    capture->cv.notify_all();
}

bool wait_for_any_progress(ProgressCapture* capture) {
    std::unique_lock<std::mutex> lock(capture->mutex);
    return capture->cv.wait_for(lock, std::chrono::seconds(2),
                                [&] { return !capture->events.empty(); });
}

bool wait_for_success_gate(FakeTransport* fake) {
    std::unique_lock<std::mutex> lock(fake->success_gate_mutex);
    return fake->success_gate_cv.wait_for(lock, std::chrono::seconds(5),
                                          [&] { return fake->success_gate_waiting; });
}

void open_success_gate(FakeTransport* fake) {
    std::lock_guard<std::mutex> lock(fake->success_gate_mutex);
    fake->success_gate_open = true;
    fake->success_gate_cv.notify_all();
}

struct ActiveDownloadCleanup {
    FakeTransport* fake;
    std::string task_id;
    ~ActiveDownloadCleanup() {
        open_success_gate(fake);
        if (task_id.empty()) {
            return;
        }
        rav1::DownloadCancelRequest request;
        request.set_task_id(task_id);
        request.set_delete_partial_bytes(false);
        const std::string bytes = serialize_msg(request);
        rac_proto_buffer_t buffer;
        rac_proto_buffer_init(&buffer);
        (void)rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                        bytes.size(), &buffer);
        rac_proto_buffer_free(&buffer);
        rav1::DownloadProgress terminal;
        (void)wait_for_terminal(task_id, &terminal);
    }
};

bool wait_for_downloaded_progress(ProgressCapture* capture) {
    std::unique_lock<std::mutex> lock(capture->mutex);
    return capture->cv.wait_for(lock, std::chrono::seconds(2), [&] {
        for (const auto& event : capture->events) {
            if (event.bytes_downloaded() > 0) {
                return true;
            }
        }
        return false;
    });
}

struct ScopedRawProgressCallback {
    ScopedRawProgressCallback(rac_download_proto_progress_callback_fn callback, void* user_data) {
        rac_download_set_progress_proto_callback(callback, user_data);
    }
    ~ScopedRawProgressCallback() { rac_download_set_progress_proto_callback(nullptr, nullptr); }
};

struct ReentrantStartState {
    std::mutex mutex;
    std::condition_variable cv;
    const rav1::DownloadPlanResult* next_plan = nullptr;
    bool start_attempted = false;
    bool start_returned = false;
    bool next_accepted = false;
    std::string next_task_id;
};

void reentrant_start_cb(const uint8_t* bytes, size_t size, void* user_data) {
    auto* state = static_cast<ReentrantStartState*>(user_data);
    rav1::DownloadProgress progress;
    if (!state || !bytes || !progress.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->start_attempted) {
            return;
        }
        state->start_attempted = true;
    }

    rav1::DownloadStartResult next;
    const bool ok = state->next_plan != nullptr && start_from_plan(*state->next_plan, &next);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->start_returned = true;
        state->next_accepted = ok && next.accepted();
        state->next_task_id = next.task_id();
    }
    state->cv.notify_all();
}

struct CancelOnFailureState {
    std::atomic<bool> cancel_attempted{false};
    std::mutex mutex;
    std::condition_variable cv;
    bool cancel_returned = false;
    bool cancel_ok = false;
    bool cancel_was_running = true;
    bool saw_cancelled_event = false;
};

void cancel_on_failure_cb(const uint8_t* bytes, size_t size, void* user_data) {
    auto* state = static_cast<CancelOnFailureState*>(user_data);
    rav1::DownloadProgress progress;
    if (!state || !bytes || !progress.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }
    if (progress.state() == rav1::DOWNLOAD_STATE_CANCELLED) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->saw_cancelled_event = true;
        state->cv.notify_all();
        return;
    }
    if (progress.state() != rav1::DOWNLOAD_STATE_FAILED ||
        state->cancel_attempted.exchange(true)) {
        return;
    }

    rav1::DownloadCancelRequest request;
    request.set_task_id(progress.task_id());
    request.set_delete_partial_bytes(true);
    std::string cancel_bytes = serialize_msg(request);
    rac_proto_buffer_t cancel_buffer;
    rac_proto_buffer_init(&cancel_buffer);
    const rac_result_t rc = rac_download_cancel_proto(
        reinterpret_cast<const uint8_t*>(cancel_bytes.data()), cancel_bytes.size(),
        &cancel_buffer);
    rav1::DownloadCancelResult cancel_result;
    const bool parsed = parse_cancel(cancel_buffer, &cancel_result);
    rac_proto_buffer_free(&cancel_buffer);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->cancel_returned = true;
        state->cancel_ok = rc == RAC_SUCCESS && parsed && !cancel_result.has_error();
        state->cancel_was_running = cancel_result.was_running();
    }
    state->cv.notify_all();
}

struct CancelRunningState {
    std::atomic<bool> cancel_attempted{false};
    std::mutex mutex;
    std::condition_variable cv;
    bool cancel_returned = false;
    bool cancel_ok = false;
    bool cancel_was_running = false;
};

void cancel_running_cb(const uint8_t* bytes, size_t size, void* user_data) {
    auto* state = static_cast<CancelRunningState*>(user_data);
    rav1::DownloadProgress progress;
    if (!state || !bytes || !progress.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }
    if (progress.state() != rav1::DOWNLOAD_STATE_DOWNLOADING ||
        progress.bytes_downloaded() <= 0 || state->cancel_attempted.exchange(true)) {
        return;
    }

    rav1::DownloadCancelRequest request;
    request.set_task_id(progress.task_id());
    request.set_delete_partial_bytes(false);
    std::string cancel_bytes = serialize_msg(request);
    rac_proto_buffer_t cancel_buffer;
    rac_proto_buffer_init(&cancel_buffer);
    const rac_result_t rc = rac_download_cancel_proto(
        reinterpret_cast<const uint8_t*>(cancel_bytes.data()), cancel_bytes.size(),
        &cancel_buffer);
    rav1::DownloadCancelResult cancel_result;
    const bool parsed = parse_cancel(cancel_buffer, &cancel_result);
    rac_proto_buffer_free(&cancel_buffer);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->cancel_returned = true;
        state->cancel_ok = rc == RAC_SUCCESS && parsed && !cancel_result.has_error();
        state->cancel_was_running = cancel_result.was_running();
    }
    state->cv.notify_all();
}

struct CancelEveryEventState {
    std::mutex mutex;
    std::condition_variable cv;
    int cancel_calls = 0;
    int cancelled_events = 0;
    bool cancel_ok = true;
};

void cancel_every_event_cb(const uint8_t* bytes, size_t size, void* user_data) {
    auto* state = static_cast<CancelEveryEventState*>(user_data);
    rav1::DownloadProgress progress;
    if (!state || !bytes || !progress.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }
    if (progress.state() != rav1::DOWNLOAD_STATE_FAILED &&
        progress.state() != rav1::DOWNLOAD_STATE_CANCELLED) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (progress.state() == rav1::DOWNLOAD_STATE_CANCELLED) {
            ++state->cancelled_events;
        }
        // Cap the calls so a pre-fix feedback loop ends and fails on counts
        // instead of hanging the test.
        if (state->cancel_calls >= 3) {
            state->cv.notify_all();
            return;
        }
    }

    rav1::DownloadCancelRequest request;
    request.set_task_id(progress.task_id());
    request.set_delete_partial_bytes(false);
    std::string cancel_bytes = serialize_msg(request);
    rac_proto_buffer_t cancel_buffer;
    rac_proto_buffer_init(&cancel_buffer);
    const rac_result_t rc = rac_download_cancel_proto(
        reinterpret_cast<const uint8_t*>(cancel_bytes.data()), cancel_bytes.size(),
        &cancel_buffer);
    rav1::DownloadCancelResult cancel_result;
    const bool parsed = parse_cancel(cancel_buffer, &cancel_result);
    rac_proto_buffer_free(&cancel_buffer);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        ++state->cancel_calls;
        state->cancel_ok = state->cancel_ok && rc == RAC_SUCCESS && parsed &&
                           !cancel_result.has_error();
        state->cv.notify_all();
    }
}

struct BlockingProgressState {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> block_next{true};
    std::atomic<bool> clear_returned{false};
    bool entered = false;
    bool release = false;
    bool clear_started = false;
    bool start_ok = false;
    std::string task_id;
};

void blocking_progress_cb(const uint8_t* bytes, size_t size, void* user_data) {
    auto* state = static_cast<BlockingProgressState*>(user_data);
    rav1::DownloadProgress progress;
    if (!state || !bytes || !progress.ParseFromArray(bytes, static_cast<int>(size))) {
        return;
    }
    if (progress.state() != rav1::DOWNLOAD_STATE_DOWNLOADING &&
        progress.bytes_downloaded() <= 0) {
        return;
    }
    if (!state->block_next.exchange(false)) {
        return;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    state->entered = true;
    state->cv.notify_all();
    state->cv.wait(lock, [&] { return state->release; });
}

struct BlockingProgressCleanup {
    BlockingProgressState* state;
    std::thread* starter;
    std::thread* clearer;
    ~BlockingProgressCleanup() {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->release = true;
        }
        state->cv.notify_all();
        if (clearer != nullptr && clearer->joinable()) {
            clearer->join();
        }
        if (starter != nullptr && starter->joinable()) {
            starter->join();
        }

        bool started = false;
        std::string task_id;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            started = state->start_ok;
            task_id = state->task_id;
        }
        if (started && !task_id.empty()) {
            rav1::DownloadCancelRequest request;
            request.set_task_id(task_id);
            request.set_delete_partial_bytes(false);
            std::string cancel_bytes = serialize_msg(request);
            rac_proto_buffer_t cancel_buffer;
            rac_proto_buffer_init(&cancel_buffer);
            (void)rac_download_cancel_proto(
                reinterpret_cast<const uint8_t*>(cancel_bytes.data()), cancel_bytes.size(),
                &cancel_buffer);
            rac_proto_buffer_free(&cancel_buffer);
            rav1::DownloadProgress terminal;
            (void)wait_for_terminal_ms(task_id, 5000, &terminal);
        }
        rac_download_set_progress_proto_callback(nullptr, nullptr);
    }
};

}  // namespace

static TestResult test_proto_plan_single_file() {
    TestResult r;
    r.test_name = "proto_plan_single_file";

    std::string base_dir = create_temp_dir("proto_plan");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-plan", "http://fake/success/model.gguf", 4096, &plan),
                "Plan should serialize and parse");
    ASSERT_TRUE(plan.can_start(), "Plan should be startable");
    ASSERT_TRUE(plan.model_id() == "proto-model-plan", "Plan should preserve model_id");
    ASSERT_TRUE(plan.files_size() == 1, "Plan should contain one file");
    ASSERT_TRUE(plan.total_bytes() == 4096, "Plan should preserve expected bytes");
    ASSERT_TRUE(plan.files(0).destination_path().find("model.gguf") != std::string::npos,
                "Plan should include a concrete destination path");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_plan_multifile_uses_declared_aggregate_when_head_unknown() {
    TestResult r;
    r.test_name = "proto_plan_multifile_uses_declared_aggregate_when_head_unknown";

    // The fake HEAD transport deliberately returns no Content-Length. A
    // curated multi-file model with an exact aggregate must remain startable
    // even when legacy descriptors do not carry their per-file sizes.
    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_multifile_aggregate");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    constexpr int64_t kCanaryBundleBytes = 207170046;
    rav1::DownloadPlanRequest request;
    request.set_model_id("canary-aggregate-fallback");
    request.set_available_storage_bytes(1LL << 30);  // 1 GiB
    rav1::ModelInfo* model = request.mutable_model();
    model->set_id(request.model_id());
    model->set_framework(rav1::INFERENCE_FRAMEWORK_SHERPA);
    model->set_format(rav1::MODEL_FORMAT_ONNX);

    for (const char* filename : {"encoder.int8.onnx", "decoder.int8.onnx", "tokens.txt"}) {
        rav1::ModelFileDescriptor* file = model->mutable_multi_file()->add_files();
        file->set_url(std::string("http://fake/no-content-length/") + filename);
        file->set_filename(filename);
        file->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
    }

    std::string unknown_bytes = serialize_msg(request);
    rac_proto_buffer_t unknown_buffer;
    rac_proto_buffer_init(&unknown_buffer);
    ASSERT_TRUE(rac_download_plan_proto(reinterpret_cast<const uint8_t*>(unknown_bytes.data()),
                                        unknown_bytes.size(), &unknown_buffer) == RAC_SUCCESS,
                "Unknown-size plan call should return a result proto");
    rav1::DownloadPlanResult unknown_plan;
    ASSERT_TRUE(parse_plan(unknown_buffer, &unknown_plan), "Unknown-size plan should parse");
    rac_proto_buffer_free(&unknown_buffer);
    ASSERT_TRUE(!unknown_plan.can_start(), "Missing per-file and aggregate sizes must fail closed");
    ASSERT_TRUE(unknown_plan.total_bytes() == 0, "Unknown-size plan must not invent a total");

    model->set_download_size_bytes(kCanaryBundleBytes);
    std::string bytes = serialize_msg(request);
    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    ASSERT_TRUE(rac_download_plan_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                        bytes.size(), &buffer) == RAC_SUCCESS,
                "Plan call should return a result proto");
    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(parse_plan(buffer, &plan), "Plan should parse");
    rac_proto_buffer_free(&buffer);

    ASSERT_TRUE(plan.can_start(), "Declared aggregate should keep the multi-file plan startable");
    ASSERT_TRUE(plan.total_bytes() == kCanaryBundleBytes,
                "Plan should use the model's declared aggregate size");
    ASSERT_TRUE(plan.files_size() == 3, "Plan should preserve every file");
    for (const auto& file : plan.files()) {
        ASSERT_TRUE(file.expected_bytes() == 0,
                    "Aggregate fallback must not invent a per-file expected size");
    }
    bool aggregate_warning = false;
    for (const auto& warning : plan.warnings()) {
        aggregate_warning = aggregate_warning ||
                            warning.find("using model download_size_bytes") != std::string::npos;
    }
    ASSERT_TRUE(aggregate_warning, "Plan should disclose the aggregate-size fallback");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_plan_invalid_url() {
    TestResult r;
    r.test_name = "proto_plan_invalid_url";

    std::string base_dir = create_temp_dir("proto_invalid");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-invalid", "ftp://fake/model.gguf", 100, &plan),
                "Invalid URL plan should still return a result proto");
    ASSERT_TRUE(!plan.can_start(), "Invalid URL should not be startable");
    ASSERT_TRUE(plan.error().message().find("http") != std::string::npos,
                "Invalid URL should explain http(s) requirement");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_plan_resume_metadata() {
    TestResult r;
    r.test_name = "proto_plan_resume_metadata";

    std::string base_dir = create_temp_dir("proto_resume_meta");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    const std::string model_id = "proto-model-resume-meta";
    const std::string model_url = "http://fake/success/model.gguf";
    char destination[4096];
    rac_bool_t needs_extraction = RAC_FALSE;
    ASSERT_TRUE(rac_download_compute_destination(model_id.c_str(), model_url.c_str(),
                                                 RAC_FRAMEWORK_LLAMACPP, RAC_MODEL_FORMAT_GGUF,
                                                 destination, sizeof(destination),
                                                 &needs_extraction) == RAC_SUCCESS,
                "Destination should compute");
    std::string dest_path(destination);
    auto slash = dest_path.rfind('/');
    if (slash != std::string::npos) {
        mkdir_p(dest_path.substr(0, slash));
    }
    // Resumable bytes live in the ".part" sidecar the writer streams into until
    // its finalize rename; the final path only appears once the download is
    // complete. Seed the partial there so the planner can detect it for resume.
    write_dummy_file(dest_path + ".part", std::string(128, 'p'));

    // resume_existing / verify_checksums: both reserved on DownloadPlanRequest.
    // Starting a download IS resuming it (no opt-out), and checksums are
    // verified whenever the catalog has one (no opt-in) -- see idl comment on
    // DownloadPlanRequest.reserved 3 and .skip_checksum_verification (8).
    rav1::DownloadPlanRequest request;
    request.set_model_id(model_id);
    *request.mutable_model() = make_download_model(model_id, model_url, 1024);
    request.mutable_model()->set_checksum_sha256(std::string(64, 'a'));
    request.set_validate_existing_bytes(true);
    request.set_storage_namespace("cpp04");
    request.set_required_free_bytes_after_download(256);
    // Free space must clear the planner's free-space margin (a 128 MiB floor for
    // FS metadata / extraction temp), so use a realistic device value here — the
    // tiny synthetic 1 KiB model is otherwise dwarfed by that margin and would
    // trip the insufficient-storage gate this test isn't exercising.
    request.set_available_storage_bytes(1LL << 30);  // 1 GiB
    std::string bytes = serialize_msg(request);

    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    ASSERT_TRUE(rac_download_plan_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                        bytes.size(), &buffer) == RAC_SUCCESS,
                "Plan call should succeed");
    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(parse_plan(buffer, &plan), "Plan should parse");
    rac_proto_buffer_free(&buffer);

    ASSERT_TRUE(plan.can_start(), "Validated partial bytes should be startable");
    ASSERT_TRUE(plan.can_resume(), "Plan should be resumable");
    ASSERT_TRUE(plan.resume_from_bytes() == 128, "Resume offset should match partial bytes");
    // plan.resume_token(): reserved on DownloadPlanResult (tag 11) -- resume is
    // now implicit (starting IS resuming), so there is no logical token to check.
    ASSERT_TRUE(plan.storage_namespace() == "cpp04", "Plan should preserve namespace");
    ASSERT_TRUE(plan.required_free_bytes_after_download() == 256,
                "Plan should preserve post-download free-space requirement");
    ASSERT_TRUE(plan.files_size() == 1, "Plan should include one file");
    ASSERT_TRUE(plan.files(0).is_resume_candidate(), "File should be marked resumable");
    ASSERT_TRUE(plan.files(0).checksum_sha256() == std::string(64, 'a'),
                "Plan should carry checksum validation metadata");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// Oversized partials (existing bytes > declared expected size) are
// self-healed by the planner when validate_existing_bytes is requested: the
// stale partial is deleted and the entry replanned as a fresh download. The
// plan fails with OVERSIZE_PARTIAL_BYTES only when that deletion itself
// fails (see seed_resume_candidate in download_orchestrator.cpp).
static TestResult test_proto_plan_self_heals_oversized_existing_bytes() {
    TestResult r;
    r.test_name = "proto_plan_self_heals_oversized_existing_bytes";

    std::string base_dir = create_temp_dir("proto_bad_existing");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    const std::string model_id = "proto-model-bad-existing";
    const std::string model_url = "http://fake/success/model.gguf";
    char destination[4096];
    rac_bool_t needs_extraction = RAC_FALSE;
    ASSERT_TRUE(rac_download_compute_destination(model_id.c_str(), model_url.c_str(),
                                                 RAC_FRAMEWORK_LLAMACPP, RAC_MODEL_FORMAT_GGUF,
                                                 destination, sizeof(destination),
                                                 &needs_extraction) == RAC_SUCCESS,
                "Destination should compute");
    std::string dest_path(destination);
    auto slash = dest_path.rfind('/');
    if (slash != std::string::npos) {
        mkdir_p(dest_path.substr(0, slash));
    }
    // The oversized stale bytes live in the ".part" sidecar (the resumable-partial
    // location); the planner self-heals by deleting that sidecar and replanning fresh.
    write_dummy_file(dest_path + ".part", std::string(256, 'p'));

    // resume_existing: reserved on DownloadPlanRequest -- starting a download
    // IS resuming it now, there is no opt-out.
    rav1::DownloadPlanRequest request;
    request.set_model_id(model_id);
    *request.mutable_model() = make_download_model(model_id, model_url, 128);
    request.set_validate_existing_bytes(true);
    std::string bytes = serialize_msg(request);

    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    ASSERT_TRUE(rac_download_plan_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                        bytes.size(), &buffer) == RAC_SUCCESS,
                "Plan call should return a result proto");
    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(parse_plan(buffer, &plan), "Plan should parse");
    rac_proto_buffer_free(&buffer);

    ASSERT_TRUE(plan.can_start(), "Oversized partial should self-heal into a startable plan");
    ASSERT_TRUE(plan.files_size() == 1, "Plan should include one file");
    ASSERT_TRUE(!plan.files(0).is_resume_candidate(),
                "Healed entry must replan as a fresh download, not a resume");
    ASSERT_TRUE(plan.resume_from_bytes() == 0, "Fresh plan should not carry a resume offset");
    ASSERT_TRUE(!std::ifstream(dest_path + ".part").good(),
                "Stale oversized partial should be deleted");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// security-privacy-storage-network-001 / pass2-syn-115 regression:
// Malicious descriptor.destination_path values ("../escape.gguf",
// "/etc/passwd", "..\\windows\\system32") must be rejected by the planner
// (destination_from_model_file → safe_descriptor_path_under), causing the
// emitted DownloadFilePlan.destination_path to fall back to a safe location
// rooted under the per-model storage folder. The plan must still be
// startable (the planner logs a warning and continues so a single malicious
// descriptor doesn't poison the rest of the multi-file plan).
static TestResult test_proto_plan_rejects_path_traversal_destination() {
    TestResult r;
    r.test_name = "proto_plan_rejects_path_traversal_destination";

    std::string base_dir = create_temp_dir("proto_pathtrav");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    char model_folder[4096];
    ASSERT_TRUE(rac_model_paths_get_model_folder("ptrav-model", RAC_FRAMEWORK_LLAMACPP,
                                                 model_folder, sizeof(model_folder)) == RAC_SUCCESS,
                "model folder should compute");
    std::string folder(model_folder);

    // Try several traversal vectors via descriptor.destination_path.
    const std::vector<std::string> malicious_paths = {
        "../escape.gguf",
        "../../escape.gguf",
        "subdir/../../escape.gguf",
        "/etc/passwd",
        "..\\windows\\system32\\evil.gguf",
        ".",
        "..",
        "",
    };

    for (const auto& bad_path : malicious_paths) {
        rav1::DownloadPlanRequest request;
        request.set_model_id("ptrav-model");
        rav1::ModelInfo* model = request.mutable_model();
        model->set_id("ptrav-model");
        model->set_download_url("http://fake/success/parent.tar.gz");
        model->set_framework(rav1::INFERENCE_FRAMEWORK_LLAMA_CPP);
        model->set_format(rav1::MODEL_FORMAT_GGUF);

        // ModelInfo.expected_files (top-level) was removed -- the manifest now
        // hangs off the artifact oneof that owns it. download_url is a
        // .tar.gz, so this is an ArchiveArtifact.
        rav1::ExpectedModelFiles* expected = model->mutable_archive()->mutable_expected_files();
        rav1::ModelFileDescriptor* file = expected->add_files();
        file->set_url("http://fake/success/inner.gguf");
        file->set_filename("inner.gguf");
        file->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
        if (!bad_path.empty()) {
            file->set_destination_path(bad_path);
        } else {
            // Force destination_path presence with an empty string by going
            // through the explicit setter; proto3 optional semantics mean
            // an unset value triggers a different branch.
            file->set_destination_path("");
        }

        std::string bytes = serialize_msg(request);
        rac_proto_buffer_t buffer;
        rac_proto_buffer_init(&buffer);
        ASSERT_TRUE(rac_download_plan_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                            bytes.size(), &buffer) == RAC_SUCCESS,
                    "Plan call should succeed regardless of malicious destination_path");
        rav1::DownloadPlanResult plan;
        ASSERT_TRUE(parse_plan(buffer, &plan), "Plan should parse");
        rac_proto_buffer_free(&buffer);

        ASSERT_TRUE(plan.files_size() == 1, "Plan should still emit one file plan");
        const std::string& planned = plan.files(0).destination_path();
        ASSERT_TRUE(!planned.empty(), "Planned destination_path must not be empty");
        // CRITICAL: the planned destination must stay under the per-model
        // storage folder. We do not allow lexical escapes like "../" or
        // absolute paths outside the storage root.
        ASSERT_TRUE(planned.find("..") == std::string::npos,
                    "Planned destination must not contain '..' traversal segments");
        ASSERT_TRUE(planned.rfind(folder, 0) == 0,
                    "Planned destination must remain rooted under model_folder");
        // Sanity: the original malicious string must not survive verbatim.
        if (!bad_path.empty()) {
            ASSERT_TRUE(planned != bad_path, "Planner must not echo the malicious path verbatim");
            ASSERT_TRUE(planned.find("escape.gguf") == std::string::npos ||
                            planned.rfind(folder, 0) == 0,
                        "If escape.gguf survives, it must be inside model_folder");
        }
    }

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// Companion regression: rac_download_start_proto must skip plan entries whose
// destination_path contains traversal segments when callers bypass the
// trusted planner. is_traversal_safe_destination is the defensive gate.
static TestResult test_proto_start_skips_traversal_unsafe_plan_entry() {
    TestResult r;
    r.test_name = "proto_start_skips_traversal_unsafe_plan_entry";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_start_trav");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    // Build a plan by hand that pretends to come from the trusted planner
    // but slips in a traversal-unsafe destination_path on its single file.
    rav1::DownloadPlanResult plan;
    plan.set_can_start(true);
    plan.set_model_id("ptrav-start");
    plan.set_total_bytes(static_cast<int64_t>(fake.payload.size()));
    rav1::DownloadFilePlan* f = plan.add_files();
    f->mutable_file()->set_url("http://fake/success/model.gguf");
    f->mutable_file()->set_filename("model.gguf");
    f->set_destination_path("/tmp/../../etc/passwd");
    f->set_expected_bytes(static_cast<int64_t>(fake.payload.size()));

    // DownloadStartRequest.resume (former tag 3) is reserved -- starting a
    // download IS resuming it now, there is no separate resume flag.
    rav1::DownloadStartRequest request;
    request.set_model_id("ptrav-start");
    *request.mutable_plan() = plan;

    std::string bytes = serialize_msg(request);
    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    ASSERT_TRUE(rac_download_start_proto(reinterpret_cast<const uint8_t*>(bytes.data()),
                                         bytes.size(), &buffer) == RAC_SUCCESS,
                "Start call should succeed");
    rav1::DownloadStartResult start;
    ASSERT_TRUE(parse_start(buffer, &start), "Start result should parse");
    rac_proto_buffer_free(&buffer);

    // With every entry skipped, start must report a clean rejection rather
    // than accepting a download targeted at /etc/passwd.
    ASSERT_TRUE(!start.accepted(),
                "Start must reject a plan whose only file has a traversal-unsafe path");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_start_no_adapter() {
    TestResult r;
    r.test_name = "proto_start_no_adapter";

    rac_http_transport_register(nullptr, nullptr);
    std::string base_dir = create_temp_dir("proto_no_adapter");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-no-adapter", "http://fake/success/model.gguf", 100, &plan),
                "Plan should succeed");

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should return a result proto");
    ASSERT_TRUE(!start.accepted(), "Start should be rejected without HTTP adapter");
    ASSERT_TRUE(start.error().message().find("HTTP transport") != std::string::npos,
                "Start should explain missing adapter");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_start_progress_callback_complete() {
    TestResult r;
    r.test_name = "proto_start_progress_callback_complete";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);
    ProgressCapture capture;
    ScopedProgressCallback progress_scope(&capture);

    std::string base_dir = create_temp_dir("proto_complete");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-complete", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should serialize and parse");
    ASSERT_TRUE(start.accepted(), "Start should be accepted");
    // resume_token: reserved on both DownloadStartResult and DownloadProgress --
    // starting a download IS resuming it, so there is no separate logical
    // resume token to check anymore.
    ASSERT_TRUE(wait_for_any_progress(&capture), "Progress callback should fire");

    rav1::DownloadProgress terminal;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &terminal), "Download should finish");
    ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                "Download should complete successfully");
    ASSERT_TRUE(!terminal.local_path().empty(), "Completed progress should include local_path");
    ASSERT_TRUE(terminal.overall_progress() == 1.0f,
                "Completed progress should report overall progress");
    ASSERT_TRUE(terminal.updated_at_unix_ms() >= terminal.started_at_unix_ms(),
                "Progress timestamps should be populated");

    std::ifstream in(terminal.local_path(), std::ios::binary);
    std::vector<uint8_t> downloaded((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
    ASSERT_TRUE(downloaded == fake.payload, "Downloaded file should match streamed payload");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_start_from_progress_callback() {
    TestResult r;
    r.test_name = "proto_start_from_progress_callback";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_reentrant_start");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult first_plan;
    ASSERT_TRUE(make_plan("proto-model-reentrant-a", "http://fake/success/model-a.gguf",
                          static_cast<int64_t>(fake.payload.size()), &first_plan),
                "First plan should succeed");
    rav1::DownloadPlanResult second_plan;
    ASSERT_TRUE(make_plan("proto-model-reentrant-b", "http://fake/success/model-b.gguf",
                          static_cast<int64_t>(fake.payload.size()), &second_plan),
                "Second plan should succeed");

    ReentrantStartState state;
    state.next_plan = &second_plan;
    {
        ScopedRawProgressCallback progress_scope(reentrant_start_cb, &state);

        rav1::DownloadStartResult first_start;
        ASSERT_TRUE(start_from_plan(first_plan, &first_start),
                    "Starting a download from the progress callback must not hang");
        ASSERT_TRUE(first_start.accepted(), "First start should be accepted");

        bool start_returned = false;
        bool next_accepted = false;
        std::string next_task_id;
        {
            std::unique_lock<std::mutex> lock(state.mutex);
            start_returned = state.cv.wait_for(lock, std::chrono::seconds(5),
                                               [&] { return state.start_returned; });
            if (start_returned) {
                next_accepted = state.next_accepted;
                next_task_id = state.next_task_id;
            }
        }
        ASSERT_TRUE(start_returned, "Second start should return from inside the callback");
        ASSERT_TRUE(next_accepted, "Second start should be accepted");
        ASSERT_TRUE(!next_task_id.empty(), "Second start should return a task id");

        rav1::DownloadProgress first_terminal;
        ASSERT_TRUE(wait_for_terminal(first_start.task_id(), &first_terminal),
                    "First download should finish");
        ASSERT_TRUE(first_terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                    "First download should complete");

        rav1::DownloadProgress second_terminal;
        ASSERT_TRUE(wait_for_terminal(next_task_id, &second_terminal),
                    "Second download should finish");
        ASSERT_TRUE(second_terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                    "Second download should complete");
    }

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_cancel_failed_from_progress_callback() {
    TestResult r;
    r.test_name = "proto_cancel_failed_from_progress_callback";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_reentrant_cancel");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-cancel-cb", "http://fake/fail/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    CancelOnFailureState state;
    {
        ScopedRawProgressCallback progress_scope(cancel_on_failure_cb, &state);

        rav1::DownloadStartResult start;
        ASSERT_TRUE(start_from_plan(plan, &start), "Start should return result");
        ASSERT_TRUE(start.accepted(), "Start should be accepted");

        bool observed = false;
        bool cancel_ok = false;
        bool cancel_was_running = true;
        {
            std::unique_lock<std::mutex> lock(state.mutex);
            observed = state.cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return state.cancel_returned && state.saw_cancelled_event;
            });
            cancel_ok = state.cancel_ok;
            cancel_was_running = state.cancel_was_running;
        }
        ASSERT_TRUE(observed, "Cancelling from the failure progress callback must not hang");
        ASSERT_TRUE(cancel_ok, "Cancel should succeed for the stopped failed task");
        ASSERT_TRUE(!cancel_was_running, "Cancel should observe the task already stopped");

        rav1::DownloadProgress terminal;
        ASSERT_TRUE(wait_for_terminal(start.task_id(), &terminal), "Task should terminal");
        ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                    "Task should end in CANCELLED");
    }

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_cancel_every_event_stops_drain() {
    TestResult r;
    r.test_name = "proto_cancel_every_event_stops_drain";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_cancel_every_event");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-cancel-every-event", "http://fake/fail/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    CancelEveryEventState state;
    {
        ScopedRawProgressCallback progress_scope(cancel_every_event_cb, &state);

        fake.gate_fail_streams = true;
        rav1::DownloadStartResult start;
        const bool start_returned = start_from_plan(plan, &start);
        {
            std::lock_guard<std::mutex> lock(fake.fail_gate_mutex);
            fake.fail_gate_open = true;
        }
        fake.fail_gate_cv.notify_all();
        ASSERT_TRUE(start_returned, "Start should return result");
        ASSERT_TRUE(start.accepted(), "Start should be accepted");

        bool observed = false;
        {
            std::unique_lock<std::mutex> lock(state.mutex);
            observed = state.cv.wait_for(lock, std::chrono::seconds(5), [&] {
                return state.cancelled_events >= 1 && state.cancel_calls >= 2;
            });
        }
        ASSERT_TRUE(observed,
                    "Cancelling FAILED and CANCELLED progress must reach the CANCELLED event");

        // Clearing waits for the sink lock, so once it returns the queued
        // drain has finished or reached the callback's call cap.
        rac_download_set_progress_proto_callback(nullptr, nullptr);

        int cancel_calls = 0;
        int cancelled_events = 0;
        bool cancel_ok = false;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            cancel_calls = state.cancel_calls;
            cancelled_events = state.cancelled_events;
            cancel_ok = state.cancel_ok;
        }
        ASSERT_TRUE(cancel_ok, "Cancelling an already-cancelled task should still succeed");
        ASSERT_TRUE(cancelled_events == 1,
                    "Repeated cancellation must not queue another CANCELLED event");
        ASSERT_TRUE(cancel_calls == 2,
                    "Callback should cancel once for FAILED and once for CANCELLED");

        rav1::DownloadProgress terminal;
        ASSERT_TRUE(wait_for_terminal(start.task_id(), &terminal), "Task should terminal");
        ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                    "Task should end in CANCELLED");
    }

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_repeated_cancel_refreshes_stored_progress() {
    TestResult r;
    r.test_name = "proto_repeated_cancel_refreshes_stored_progress";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 100;
    ScopedFakeTransport scoped(&fake);
    ProgressCapture capture;
    ScopedProgressCallback progress_scope(&capture);

    std::string base_dir = create_temp_dir("proto_repeated_cancel_progress");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-repeated-cancel", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should succeed");
    ASSERT_TRUE(start.accepted(), "Start should be accepted");
    ASSERT_TRUE(wait_for_downloaded_progress(&capture),
                "Downloaded progress should arrive before cancel");

    rav1::DownloadCancelRequest first_cancel;
    first_cancel.set_task_id(start.task_id());
    first_cancel.set_delete_partial_bytes(false);
    std::string first_bytes = serialize_msg(first_cancel);
    rac_proto_buffer_t first_buffer;
    rac_proto_buffer_init(&first_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(first_bytes.data()),
                                          first_bytes.size(), &first_buffer) == RAC_SUCCESS,
                "First cancel should succeed");
    rav1::DownloadCancelResult first_result;
    ASSERT_TRUE(parse_cancel(first_buffer, &first_result), "First cancel result should parse");
    ASSERT_TRUE(first_result.partial_bytes_preserved(),
                "First cancel should preserve partial bytes");
    rac_proto_buffer_free(&first_buffer);

    rav1::DownloadProgress cancelled;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &cancelled), "Cancelled task should terminal");
    ASSERT_TRUE(cancelled.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Task should be cancelled");
    ASSERT_TRUE(cancelled.bytes_downloaded() > 0,
                "Cancelled progress should preserve partial byte count");

    rav1::DownloadCancelRequest second_cancel;
    second_cancel.set_task_id(start.task_id());
    second_cancel.set_delete_partial_bytes(true);
    std::string second_bytes = serialize_msg(second_cancel);
    rac_proto_buffer_t second_buffer;
    rac_proto_buffer_init(&second_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(second_bytes.data()),
                                          second_bytes.size(), &second_buffer) == RAC_SUCCESS,
                "Second cancel should succeed");
    rav1::DownloadCancelResult second_result;
    ASSERT_TRUE(parse_cancel(second_buffer, &second_result), "Second cancel result should parse");
    ASSERT_TRUE(second_result.has_error() == false, "Repeated cancel should report success");
    ASSERT_TRUE(second_result.partial_bytes_deleted() > 0,
                "Repeated cancel should delete preserved partial bytes");
    ASSERT_TRUE(!second_result.partial_bytes_preserved(),
                "Repeated cancel should report no preserved bytes");
    rac_proto_buffer_free(&second_buffer);

    rav1::DownloadProgress refreshed;
    ASSERT_TRUE(poll_progress(start.task_id(), &refreshed), "Stored progress should be readable");
    ASSERT_TRUE(refreshed.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Repeated cancel should keep CANCELLED state");
    ASSERT_TRUE(refreshed.bytes_downloaded() == 0,
                "Stored progress should report zero retained bytes after deletion");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_repeated_cancel_keeps_progress_when_delete_fails() {
    TestResult r;
    r.test_name = "proto_repeated_cancel_keeps_progress_when_delete_fails";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 50;
    ScopedFakeTransport scoped(&fake);
    ProgressCapture capture;
    ScopedProgressCallback progress_scope(&capture);

    std::string base_dir = create_temp_dir("proto_repeated_cancel_delete_fail");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-delete-fail", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");
    const std::string part_path = plan.files(0).destination_path() + ".part";

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should succeed");
    ASSERT_TRUE(start.accepted(), "Start should be accepted");
    ASSERT_TRUE(wait_for_downloaded_progress(&capture),
                "Downloaded progress should arrive before cancel");

    rav1::DownloadCancelRequest first_cancel;
    first_cancel.set_task_id(start.task_id());
    first_cancel.set_delete_partial_bytes(false);
    std::string first_bytes = serialize_msg(first_cancel);
    rac_proto_buffer_t first_buffer;
    rac_proto_buffer_init(&first_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(first_bytes.data()),
                                          first_bytes.size(), &first_buffer) == RAC_SUCCESS,
                "First cancel should succeed");
    rac_proto_buffer_free(&first_buffer);

    rav1::DownloadProgress cancelled;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &cancelled), "Cancelled task should terminal");
    ASSERT_TRUE(cancelled.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Task should be cancelled");
    const int64_t preserved_bytes = cancelled.bytes_downloaded();
    ASSERT_TRUE(preserved_bytes > 0, "Cancelled progress should preserve partial byte count");

    rav1::DownloadCancelRequest second_cancel;
    second_cancel.set_task_id(start.task_id());
    second_cancel.set_delete_partial_bytes(true);
    std::string second_bytes = serialize_msg(second_cancel);
    rac_proto_buffer_t second_buffer;
    rac_proto_buffer_init(&second_buffer);
    rac::download::set_partial_delete_failure_for_test(true);
    const rac_result_t second_rc = rac_download_cancel_proto(
        reinterpret_cast<const uint8_t*>(second_bytes.data()), second_bytes.size(),
        &second_buffer);
    rac::download::set_partial_delete_failure_for_test(false);
    ASSERT_TRUE(second_rc == RAC_SUCCESS, "Second cancel should succeed");
    rav1::DownloadCancelResult second_result;
    ASSERT_TRUE(parse_cancel(second_buffer, &second_result), "Second cancel result should parse");
    ASSERT_TRUE(second_result.has_error() == false, "Repeated cancel should report success");
    ASSERT_TRUE(second_result.partial_bytes_deleted() == 0,
                "Failed removal should report zero deleted bytes");
    rac_proto_buffer_free(&second_buffer);
    ASSERT_TRUE(std::ifstream(part_path).good(), "Failed removal should keep the partial file");

    rav1::DownloadProgress refreshed;
    ASSERT_TRUE(poll_progress(start.task_id(), &refreshed), "Stored progress should be readable");
    ASSERT_TRUE(refreshed.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Repeated cancel should keep CANCELLED state");
    ASSERT_TRUE(refreshed.bytes_downloaded() == preserved_bytes,
                "Failed removal should retain the accounted partial bytes");

    rav1::DownloadCancelRequest third_cancel;
    third_cancel.set_task_id(start.task_id());
    third_cancel.set_delete_partial_bytes(true);
    std::string third_bytes = serialize_msg(third_cancel);
    rac_proto_buffer_t third_buffer;
    rac_proto_buffer_init(&third_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(third_bytes.data()),
                                          third_bytes.size(), &third_buffer) == RAC_SUCCESS,
                "Third cancel should succeed");
    rav1::DownloadCancelResult third_result;
    ASSERT_TRUE(parse_cancel(third_buffer, &third_result), "Third cancel result should parse");
    ASSERT_TRUE(third_result.has_error() == false, "Third cancel should report success");
    ASSERT_TRUE(third_result.partial_bytes_deleted() > 0,
                "Third cancel should delete the retained partial");
    rac_proto_buffer_free(&third_buffer);
    ASSERT_TRUE(poll_progress(start.task_id(), &refreshed), "Stored progress should be readable");
    ASSERT_TRUE(refreshed.bytes_downloaded() == 0,
                "Stored progress should report zero retained bytes after deletion");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_repeated_cancel_preserves_multifile_progress() {
    TestResult r;
    r.test_name = "proto_repeated_cancel_preserves_multifile_progress";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 50;
    fake.success_gate_url = "part1.bin";
    fake.success_gate_enabled = true;
    ScopedFakeTransport scoped(&fake);

    struct ScopedWorkerCleanup {
        explicit ScopedWorkerCleanup(FakeTransport* transport) : fake(transport) {}
        FakeTransport* fake = nullptr;
        std::string task_id;
        bool armed = true;
        ~ScopedWorkerCleanup() {
            if (!armed) {
                return;
            }
            if (fake) {
                std::lock_guard<std::mutex> lock(fake->success_gate_mutex);
                fake->success_gate_open = true;
                fake->success_gate_cv.notify_all();
            }
            if (task_id.empty()) {
                return;
            }
            rav1::DownloadCancelRequest cancel;
            cancel.set_task_id(task_id);
            cancel.set_delete_partial_bytes(true);
            const std::string cancel_bytes = serialize_msg(cancel);
            rac_proto_buffer_t buffer;
            rac_proto_buffer_init(&buffer);
            (void)rac_download_cancel_proto(
                reinterpret_cast<const uint8_t*>(cancel_bytes.data()), cancel_bytes.size(),
                &buffer);
            rac_proto_buffer_free(&buffer);
            rav1::DownloadProgress terminal;
            (void)wait_for_terminal(task_id, &terminal);
        }
    } worker_cleanup(&fake);

    std::string base_dir = create_temp_dir("proto_repeated_cancel_multifile");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    char models_dir[4096];
    ASSERT_TRUE(rac_model_paths_get_models_directory(models_dir, sizeof(models_dir)) ==
                    RAC_SUCCESS,
                "Models directory should resolve");
    const std::string model_dir =
        std::string(models_dir) + "/proto-multifile-repeat-cancel";
    const int64_t file_bytes = static_cast<int64_t>(fake.payload.size());

    rav1::DownloadPlanResult plan;
    plan.set_can_start(true);
    plan.set_model_id("proto-multifile-repeat-cancel");
    plan.set_total_bytes(file_bytes * 2);
    auto add_plan_file = [&](const char* name, const char* storage_key, bool extraction) {
        rav1::DownloadFilePlan* file = plan.add_files();
        file->mutable_file()->set_url(std::string("http://fake/success/") + name);
        file->mutable_file()->set_filename(name);
        file->set_storage_key(storage_key);
        file->set_destination_path(model_dir + "/" + name);
        file->set_expected_bytes(file_bytes);
        file->set_requires_extraction(extraction);
    };
    add_plan_file("part0.bin", "key-0", false);
    // Extraction disables the parallel worker so the first file completes
    // before the second one starts.
    add_plan_file("part1.bin", "key-1", true);

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should succeed");
    worker_cleanup.task_id = start.task_id();
    ASSERT_TRUE(start.accepted(), "Start should be accepted");

    bool second_file_blocked = false;
    {
        std::unique_lock<std::mutex> lock(fake.success_gate_mutex);
        second_file_blocked = fake.success_gate_cv.wait_for(
            lock, std::chrono::seconds(5), [&] { return fake.success_gate_waiting; });
    }
    if (!second_file_blocked) {
        {
            std::lock_guard<std::mutex> lock(fake.success_gate_mutex);
            fake.success_gate_open = true;
            fake.success_gate_cv.notify_all();
        }
        // The worker is detached; stop it and wait for a terminal state before
        // returning so ScopedFakeTransport and fake outlive the worker.
        rav1::DownloadCancelRequest cleanup_cancel;
        cleanup_cancel.set_task_id(start.task_id());
        cleanup_cancel.set_delete_partial_bytes(true);
        std::string cleanup_bytes = serialize_msg(cleanup_cancel);
        rac_proto_buffer_t cleanup_buffer;
        rac_proto_buffer_init(&cleanup_buffer);
        (void)rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(cleanup_bytes.data()),
                                        cleanup_bytes.size(), &cleanup_buffer);
        rac_proto_buffer_free(&cleanup_buffer);
        rav1::DownloadProgress cleanup_progress;
        (void)wait_for_terminal(start.task_id(), &cleanup_progress);
    }
    ASSERT_TRUE(second_file_blocked, "Second file should block at the transfer gate");
    rav1::DownloadProgress partial;
    ASSERT_TRUE(poll_progress(start.task_id(), &partial), "Partial progress should be readable");
    ASSERT_TRUE(partial.current_file_index() == 1 && partial.bytes_downloaded() > file_bytes &&
                    partial.bytes_downloaded() < file_bytes * 2,
                "Second file should be partially downloaded before cancel");

    rav1::DownloadCancelRequest first_cancel;
    first_cancel.set_task_id(start.task_id());
    first_cancel.set_delete_partial_bytes(false);
    rav1::DownloadCancelResult first_result;
    rac_result_t first_rc = RAC_ERROR_UNKNOWN;
    bool first_parsed = false;
    std::atomic<bool> cancel_started{false};
    std::thread cancel_thread([&] {
        cancel_started.store(true, std::memory_order_release);
        std::string first_bytes = serialize_msg(first_cancel);
        rac_proto_buffer_t first_buffer;
        rac_proto_buffer_init(&first_buffer);
        first_rc = rac_download_cancel_proto(
            reinterpret_cast<const uint8_t*>(first_bytes.data()), first_bytes.size(),
            &first_buffer);
        if (first_rc == RAC_SUCCESS) {
            first_parsed = parse_cancel(first_buffer, &first_result);
        }
        rac_proto_buffer_free(&first_buffer);
    });
    while (!cancel_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Give the cancel call time to set cancel_requested before the worker
    // resumes; the per-chunk delay keeps the file from finishing first.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        std::lock_guard<std::mutex> lock(fake.success_gate_mutex);
        fake.success_gate_open = true;
        fake.success_gate_cv.notify_all();
    }
    cancel_thread.join();
    ASSERT_TRUE(first_rc == RAC_SUCCESS, "First cancel should succeed");
    ASSERT_TRUE(first_parsed, "First cancel result should parse");
    ASSERT_TRUE(first_result.partial_bytes_preserved(),
                "First cancel should preserve the second file partial");

    rav1::DownloadProgress cancelled;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &cancelled), "Cancelled task should terminal");
    ASSERT_TRUE(cancelled.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Task should be cancelled");
    ASSERT_TRUE(cancelled.current_file_index() == 1,
                "Cancelled progress should point at the second file");
    ASSERT_TRUE(cancelled.storage_key() == "key-1",
                "Cancelled progress should keep the second file storage key");
    ASSERT_TRUE(cancelled.current_file_name() == "part1.bin",
                "Cancelled progress should keep the second file name");
    ASSERT_TRUE(cancelled.bytes_downloaded() > file_bytes,
                "Cancelled progress should include the second file partial");
    ASSERT_TRUE(cancelled.bytes_downloaded() < file_bytes * 2,
                "Cancelled progress should stay below the full plan size");

    rav1::DownloadCancelRequest second_cancel;
    second_cancel.set_task_id(start.task_id());
    second_cancel.set_delete_partial_bytes(true);
    std::string second_bytes = serialize_msg(second_cancel);
    rac_proto_buffer_t second_buffer;
    rac_proto_buffer_init(&second_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(second_bytes.data()),
                                          second_bytes.size(), &second_buffer) == RAC_SUCCESS,
                "Second cancel should succeed");
    rav1::DownloadCancelResult second_result;
    ASSERT_TRUE(parse_cancel(second_buffer, &second_result), "Second cancel result should parse");
    ASSERT_TRUE(second_result.has_error() == false, "Repeated cancel should report success");
    ASSERT_TRUE(second_result.partial_bytes_deleted() > 0,
                "Repeated cancel should delete the second file partial");
    ASSERT_TRUE(!second_result.partial_bytes_preserved(),
                "Repeated cancel should report no preserved bytes");
    rac_proto_buffer_free(&second_buffer);

    rav1::DownloadProgress refreshed;
    ASSERT_TRUE(poll_progress(start.task_id(), &refreshed), "Stored progress should be readable");
    ASSERT_TRUE(refreshed.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Repeated cancel should keep CANCELLED state");
    ASSERT_TRUE(refreshed.bytes_downloaded() == file_bytes,
                "Repeated cancel should keep completed-file bytes");
    ASSERT_TRUE(refreshed.current_file_index() == cancelled.current_file_index(),
                "Repeated cancel should preserve current file index");
    ASSERT_TRUE(refreshed.storage_key() == cancelled.storage_key(),
                "Repeated cancel should preserve storage key");
    ASSERT_TRUE(refreshed.current_file_name() == cancelled.current_file_name(),
                "Repeated cancel should preserve current file name");
    ASSERT_TRUE(refreshed.total_bytes() == cancelled.total_bytes(),
                "Repeated cancel should preserve total bytes");

    worker_cleanup.armed = false;
    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_cancel_stopped_task_keeps_restarted_sidecar() {
    TestResult r;
    r.test_name = "proto_cancel_stopped_task_keeps_restarted_sidecar";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 50;
    fake.success_gate_url = "model.gguf";
    fake.success_gate_enabled = true;
    ScopedFakeTransport scoped(&fake);
    ActiveDownloadCleanup cleanup{&fake, ""};

    std::string base_dir = create_temp_dir("proto_restarted_sidecar");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-restarted-sidecar", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");
    const std::string part_path = plan.files(0).destination_path() + ".part";

    rav1::DownloadStartResult first_start;
    ASSERT_TRUE(start_from_plan(plan, &first_start), "First start should succeed");
    cleanup.task_id = first_start.task_id();
    ASSERT_TRUE(first_start.accepted(), "First start should be accepted");
    bool reached_gate = false;
    {
        std::unique_lock<std::mutex> lock(fake.success_gate_mutex);
        reached_gate = fake.success_gate_cv.wait_for(
            lock, std::chrono::seconds(5), [&] { return fake.success_gate_waiting; });
    }
    rac_result_t first_rc = RAC_ERROR_UNKNOWN;
    if (reached_gate) {
        std::atomic<bool> cancel_started{false};
        std::thread cancel_thread([&] {
            cancel_started.store(true, std::memory_order_release);
            rav1::DownloadCancelRequest first_cancel;
            first_cancel.set_task_id(first_start.task_id());
            first_cancel.set_delete_partial_bytes(false);
            const std::string first_bytes = serialize_msg(first_cancel);
            rac_proto_buffer_t first_buffer;
            rac_proto_buffer_init(&first_buffer);
            first_rc = rac_download_cancel_proto(
                reinterpret_cast<const uint8_t*>(first_bytes.data()), first_bytes.size(),
                &first_buffer);
            rac_proto_buffer_free(&first_buffer);
        });
        while (!cancel_started.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        {
            std::lock_guard<std::mutex> lock(fake.success_gate_mutex);
            fake.success_gate_open = true;
            fake.success_gate_cv.notify_all();
        }
        cancel_thread.join();
    } else {
        std::lock_guard<std::mutex> lock(fake.success_gate_mutex);
        fake.success_gate_open = true;
        fake.success_gate_cv.notify_all();
    }
    ASSERT_TRUE(reached_gate, "First task should block at the transfer gate");
    ASSERT_TRUE(first_rc == RAC_SUCCESS, "First cancel should succeed");
    rav1::DownloadProgress first_terminal;
    ASSERT_TRUE(wait_for_terminal(first_start.task_id(), &first_terminal),
                "First task should terminal");
    ASSERT_TRUE(first_terminal.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "First task should be cancelled");
    ASSERT_TRUE(std::ifstream(part_path).good(), "First cancel should preserve the sidecar");
    cleanup.task_id.clear();
    {
        std::lock_guard<std::mutex> lock(fake.success_gate_mutex);
        fake.success_gate_open = false;
        fake.success_gate_waiting = false;
    }

    rav1::DownloadStartResult second_start;
    ASSERT_TRUE(start_from_plan(plan, &second_start), "Restarted start should succeed");
    cleanup.task_id = second_start.task_id();
    ASSERT_TRUE(second_start.accepted(), "Restarted start should be accepted");
    ASSERT_TRUE(second_start.task_id() != first_start.task_id(),
                "Restarted start should create a new task");
    ASSERT_TRUE(wait_for_success_gate(&fake),
                "Restarted transfer should block at the gate before repeated cancel");

    rav1::DownloadCancelRequest repeat_cancel;
    repeat_cancel.set_task_id(first_start.task_id());
    repeat_cancel.set_delete_partial_bytes(true);
    std::string repeat_bytes = serialize_msg(repeat_cancel);
    rac_proto_buffer_t repeat_buffer;
    rac_proto_buffer_init(&repeat_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(repeat_bytes.data()),
                                          repeat_bytes.size(), &repeat_buffer) == RAC_SUCCESS,
                "Repeated cancel of stopped task should succeed");
    rav1::DownloadCancelResult repeat_result;
    ASSERT_TRUE(parse_cancel(repeat_buffer, &repeat_result),
                "Repeated cancel result should parse");
    ASSERT_TRUE(repeat_result.partial_bytes_deleted() == 0,
                "Repeated cancel must not delete a sidecar owned by the restarted task");
    rac_proto_buffer_free(&repeat_buffer);
    ASSERT_TRUE(std::ifstream(part_path).good(),
                "Restarted task's sidecar should survive the stopped task's cancel");
    open_success_gate(&fake);

    rav1::DownloadProgress second_terminal;
    ASSERT_TRUE(wait_for_terminal(second_start.task_id(), &second_terminal),
                "Restarted task should terminal");
    ASSERT_TRUE(second_terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                "Restarted task should complete using its sidecar");
    ASSERT_TRUE(second_terminal.bytes_downloaded() ==
                    static_cast<int64_t>(fake.payload.size()),
                "Restarted task should report the full payload");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_cancel_running_from_progress_callback() {
    TestResult r;
    r.test_name = "proto_cancel_running_from_progress_callback";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 5;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_reentrant_cancel_running");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-cancel-running", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    CancelRunningState state;
    {
        ScopedRawProgressCallback progress_scope(cancel_running_cb, &state);

        rav1::DownloadStartResult start;
        ASSERT_TRUE(start_from_plan(plan, &start), "Start should return result");
        ASSERT_TRUE(start.accepted(), "Start should be accepted");

        bool returned = false;
        bool cancel_ok = false;
        bool cancel_was_running = false;
        {
            std::unique_lock<std::mutex> lock(state.mutex);
            returned = state.cv.wait_for(lock, std::chrono::seconds(5),
                                         [&] { return state.cancel_returned; });
            cancel_ok = state.cancel_ok;
            cancel_was_running = state.cancel_was_running;
        }
        ASSERT_TRUE(returned, "Cancelling a running task from its progress callback must return");
        ASSERT_TRUE(cancel_ok,
                    "Cancel from the progress callback should succeed without timing out");
        ASSERT_TRUE(cancel_was_running, "Cancel should observe the running task");

        rav1::DownloadProgress terminal;
        ASSERT_TRUE(wait_for_terminal(start.task_id(), &terminal), "Task should terminal");
        ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                    "Task should end in CANCELLED");
        ASSERT_TRUE(terminal.bytes_downloaded() <
                        static_cast<int64_t>(fake.payload.size()),
                    "Cancelled task should stop before downloading the whole payload");
    }

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_clear_progress_callback_waits_for_inflight() {
    TestResult r;
    r.test_name = "proto_clear_progress_callback_waits_for_inflight";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 1;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_clear_waits");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-clear-waits", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    BlockingProgressState state;
    ScopedRawProgressCallback progress_scope(blocking_progress_cb, &state);
    std::thread starter;
    std::thread clearer;
    BlockingProgressCleanup cleanup{&state, &starter, &clearer};

    // Start on a helper thread: the worker can enter the blocking callback
    // before the start call's own emit_progress runs, which would otherwise
    // leave the test thread waiting on the sink lock held by the callback.
    starter = std::thread([&] {
        rav1::DownloadStartResult start;
        const bool ok = start_from_plan(plan, &start);
        std::lock_guard<std::mutex> lock(state.mutex);
        state.start_ok = ok && start.accepted();
        state.task_id = start.task_id();
        state.cv.notify_all();
    });

    {
        std::unique_lock<std::mutex> lock(state.mutex);
        ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return state.entered; }),
                    "Worker should enter the blocking progress callback");
    }

    clearer = std::thread([&] {
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.clear_started = true;
        }
        state.cv.notify_all();
        rac_download_set_progress_proto_callback(nullptr, nullptr);
        state.clear_returned.store(true);
    });
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        ASSERT_TRUE(state.cv.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return state.clear_started; }),
                    "Clear thread should start");
    }
    for (int i = 0; i < 5000 &&
                    rac::download::progress_callback_setter_waiters_for_test() == 0;
         ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool setter_reached = rac::download::progress_callback_setter_waiters_for_test() > 0;
    const bool returned_while_blocked = state.clear_returned.load();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.release = true;
    }
    state.cv.notify_all();
    clearer.join();
    starter.join();

    ASSERT_TRUE(setter_reached, "Clear thread should be blocked inside the setter");
    ASSERT_TRUE(!returned_while_blocked,
                "Clearing the callback must wait for an in-flight callback on another thread");
    ASSERT_TRUE(state.clear_returned.load(), "Clearing should return after the callback finishes");

    std::string task_id;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        ASSERT_TRUE(state.start_ok, "Start should be accepted");
        task_id = state.task_id;
    }
    rav1::DownloadProgress terminal;
    ASSERT_TRUE(wait_for_terminal(task_id, &terminal), "Download should finish");
    ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                "Download should complete after the callback is cleared");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_nested_multifile_reports_model_root() {
    TestResult r;
    r.test_name = "proto_nested_multifile_reports_model_root";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);
    std::string base_dir = create_temp_dir("proto_nested_multifile");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    const std::string model_id = "proto-nested-multifile";
    const std::string model_name = "Nested multifile";
    const std::string model_url = "http://fake/success";
    rac_model_info_t registered{};
    registered.id = const_cast<char*>(model_id.c_str());
    registered.name = const_cast<char*>(model_name.c_str());
    registered.download_url = const_cast<char*>(model_url.c_str());
    registered.category = RAC_MODEL_CATEGORY_IMAGE_GENERATION;
    registered.framework = RAC_FRAMEWORK_QHEXRT;
    registered.format = RAC_MODEL_FORMAT_QNN_CONTEXT;
    ASSERT_TRUE(rac_register_model(&registered) == RAC_SUCCESS,
                "Model must be registered so the start path resolves its framework root");

    rav1::DownloadPlanRequest request;
    request.set_model_id(model_id);
    rav1::ModelInfo* model = request.mutable_model();
    model->set_id(model_id);
    model->set_name(model_name);
    model->set_download_url(model_url);
    model->set_framework(rav1::INFERENCE_FRAMEWORK_QHEXRT);
    model->set_format(rav1::MODEL_FORMAT_QNN_CONTEXT);
    for (const auto& relative : {std::string("context/model.bin"), std::string("manifest.json")}) {
        auto* file = model->mutable_multi_file()->add_files();
        file->set_url(model_url + "/" + relative);
        file->set_filename(relative.substr(relative.find_last_of('/') + 1));
        file->set_relative_path(relative);
        file->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
        file->set_size_bytes(static_cast<int64_t>(fake.payload.size()));
    }

    std::string plan_bytes = serialize_msg(request);
    rac_proto_buffer_t plan_buffer;
    rac_proto_buffer_init(&plan_buffer);
    ASSERT_TRUE(rac_download_plan_proto(reinterpret_cast<const uint8_t*>(plan_bytes.data()),
                                        plan_bytes.size(), &plan_buffer) == RAC_SUCCESS,
                "Nested multi-file plan should succeed");
    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(parse_plan(plan_buffer, &plan), "Nested multi-file plan should parse");
    rac_proto_buffer_free(&plan_buffer);
    ASSERT_TRUE(plan.can_start() && plan.files_size() == 2,
                "Nested multi-file plan should contain both files");

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Nested multi-file start should parse");
    ASSERT_TRUE(start.accepted(), "Nested multi-file start should be accepted");
    rav1::DownloadProgress terminal;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &terminal),
                "Nested multi-file download should finish");
    ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                "Nested multi-file download should complete");

    char model_folder[4096];
    ASSERT_TRUE(rac_model_paths_get_model_folder(model_id.c_str(), RAC_FRAMEWORK_QHEXRT,
                                                 model_folder, sizeof(model_folder)) == RAC_SUCCESS,
                "Canonical model root should resolve");
    ASSERT_TRUE(
        terminal.local_path() == std::string(model_folder),
        "Completed multi-file local_path must be the model root, not the first nested parent");
    ASSERT_TRUE(std::ifstream(std::string(model_folder) + "/context/model.bin").good(),
                "Nested context should exist under the model root");
    ASSERT_TRUE(std::ifstream(std::string(model_folder) + "/manifest.json").good(),
                "Root manifest should exist beside the nested context directory");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// Builds + plans a 2-file bundle whose per-file URLs share `url_base`, each
// carrying an explicit size so the pre-flight gate + parallel accounting have
// per-file totals. Two required non-archive files with resume_from==0 satisfy
// can_download_files_in_parallel(), so the start path drives
// run_parallel_direct_download_worker. Returns the parsed start result.
static bool plan_and_start_parallel_bundle(FakeTransport& fake, const std::string& model_id,
                                           const std::string& url_base, int64_t per_file_bytes,
                                           rav1::DownloadStartResult* out_start) {
    rac_model_info_t registered{};
    registered.id = const_cast<char*>(model_id.c_str());
    registered.name = const_cast<char*>(model_id.c_str());
    std::string base_copy = url_base;
    registered.download_url = const_cast<char*>(base_copy.c_str());
    registered.category = RAC_MODEL_CATEGORY_IMAGE_GENERATION;
    registered.framework = RAC_FRAMEWORK_QHEXRT;
    registered.format = RAC_MODEL_FORMAT_QNN_CONTEXT;
    if (rac_register_model(&registered) != RAC_SUCCESS)
        return false;

    rav1::DownloadPlanRequest request;
    request.set_model_id(model_id);
    rav1::ModelInfo* model = request.mutable_model();
    model->set_id(model_id);
    model->set_name(model_id);
    model->set_download_url(url_base);
    model->set_framework(rav1::INFERENCE_FRAMEWORK_QHEXRT);
    model->set_format(rav1::MODEL_FORMAT_QNN_CONTEXT);
    for (const auto& relative : {std::string("part_a.bin"), std::string("part_b.bin")}) {
        auto* file = model->mutable_multi_file()->add_files();
        file->set_url(url_base + "/" + relative);
        file->set_filename(relative);
        file->set_relative_path(relative);
        file->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
        file->set_size_bytes(per_file_bytes);
    }

    std::string plan_bytes = serialize_msg(request);
    rac_proto_buffer_t plan_buffer;
    rac_proto_buffer_init(&plan_buffer);
    if (rac_download_plan_proto(reinterpret_cast<const uint8_t*>(plan_bytes.data()),
                                plan_bytes.size(), &plan_buffer) != RAC_SUCCESS) {
        rac_proto_buffer_free(&plan_buffer);
        return false;
    }
    rav1::DownloadPlanResult plan;
    bool parsed = parse_plan(plan_buffer, &plan);
    rac_proto_buffer_free(&plan_buffer);
    if (!parsed || !plan.can_start() || plan.files_size() != 2)
        return false;

    return start_from_plan(plan, out_start);
}

// #4 parallel retry: a transient network drop on a bundle file must NOT fail the
// whole download. The parallel worker shares execute_stream_with_retry with the
// sequential path, so each part resumes from its ".part" sidecar and completes.
// The "/flaky" transport fails each part's first stream once (after flushing a
// prefix) and then serves the resume tail — so a successful terminal state and
// on-disk files prove the parallel worker retried.
static TestResult test_proto_parallel_retries_transient_then_completes() {
    TestResult r;
    r.test_name = "proto_parallel_retries_transient_then_completes";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_parallel_retry");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    const std::string model_id = "proto-parallel-retry";
    rav1::DownloadStartResult start;
    ASSERT_TRUE(plan_and_start_parallel_bundle(fake, model_id, "http://fake/flaky",
                                               static_cast<int64_t>(fake.payload.size()), &start),
                "Flaky 2-file bundle should plan and start");
    ASSERT_TRUE(start.accepted(), "Parallel bundle start should be accepted");

    rav1::DownloadProgress terminal;
    // One 500ms backoff per part plus the transfer — 8s is generous headroom.
    ASSERT_TRUE(wait_for_terminal_ms(start.task_id(), 8000, &terminal),
                "Parallel retry download should reach a terminal state");
    ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                "Transient drops must be retried, not fail the whole download");

    // Each distinct "/flaky" part failed its first fresh stream exactly once and
    // then completed via a resume, so both a fail and a resume must have run.
    {
        std::lock_guard<std::mutex> lock(fake.flaky_mutex);
        ASSERT_TRUE(fake.flaky_urls_failed_once.size() == 2,
                    "Both parallel parts should have taken their one transient failure");
        ASSERT_TRUE(fake.resume_attempts >= 2,
                    "Both parts should have resumed from their .part sidecar after the drop");
    }

    char model_folder[4096];
    ASSERT_TRUE(rac_model_paths_get_model_folder(model_id.c_str(), RAC_FRAMEWORK_QHEXRT,
                                                 model_folder, sizeof(model_folder)) == RAC_SUCCESS,
                "Model root should resolve");
    std::string folder(model_folder);
    for (const auto& part : {std::string("part_a.bin"), std::string("part_b.bin")}) {
        std::ifstream in(folder + "/" + part, std::ios::binary);
        std::vector<uint8_t> got((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
        ASSERT_TRUE(got == fake.payload,
                    "Retried+resumed part must equal the full payload byte-for-byte");
        // The finalize rename must have consumed the ".part" sidecar.
        ASSERT_TRUE(!std::ifstream(folder + "/" + part + ".part").good(),
                    "No .part sidecar should survive a completed retry");
    }

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// #4 retry is BOUNDED: a URL that network-errors on every attempt must give up
// after the fixed attempt budget and fail the whole parallel download rather
// than spin forever. "/network" always returns a network error (never a prefix,
// never a resume tail), so no part can complete.
static TestResult test_proto_parallel_permanent_error_fails_after_retries() {
    TestResult r;
    r.test_name = "proto_parallel_permanent_error_fails_after_retries";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_parallel_permanent");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    const std::string model_id = "proto-parallel-permanent";
    rav1::DownloadStartResult start;
    ASSERT_TRUE(plan_and_start_parallel_bundle(fake, model_id, "http://fake/network",
                                               static_cast<int64_t>(fake.payload.size()), &start),
                "Always-failing 2-file bundle should still plan and start");
    ASSERT_TRUE(start.accepted(), "Parallel bundle start should be accepted");

    rav1::DownloadProgress terminal;
    // 4 attempts back off 500ms + 1s + 2s = 3.5s per part before giving up;
    // 15s covers that plus the two parts running concurrently, with margin.
    ASSERT_TRUE(wait_for_terminal_ms(start.task_id(), 15000, &terminal),
                "Bounded retry must terminate (not hang) on a permanent network error");
    ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_FAILED,
                "A permanently unreachable part must fail after the retry budget is exhausted");
    ASSERT_TRUE(terminal.local_path().empty(),
                "A failed parallel download must not publish a final path");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// NOTE: DownloadResumeRequest/DownloadResumeResult and the resume_token field
// (on DownloadCancelResult/DownloadStartResult/DownloadProgress) were all
// deleted from idl/download_service.proto. Starting a download IS resuming
// it now: rac_download_start_proto{model_id} always picks up any valid
// on-disk partial automatically, and there is no separate resume verb or
// logical token to echo. This test now exercises that implicit-resume path:
// cancel a download (preserving partial bytes), then re-issue
// rac_download_start_proto with the SAME plan/model_id and confirm it
// resumes from the preserved partial and completes.
static TestResult test_proto_cancel_resume() {
    TestResult r;
    r.test_name = "proto_cancel_resume";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 2;
    ScopedFakeTransport scoped(&fake);
    ProgressCapture capture;
    ScopedProgressCallback progress_scope(&capture);

    std::string base_dir = create_temp_dir("proto_cancel_resume");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-resume", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should succeed");
    ASSERT_TRUE(start.accepted(), "Start should be accepted");
    ASSERT_TRUE(wait_for_downloaded_progress(&capture),
                "Downloaded progress should arrive before cancel");

    rav1::DownloadCancelRequest cancel;
    cancel.set_task_id(start.task_id());
    cancel.set_delete_partial_bytes(false);
    std::string cancel_bytes = serialize_msg(cancel);
    rac_proto_buffer_t cancel_buffer;
    rac_proto_buffer_init(&cancel_buffer);
    ASSERT_TRUE(rac_download_cancel_proto(reinterpret_cast<const uint8_t*>(cancel_bytes.data()),
                                          cancel_bytes.size(), &cancel_buffer) == RAC_SUCCESS,
                "Cancel call should succeed");
    rav1::DownloadCancelResult cancel_result;
    ASSERT_TRUE(parse_cancel(cancel_buffer, &cancel_result), "Cancel result should parse");
    ASSERT_TRUE(cancel_result.has_error() == false, "Cancel result should report success");
    ASSERT_TRUE(cancel_result.was_running(), "Cancel should observe a running task");
    ASSERT_TRUE(cancel_result.partial_bytes_preserved(),
                "Cancel without deletion should preserve partial bytes");
    rac_proto_buffer_free(&cancel_buffer);

    rav1::DownloadProgress cancelled;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &cancelled), "Cancelled task should terminal");
    ASSERT_TRUE(cancelled.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "Task should be cancelled, not completed");
    ASSERT_TRUE(cancelled.bytes_downloaded() > 0,
                "Cancelled progress should preserve partial byte count");

    int64_t partial_size = 0;
    if (plan.files_size() > 0) {
        // A cancelled transfer preserves its bytes in the ".part" sidecar; the
        // final path only materializes on the finalize rename after completion.
        std::ifstream partial(plan.files(0).destination_path() + ".part",
                              std::ios::binary | std::ios::ate);
        partial_size = partial.good() ? static_cast<int64_t>(partial.tellg()) : 0;
    }
    ASSERT_TRUE(partial_size > 0 && std::cmp_less(partial_size, fake.payload.size()),
                "Cancel should leave partial bytes for resume");

    // Re-issuing rac_download_start_proto for the same plan/model_id IS the
    // resume verb now. The previous task is terminal (CANCELLED), so this
    // spawns a fresh task that picks up the ".part" sidecar automatically.
    rav1::DownloadStartResult resumed_start;
    ASSERT_TRUE(start_from_plan(plan, &resumed_start), "Restart-as-resume should succeed");
    ASSERT_TRUE(resumed_start.accepted(), "Restart-as-resume should be accepted");
    ASSERT_TRUE(resumed_start.initial_progress().bytes_downloaded() == partial_size,
                "Resumed start's initial progress should preserve partial byte count");
    ASSERT_TRUE(resumed_start.initial_progress().state() == rav1::DOWNLOAD_STATE_RESUMING,
                "Resumed start should report the RESUMING state");

    rav1::DownloadProgress completed;
    ASSERT_TRUE(wait_for_state(resumed_start.task_id(), rav1::DOWNLOAD_STATE_COMPLETED, &completed),
                "Resumed task should finish");
    ASSERT_TRUE(completed.state() == rav1::DOWNLOAD_STATE_COMPLETED,
                "Resumed task should complete");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// A transfer that waits for data does not notice a cancel. Another download of the model must not
// join it: it would end as cancelled, and with a shutdown in between it is that of another account.
static TestResult test_proto_start_after_a_cancel_that_is_not_done() {
    TestResult r;
    r.test_name = "proto_start_after_a_cancel_that_is_not_done";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 3000;  // longer than a cancel waits
    ScopedFakeTransport scoped(&fake);
    ProgressCapture capture;
    ScopedProgressCallback progress_scope(&capture);

    std::string base_dir = create_temp_dir("proto_start_after_a_cancel");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-stalled", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");
    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start) && start.accepted(), "Start should be accepted");
    ASSERT_TRUE(wait_for_downloaded_progress(&capture), "The transfer should begin");

    rav1::DownloadCancelResult cancelled;
    ASSERT_TRUE(cancel_task(start.task_id(), false, &cancelled), "Cancel call should succeed");
    ASSERT_TRUE(cancelled.has_error() && cancelled.was_running(), "The transfer still runs");

    rav1::DownloadStartResult early;
    ASSERT_TRUE(start_from_plan(plan, &early), "Start call should succeed");
    ASSERT_TRUE(!early.accepted() && early.has_error() && early.task_id().empty(),
                "A new start does not join the cancelled one");

    rav1::DownloadProgress progress;
    ASSERT_TRUE(wait_for_terminal_ms(start.task_id(), 5000, &progress) &&
                    progress.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "The first one ends as cancelled");
    fake.sleep_ms_per_chunk = 0;
    rav1::DownloadStartResult next;
    ASSERT_TRUE(start_from_plan(plan, &next) && next.accepted(), "After that it can start");
    ASSERT_TRUE(wait_for_state(next.task_id(), rav1::DOWNLOAD_STATE_COMPLETED, &progress),
                "and completes");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

// The app gives a model up, and the shutdown that follows cancels the download once more.
static TestResult test_proto_second_cancel_keeps_the_deletion() {
    TestResult r;
    r.test_name = "proto_second_cancel_keeps_the_deletion";

    FakeTransport fake;
    fake.sleep_ms_per_chunk = 3000;  // longer than a cancel waits
    ScopedFakeTransport scoped(&fake);
    ProgressCapture capture;
    ScopedProgressCallback progress_scope(&capture);

    std::string base_dir = create_temp_dir("proto_second_cancel");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-given-up", "http://fake/success/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");
    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start) && start.accepted(), "Start should be accepted");
    ASSERT_TRUE(wait_for_downloaded_progress(&capture), "The transfer should begin");
    const std::string partial = plan.files(0).destination_path() + ".part";
    ASSERT_TRUE(std::ifstream(partial).good(), "It has bytes on the disk");

    rav1::DownloadCancelResult cancelled;
    ASSERT_TRUE(cancel_task(start.task_id(), true, &cancelled) && cancelled.has_error(),
                "The first cancel gives up");
    ASSERT_TRUE(cancel_task(start.task_id(), false, &cancelled) && cancelled.was_running(),
                "The second one is accepted");

    rav1::DownloadProgress progress;
    ASSERT_TRUE(wait_for_terminal_ms(start.task_id(), 5000, &progress) &&
                    progress.state() == rav1::DOWNLOAD_STATE_CANCELLED,
                "The download ends as cancelled");
    ASSERT_TRUE(!std::ifstream(partial).good(), "Its bytes are gone");

    remove_dir(base_dir);
    r.passed = true;
    return r;
}

static TestResult test_proto_failed_transfer_no_stale_completion() {
    TestResult r;
    r.test_name = "proto_failed_transfer_no_stale_completion";

    FakeTransport fake;
    ScopedFakeTransport scoped(&fake);

    std::string base_dir = create_temp_dir("proto_fail");
    ASSERT_TRUE(!base_dir.empty(), "Failed to create temp dir");
    rac_model_paths_set_base_dir(base_dir.c_str());

    rav1::DownloadPlanResult plan;
    ASSERT_TRUE(make_plan("proto-model-fail", "http://fake/fail/model.gguf",
                          static_cast<int64_t>(fake.payload.size()), &plan),
                "Plan should succeed");

    rav1::DownloadStartResult start;
    ASSERT_TRUE(start_from_plan(plan, &start), "Start should return result");
    ASSERT_TRUE(start.accepted(), "Start should be accepted");

    rav1::DownloadProgress terminal;
    ASSERT_TRUE(wait_for_terminal(start.task_id(), &terminal), "Failed task should terminal");
    ASSERT_TRUE(terminal.state() == rav1::DOWNLOAD_STATE_FAILED,
                "Failed transfer must not be marked completed");
    ASSERT_TRUE(terminal.local_path().empty(), "Failed transfer should not publish final path");
    // resume_token: reserved on DownloadProgress -- resume is implicit now.

    remove_dir(base_dir);
    r.passed = true;
    return r;
}
#endif

// =============================================================================
// Test runner
// =============================================================================

int main(int argc, char** argv) {
    try {
        TestSuite suite("download_orchestrator");

        // rac_download_requires_extraction
        suite.add("requires_extraction_tar_gz", test_requires_extraction_tar_gz);
        suite.add("requires_extraction_tar_bz2", test_requires_extraction_tar_bz2);
        suite.add("requires_extraction_zip", test_requires_extraction_zip);
        suite.add("requires_extraction_no_archive", test_requires_extraction_no_archive);
        suite.add("requires_extraction_url_with_query", test_requires_extraction_url_with_query);

        // rac_find_model_path_after_extraction
        suite.add("find_model_single_gguf", test_find_model_single_gguf);
        suite.add("find_model_nested_gguf", test_find_model_nested_gguf);
        suite.add("find_model_nested_directory", test_find_model_nested_directory);
        suite.add("find_model_directory_based_onnx", test_find_model_directory_based_onnx);
        suite.add("find_model_skips_hidden_files", test_find_model_skips_hidden_files);
        suite.add("find_model_unknown_structure", test_find_model_unknown_structure);
        suite.add("find_model_empty_dir", test_find_model_empty_dir);
        suite.add("find_model_null_args", test_find_model_null_args);

        // rac_download_compute_destination
        suite.add("compute_destination_needs_base_dir", test_compute_destination_needs_base_dir);
        suite.add("compute_destination_archive", test_compute_destination_archive);
        suite.add("compute_destination_null_args", test_compute_destination_null_args);

#ifdef RAC_HAVE_PROTOBUF
        // proto-byte workflow ABI
        suite.add("proto_plan_single_file", test_proto_plan_single_file);
        suite.add("proto_plan_multifile_uses_declared_aggregate_when_head_unknown",
                  test_proto_plan_multifile_uses_declared_aggregate_when_head_unknown);
        suite.add("proto_plan_invalid_url", test_proto_plan_invalid_url);
        suite.add("proto_plan_resume_metadata", test_proto_plan_resume_metadata);
        suite.add("proto_plan_self_heals_oversized_existing_bytes",
                  test_proto_plan_self_heals_oversized_existing_bytes);
        // pass2-syn-115 / security-privacy-storage-network-001 regression
        suite.add("proto_plan_rejects_path_traversal_destination",
                  test_proto_plan_rejects_path_traversal_destination);
        suite.add("proto_start_skips_traversal_unsafe_plan_entry",
                  test_proto_start_skips_traversal_unsafe_plan_entry);
        suite.add("proto_start_no_adapter", test_proto_start_no_adapter);
        suite.add("proto_start_progress_callback_complete",
                  test_proto_start_progress_callback_complete);
        suite.add("proto_start_from_progress_callback",
                  test_proto_start_from_progress_callback);
        suite.add("proto_cancel_failed_from_progress_callback",
                  test_proto_cancel_failed_from_progress_callback);
        suite.add("proto_cancel_every_event_stops_drain",
                  test_proto_cancel_every_event_stops_drain);
        suite.add("proto_repeated_cancel_refreshes_stored_progress",
                  test_proto_repeated_cancel_refreshes_stored_progress);
        suite.add("proto_repeated_cancel_keeps_progress_when_delete_fails",
                  test_proto_repeated_cancel_keeps_progress_when_delete_fails);
        suite.add("proto_repeated_cancel_preserves_multifile_progress",
                  test_proto_repeated_cancel_preserves_multifile_progress);
        suite.add("proto_cancel_stopped_task_keeps_restarted_sidecar",
                  test_proto_cancel_stopped_task_keeps_restarted_sidecar);
        suite.add("proto_cancel_running_from_progress_callback",
                  test_proto_cancel_running_from_progress_callback);
        suite.add("proto_clear_progress_callback_waits_for_inflight",
                  test_proto_clear_progress_callback_waits_for_inflight);
        suite.add("proto_nested_multifile_reports_model_root",
                  test_proto_nested_multifile_reports_model_root);
        // #4 parallel download retry-with-resume (shared execute_stream_with_retry).
        suite.add("proto_parallel_retries_transient_then_completes",
                  test_proto_parallel_retries_transient_then_completes);
        suite.add("proto_parallel_permanent_error_fails_after_retries",
                  test_proto_parallel_permanent_error_fails_after_retries);
        suite.add("proto_cancel_resume", test_proto_cancel_resume);
        suite.add("proto_start_after_a_cancel_that_is_not_done",
                  test_proto_start_after_a_cancel_that_is_not_done);
        suite.add("proto_second_cancel_keeps_the_deletion",
                  test_proto_second_cancel_keeps_the_deletion);
        suite.add("proto_failed_transfer_no_stale_completion",
                  test_proto_failed_transfer_no_stale_completion);
#endif

        return suite.run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FATAL: uncaught exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FATAL: uncaught unknown exception\n");
        return 1;
    }
}

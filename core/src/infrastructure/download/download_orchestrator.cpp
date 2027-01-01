/**
 * @file download_orchestrator.cpp
 * @brief Download Orchestrator - High-Level Model Download Lifecycle Management
 *
 * Consolidates download business logic from Swift/Kotlin/RN/Flutter/Web SDKs into C++.
 * Each SDK provides an HTTP transport adapter (rac_http_transport_register) and
 * drives the workflow through the proto-byte ABI: rac_download_plan_proto →
 * rac_download_start_proto → rac_download_cancel_proto / rac_download_resume_proto /
 * rac_download_progress_poll_proto / rac_download_cleanup_terminal_tasks_proto.
 *
 * Full lifecycle:
 *   1. Plan: rac_download_plan_proto validates the model + storage and emits a
 *      DownloadPlanResult with per-file destinations rooted under the per-model
 *      folder (path-traversal hardened via safe_descriptor_path_under).
 *   2. Start: rac_download_start_proto registers a proto_download_task and
 *      spawns a worker thread (run_proto_download_worker) that drives the
 *      transfer via rac::http::execute_stream.
 *   3. Worker: for each file → execute_stream → optional extraction →
 *      post-finalize size guard → update progress / model registry.
 *   4. Cancel/resume/progress flow through the proto-byte entry points and
 *      observe per-task atomics on proto_download_task.
 *
 * Edge cases handled:
 *   - Zip-slip / path traversal: is_safe_relative_descriptor_path +
 *     safe_descriptor_path_under reject ../absolute/backslash/empty components,
 *     canonicalize, and enforce containment under the model folder.
 *   - Resume: is_resume_candidate / resume_token / make_resume_token — a
 *     re-issued download with a matching token resumes the partial transfer.
 *   - Cancel: per-task cancel_requested atomic + delete_partial_on_cancel decides
 *     whether the .part file is removed.
 *   - Task lookup collision: dedupe by task_id → resume_token → model_id,
 *     preferring active over stale terminal tasks.
 *   - Insufficient storage: pre-flight gate returns "insufficient storage".
 *   - Post-finalize size guard: verifies the downloaded file size against the
 *     expected descriptor size; a mismatch fails the file.
 *   - Archive members: optional extraction step after stream finalize.
 *   - Terminal-task cleanup: rac_download_cleanup_terminal_tasks_proto.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/internal/platform_compat.h"
#include "infrastructure/download/download_progress_internal.h"
#include "infrastructure/download/partial_download_internal.h"
#include "infrastructure/model_management/artifact_write_internal.h"
#include "infrastructure/model_management/model_manifest_internal.h"
#include "infrastructure/rac_path_safety_internal.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

#ifdef _WIN32
#include <direct.h>  // for _mkdir
#endif

#include "../http/rac_http_internal.h"
#include "rac/core/rac_core.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/foundation/rac_proto_adapters.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/foundation/rac_sha256.h"
#include "rac/infrastructure/download/rac_download_orchestrator.h"
#include "rac/infrastructure/events/rac_sdk_emit.h"
#include "rac/infrastructure/extraction/rac_extraction.h"
#include "rac/infrastructure/http/rac_http_client.h"
#include "rac/infrastructure/http/rac_http_transport.h"
#include "rac/infrastructure/model_management/rac_model_paths.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/infrastructure/model_management/rac_model_types.h"
#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"

#ifdef RAC_HAVE_PROTOBUF
#include "download_service.pb.h"
#endif

static const char* LOG_TAG = "DownloadOrchestrator";

namespace fs = std::filesystem;

namespace {

// ───────────────────────── disk-space pre-flight helpers ─────────────────────
// Shared by the planner (pre-flight gate) and the per-file worker (runtime
// safety net) so a download is refused — with a clear message — before it can
// fill the device and leave a stuck partial.

// Human-readable size, e.g. "6.2 GB" / "850 MB".
std::string human_size(int64_t bytes) {
    char buf[32];
    if (bytes >= 1000000000LL) {
        snprintf(buf, sizeof(buf), "%.1f GB", static_cast<double>(bytes) / 1e9);
    } else {
        snprintf(buf, sizeof(buf), "%.0f MB", static_cast<double>(bytes) / 1e6);
    }
    return std::string(buf);
}

// Free bytes on the filesystem that will hold `path`. The per-model folder may
// not exist yet, so walk up to the nearest existing ancestor. Returns -1 when
// it cannot be determined (e.g. WASM/MEMFS), so callers can skip the gate.
int64_t filesystem_available_bytes(const std::string& path) {
#if defined(__EMSCRIPTEN__)
    // MEMFS `fs::space` reports WASM-heap leftovers (often ~1–2 GB), not the
    // browser Origin Private File System quota. Trusting that figure falsely
    // refuses multi-GB model downloads even when OPFS has tens of GB free.
    // The Web SDK passes `available_storage_bytes` from
    // `navigator.storage.estimate()`; when it does not, treat free space as
    // unknown so the EMSCRIPTEN fail-open path (require_free_space=false)
    // applies instead of a misleading MEMFS comparison.
    (void)path;
    return -1;
#else
    std::error_code ec;
    fs::path probe(path);
    while (!probe.empty()) {
        if (fs::exists(probe, ec))
            break;
        fs::path parent = probe.parent_path();
        if (parent == probe)
            break;
        probe = parent;
    }
    if (probe.empty())
        return -1;
    fs::space_info si = fs::space(probe, ec);
    if (ec)
        return -1;
    if (si.available == static_cast<uintmax_t>(-1))
        return -1;
    if (si.available > static_cast<uintmax_t>(INT64_MAX))
        return INT64_MAX;
    return static_cast<int64_t>(si.available);
#endif
}

// Synchronous HTTP HEAD to learn a remote file's Content-Length. Returns the
// byte length, or -1 when unknown (no transport, non-2xx, or missing header).
// Used at plan time to size multi-file bundles whose catalog entries carry no
// per-file size, so the pre-flight storage gate can fire before any bytes land.
//
// When @p out_http_status is non-null it receives the HEAD response status so
// callers can distinguish an auth-blocked probe (401/403 — a private/gated repo
// or a missing Hugging Face token) from a genuine "server sent no
// Content-Length". A -1 return with a 401/403 status is an access failure, not
// an unknown size.
//
// The probe is an optimisation, never a gate. Every failure mode — no
// transport, a refused request, a fault inside a platform transport — has to
// land on "size unknown" so the caller keeps the catalogue's
// download_size_bytes and the plan still starts. A probe that propagates a
// failure outward instead kills the plan before a single byte is requested,
// which is how a working artifact ends up looking like a dead one.
int64_t http_head_content_length(const std::string& url, int32_t* out_http_status = nullptr) {
    if (out_http_status)
        *out_http_status = 0;
    if (rac_http_transport_is_registered() != RAC_TRUE)
        return -1;
    rac_http_client_t* client = nullptr;
    if (rac_http_client_create(&client) != RAC_SUCCESS || client == nullptr)
        return -1;
    rac_http_request_t req{};
    req.method = "HEAD";
    req.url = url.c_str();
    req.timeout_ms = 15000;
    req.follow_redirects = RAC_TRUE;
    // Without an explicit Accept-Encoding, platform transports (OkHttp,
    // URLSession) negotiate gzip transparently and then STRIP Content-Length
    // from the decoded response — a compressible file (vocab.txt, *.json)
    // probes as size-unknown and trips the fail-closed storage gate. Identity
    // keeps the true byte count on the wire.
    rac_http_header_kv_t accept_identity{"Accept-Encoding", "identity"};
    req.headers = &accept_identity;
    req.header_count = 1;
    rac_http_response_t resp{};
    int64_t len = -1;
    // Platform transports are free to fault rather than return an error code —
    // the WASM adapter in particular can have a JS exception thrown back across
    // this frame by emscripten's glue. Contain it here so the worst a broken
    // probe can do is leave the size unknown.
    try {
        rac_result_t rc = rac_http_request_send(client, &req, &resp);
        if (out_http_status && rc == RAC_SUCCESS)
            *out_http_status = resp.status;
        if (rc == RAC_SUCCESS && (resp.status == 401 || resp.status == 403)) {
            RAC_LOG_WARNING(
                LOG_TAG,
                "HEAD probe rejected with HTTP %d (authentication/authorization failure) — "
                "the size is unknown because access was denied, not because the server "
                "omitted Content-Length",
                static_cast<int>(resp.status));
        }
        if (rc == RAC_SUCCESS && resp.status >= 200 && resp.status < 300 &&
            resp.headers != nullptr) {
            for (size_t i = 0; i < resp.header_count; ++i) {
                const char* name = resp.headers[i].name;
                const char* value = resp.headers[i].value;
                if (name == nullptr || value == nullptr)
                    continue;
                static const char* kWant = "content-length";
                const size_t n = std::strlen(kWant);
                if (std::strlen(name) != n)
                    continue;
                bool match = true;
                for (size_t k = 0; k < n; ++k) {
                    char c = name[k];
                    if (c >= 'A' && c <= 'Z')
                        c = static_cast<char>(c - 'A' + 'a');
                    if (c != kWant[k]) {
                        match = false;
                        break;
                    }
                }
                if (match) {
                    long long v = std::strtoll(value, nullptr, 10);
                    if (v > 0)
                        len = static_cast<int64_t>(v);
                    break;
                }
            }
        }
    } catch (...) {
        RAC_LOG_WARNING(LOG_TAG,
                        "HEAD probe faulted — treating the download size as unknown and "
                        "falling back to the catalog size");
        len = -1;
        if (out_http_status)
            *out_http_status = 0;
    }
    rac_http_response_free(&resp);
    rac_http_client_destroy(client);
    return len;
}

}  // namespace

// =============================================================================
// INTERNAL HELPERS
// =============================================================================

/**
 * Get file extension from a URL/path string (without dot).
 * Handles compound extensions like .tar.gz, .tar.bz2, .tar.xz.
 */
static std::string get_file_extension(const char* url) {
    if (!url)
        return "";

    std::string path(url);

    // Strip query string and fragment
    auto query_pos = path.find('?');
    if (query_pos != std::string::npos)
        path = path.substr(0, query_pos);
    auto frag_pos = path.find('#');
    if (frag_pos != std::string::npos)
        path = path.substr(0, frag_pos);

    // Find the last path component
    auto slash_pos = path.rfind('/');
    std::string filename = (slash_pos != std::string::npos) ? path.substr(slash_pos + 1) : path;

    // Check for compound extensions first
    if (filename.length() > 7) {
        std::string lower = filename;
        for (auto& c : lower)
            c = static_cast<char>(tolower(c));

        if (lower.ends_with(".tar.gz"))
            return "tar.gz";
        if (lower.ends_with(".tar.bz2"))
            return "tar.bz2";
        if (lower.ends_with(".tar.xz"))
            return "tar.xz";
        if (lower.ends_with(".tgz"))
            return "tar.gz";
        if (lower.ends_with(".tbz2"))
            return "tar.bz2";
        if (lower.ends_with(".txz"))
            return "tar.xz";
    }

    // Simple extension
    auto dot_pos = filename.rfind('.');
    if (dot_pos != std::string::npos && dot_pos < filename.length() - 1) {
        return filename.substr(dot_pos + 1);
    }

    return "";
}

/**
 * Get the filename (without extension) from a URL.
 */
static std::string get_filename_stem(const char* url) {
    if (!url)
        return "";

    std::string path(url);
    auto query_pos = path.find('?');
    if (query_pos != std::string::npos)
        path = path.substr(0, query_pos);

    auto slash_pos = path.rfind('/');
    std::string filename = (slash_pos != std::string::npos) ? path.substr(slash_pos + 1) : path;

    // Strip compound extensions
    std::string lower = filename;
    for (auto& c : lower)
        c = static_cast<char>(tolower(c));

    const char* compound_exts[] = {".tar.gz", ".tar.bz2", ".tar.xz", ".tgz", ".tbz2", ".txz"};
    for (const auto& ext : compound_exts) {
        size_t ext_len = strlen(ext);
        if (lower.length() > ext_len && lower.rfind(ext) == lower.length() - ext_len) {
            return filename.substr(0, filename.length() - ext_len);
        }
    }

    // Strip simple extension
    auto dot_pos = filename.rfind('.');
    if (dot_pos != std::string::npos) {
        return filename.substr(0, dot_pos);
    }

    return filename;
}

static std::string get_filename(const char* url) {
    if (!url)
        return "";

    std::string path(url);
    auto query_pos = path.find('?');
    if (query_pos != std::string::npos)
        path = path.substr(0, query_pos);
    auto frag_pos = path.find('#');
    if (frag_pos != std::string::npos)
        path = path.substr(0, frag_pos);

    auto slash_pos = path.rfind('/');
    std::string filename = (slash_pos != std::string::npos) ? path.substr(slash_pos + 1) : path;
    return filename;
}

static std::string safe_filename_stem(std::string value) {
    for (char& c : value) {
        const bool alpha_num =
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alpha_num && c != '-' && c != '_' && c != '.') {
            c = '_';
        }
    }
    while (!value.empty() && (value.front() == '.' || value.front() == '_')) {
        value.erase(value.begin());
    }
    return value.empty() ? "model" : value;
}

/**
 * Check if a file extension is a known model extension.
 */
static bool is_model_extension(const char* ext) {
    if (!ext)
        return false;
    // Compare case-insensitively
    std::string lower(ext);
    for (auto& c : lower)
        c = static_cast<char>(tolower(c));

    return lower == "gguf" || lower == "onnx" || lower == "ort" || lower == "bin" ||
           lower == "mlmodelc" || lower == "mlpackage";
}

/**
 * Check if a directory exists.
 */
static bool dir_exists(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/**
 * Create directories recursively (like mkdir -p).
 */
static bool mkdir_p(const char* path) {
    if (dir_exists(path))
        return true;

    std::string s(path);
    std::string::size_type pos = 0;

    // Accept both '/' and '\\' as separators on Windows so paths like
    // "C:\foo\bar\baz" get their intermediate dirs created correctly.
#ifdef _WIN32
    const char* kSeparators = "/\\";
#else
    const char* kSeparators = "/";
#endif

    while ((pos = s.find_first_of(kSeparators, pos + 1)) != std::string::npos) {
        std::string sub = s.substr(0, pos);
        if (!sub.empty()) {
#ifdef _WIN32
            _mkdir(sub.c_str());
#else
            mkdir(sub.c_str(), 0755);
#endif
        }
    }
#ifdef _WIN32
    return _mkdir(s.c_str()) == 0 || dir_exists(path);
#else
    return mkdir(s.c_str(), 0755) == 0 || dir_exists(path);
#endif
}

/**
 * Delete a file.
 */
static void delete_file(const char* path) {
    if (path) {
        remove(path);
    }
}

#ifdef RAC_HAVE_PROTOBUF
namespace {

namespace rav1 = ::runanywhere::v1;

struct proto_plan_file {
    std::string url;
    std::string destination_path;
    std::string storage_key;
    std::string checksum_sha256;
    std::string filename;
    int64_t expected_bytes = 0;
    bool requires_extraction = false;
    bool is_resume_candidate = false;
};

struct proto_download_task {
    std::mutex mutex;
    std::condition_variable cv;
    std::string task_id;
    std::string model_id;
    std::string model_folder_path;
    std::string resume_token;
    std::vector<proto_plan_file> files;
    std::vector<int64_t> parallel_file_bytes;
    std::vector<int64_t> parallel_file_totals;
    std::vector<bool> parallel_file_done;
    rav1::DownloadProgress progress;
    std::atomic<bool> cancel_requested{false};
    bool running = false;
    bool delete_partial_on_cancel = false;
    int64_t last_partial_bytes = 0;
    int64_t last_deleted_bytes = 0;
    // The full transfer size the HTTP layer actually reported (Content-Length
    // plus any resume prefix) for a single-file download. The plan's
    // expected_bytes is a hand-maintained catalog estimate that drifts from the
    // asset; once the response header has arrived the server is the authority,
    // so the bar and the "of X" label stop contradicting the bytes on the wire.
    // Written by the progress callback, read by the worker for its terminal
    // frames. 0 = the transport has not reported a length yet.
    int64_t observed_total_bytes = 0;
    int64_t started_at_unix_ms = 0;
    bool download_telemetry_started = false;   // model.download.started emitted once
    bool download_telemetry_finished = false;  // terminal model.download.* emitted once
    // The rac_telemetry_current_run() of its start. The worker can go on after that run ended.
    uint32_t telemetry_run = 0;
    // Framework + archive structure preserved from the registry at task
    // creation so the worker can (a) extract into the canonical per-model
    // folder and (b) resolve the post-extraction nested subdirectory for
    // archives whose top-level entry is a single directory (sherpa-onnx
    // Piper TTS, Whisper STT — both ship as `<name>/<files>`).
    rac_inference_framework_t framework = RAC_FRAMEWORK_UNKNOWN;
    rac_archive_structure_t archive_structure = RAC_ARCHIVE_STRUCTURE_UNKNOWN;
    rac_model_format_t format = RAC_MODEL_FORMAT_UNKNOWN;
    // Mirrors DownloadStartRequest.update_registry_on_completion. When set,
    // the worker calls rac_model_registry_update_download_status() after the
    // download + extraction succeed so the registry observes is_downloaded
    // = true + local_path = <resolved path> without an SDK-side self-heal.
    bool update_registry_on_completion = false;
};

struct proto_service_state {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<proto_download_task>> tasks;
    std::atomic<uint64_t> next_task_id{1};
};

proto_service_state& proto_state() {
    static proto_service_state state;
    return state;
}

struct proto_progress_sink {
    std::mutex mutex;
    rac_download_proto_progress_callback_fn callback = nullptr;
    void* user_data = nullptr;
    // Progress emitted while this thread is already inside the callback.
    // rac_download_start_proto and rac_download_cancel_proto emit before they
    // return, so calling them from the callback would otherwise lock `mutex`
    // again on the same thread and deadlock. The active emit drains this queue
    // once the callback returns.
    std::deque<rav1::DownloadProgress> pending;
    // Ring of recently emitted DownloadProgress byte buffers.
    //
    // Some bindings (Flutter Dart `NativeCallable.listener`, React Native
    // NitroModules async dispatch) process the callback on a different
    // thread/isolate than the one that invoked it. A stack- or emission-
    // scoped `std::string bytes` would be freed by the time those bindings
    // finally read the pointer — producing `InvalidProtocolBufferException:
    // invalid tag (zero)` (BUG-FLT-ANDROID-001 / BUG-STREAMING-005) when the
    // decoder reads reused memory.
    //
    // Keeping the last N serializations alive guarantees each emitted pointer
    // remains valid long enough for the slowest async binding to copy it out.
    //
    // Bumped from 32 → 128. The original 32 was sized for the
    // ~64 KiB reporting interval the platform HTTP stacks use, but
    // `rac_http_download` actually emits progress on every transport-delivered
    // chunk (no time-based throttling), which on a 5 GB GGUF with 8 KiB
    // OkHttp chunks produces ~600 k events. Async bindings (Flutter Dart
    // `NativeCallable.listener`, React Native NitroModules) can lag the
    // emission thread by tens of milliseconds while decoding on a different
    // isolate; at 32 slots the ring rotated in ~5 ms, leaving a small but
    // non-zero window where the slowest binding could read freed memory.
    // 128 widens the window to ~20 ms — still O(KB) of resident memory while
    // covering steady-state async-decode latencies. (Further headroom would
    // require coalescing progress in commons.)
    static constexpr size_t kRingSize = 128;
    std::array<std::string, kRingSize> bytes_ring;
    size_t ring_index = 0;
};

proto_progress_sink& progress_sink() {
    static proto_progress_sink sink;
    return sink;
}

// Threads inside rac_download_set_progress_proto_callback, including those
// blocked waiting for an in-flight progress callback to release the sink lock.
std::atomic<int> g_progress_callback_setter_waiters{0};

// Test-only fault injection for partial sidecar removal.
std::atomic<bool> g_fail_partial_delete_for_test{false};

// Non-zero while this thread runs a progress callback with the sink mutex
// held. emit_progress queues instead of re-locking; the setter rejects
// re-entrant registration changes instead of waiting on its own thread.
thread_local int t_progress_callback_depth = 0;

struct ProgressCallbackScope {
    ProgressCallbackScope() { ++t_progress_callback_depth; }
    ~ProgressCallbackScope() { --t_progress_callback_depth; }
};

bool is_absolute_path(const std::string& path) {
    if (path.empty())
        return false;
#ifdef _WIN32
    return path.size() > 2 && path[1] == ':';
#else
    return path[0] == '/';
#endif
}

std::string join_path(const std::string& lhs, const std::string& rhs) {
    if (lhs.empty())
        return rhs;
    if (rhs.empty())
        return lhs;
    if (lhs.back() == '/' || lhs.back() == '\\')
        return lhs + rhs;
    return lhs + "/" + rhs;
}

// security-privacy-storage-network-001: descriptor-supplied path components
// (ModelFileDescriptor.relative_path / .destination_path / .filename and the
// model_id used to build per-model folders) flow from app or remote catalog
// metadata into the download writer with no inherent trust. We treat them as
// untrusted strings and reject any value that could cause the writer to
// escape the RunAnywhere model storage root.
//
// Rejection rules (applied per component):
//   - empty, ".", ".."           → traversal / no-op
//   - contains '/' or '\\'       → embedded separators (only the joiner is
//                                  allowed to introduce separators)
// Top-level rules for relative paths:
//   - empty                      → nothing to write
//   - is_absolute_path(path)     → absolute paths are policy decisions, not
//                                  data; the C++ writer must not be steered
//                                  by descriptor data into arbitrary roots.
//                                  EXCEPTION: platform-trusted mount roots
//                                  (see is_platform_trusted_absolute_prefix)
//                                  are sandboxed by the platform itself.
//
// `is_safe_model_id_component` is the strictest of the three because the
// model_id is concatenated into the per-model folder root and then used as
// a fallback filename; allowing separators or '..' lets a malicious id pivot
// the storage root before any descriptor path is even applied.
using rac::path::is_safe_path_segment;

// Whitelist platform-trusted absolute path prefixes that the C++ writer is
// allowed to honor verbatim from descriptor metadata.
//
// `/opfs/` — Emscripten OPFS mount root on Web. The browser-owned Origin
// Private File System is sandboxed: every path under `/opfs/` is rooted in
// the origin's private storage and cannot reach files outside that root.
// Path-traversal segments (`..`) are still validated separately by
// `path_has_unsafe_components` / per-segment `is_safe_path_segment` so a
// malicious `/opfs/../etc/passwd` is still rejected — the prefix check only
// gates which absolute roots are admissible at all.
bool is_platform_trusted_absolute_prefix(const std::string& path) {
#if defined(__EMSCRIPTEN__)
    return path.rfind("/opfs/", 0) == 0;
#else
    (void)path;
    return false;
#endif
}

bool is_safe_relative_descriptor_path(const std::string& path) {
    if (path.empty())
        return false;
    if (is_absolute_path(path)) {
        // Absolute paths are accepted at this segment-validation layer when
        // every component is non-empty / not "." / not ".." so traversal
        // segments embedded inside an absolute path are rejected. The
        // containment policy (must be under model_folder OR under a
        // platform-trusted mount root such as Emscripten OPFS) is enforced
        // in safe_descriptor_path_under — this function is purely a
        // per-component sanity check.
        //
        // Historical context: the previous policy treated ALL non-OPFS
        // absolute paths as a hard reject, but the trusted planner emits
        // absolute paths rooted under the per-model folder
        // (rac_download_compute_destination → rac_model_paths_get_*),
        // which means a hard reject corrupted every download on platforms
        // whose per-model folders are not under a platform-trusted prefix
        // (iOS `<App>/Documents/...`, Android `/data/user/0/...`). The
        // containment check in safe_descriptor_path_under is what gates
        // policy now; per-segment validation remains here.
        size_t start = 1;  // skip the leading '/'
        while (start <= path.size()) {
            size_t end = path.find_first_of("/\\", start);
            if (end == std::string::npos)
                end = path.size();
            if (end > start) {
                std::string component = path.substr(start, end - start);
                if (!is_safe_path_segment(component))
                    return false;
            }
            if (end == path.size())
                break;
            start = end + 1;
        }
        return true;
    }

    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find_first_of("/\\", start);
        if (end == std::string::npos)
            end = path.size();
        std::string component = path.substr(start, end - start);
        if (!is_safe_path_segment(component))
            return false;
        if (end == path.size())
            break;
        start = end + 1;
    }
    return true;
}

// Joins `model_folder` and `relative_path` using join_path, then lexically
// normalizes the result and verifies the canonical form is still rooted
// under the lexically-normalized canonical model_folder. Returns nullopt
// when the result escapes the root or the inputs fail the safety checks.
// `model_folder` is trusted (built from rac_model_paths_get_*); only
// `relative_path` is treated as untrusted.
//
// Accepts three input shapes for `relative_path`:
//   1. Relative path. Joined with model_folder; result must be lexically
//      contained under the normalized model_folder.
//   2. Absolute path under a platform-trusted mount root (e.g. Emscripten
//      `/opfs/`). Returned verbatim — the platform mount IS the sandbox.
//   3. Absolute path that is lexically contained under model_folder once
//      both are canonicalized (best-effort via fs::weakly_canonical, which
//      resolves any symlinks present and is well-defined for paths that
//      don't yet exist). This is the trusted-planner shape: the planner
//      builds destinations by joining a per-model folder (computed via
//      rac_model_paths_get_model_folder + rac_download_compute_destination)
//      onto a filename, which yields an absolute path on platforms whose
//      per-model folders live outside any platform-trusted mount prefix
//      (iOS `<App>/Documents/RunAnywhere/Models/...`, Android
//      `/data/user/0/com.<pkg>/files/RunAnywhere/Models/...`).
//
// Per-component validation in is_safe_relative_descriptor_path has already
// rejected '.' / '..' / empty / backslash-containing components.
std::optional<std::string> safe_descriptor_path_under(const std::string& model_folder,
                                                      const std::string& relative_path) {
    if (!is_safe_relative_descriptor_path(relative_path))
        return std::nullopt;

    // Platform-trusted absolute paths are not joined with model_folder —
    // the platform mount root (e.g. /opfs/) is itself a sandbox boundary.
    if (is_absolute_path(relative_path) && is_platform_trusted_absolute_prefix(relative_path)) {
        return fs::path(relative_path).lexically_normal().string();
    }

    if (model_folder.empty())
        return std::nullopt;

    // Best-effort canonicalization. fs::weakly_canonical() is the C++17
    // counterpart of POSIX realpath() that tolerates non-existent leaves;
    // both root and candidate are run through it so symlink-traversed and
    // lexical forms compare cleanly. On any std::error_code we fall back
    // to lexically_normal so a failure doesn't degrade the security check
    // into a permissive pass-through.
    auto canonicalize = [](const fs::path& in) {
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(in, ec);
        if (ec || canon.empty()) {
            return in.lexically_normal();
        }
        return canon.lexically_normal();
    };

    fs::path root = canonicalize(fs::path(model_folder));

    if (is_absolute_path(relative_path)) {
        // Absolute candidate: must be lexically contained under canonical
        // model_folder. Per-segment validation has already rejected '..'
        // segments so canonicalization can only collapse to the input or
        // deeper, never escape — but we still verify containment defensively.
        fs::path candidate = canonicalize(fs::path(relative_path));

        auto root_it = root.begin();
        auto cand_it = candidate.begin();
        for (; root_it != root.end() && cand_it != candidate.end(); ++root_it, ++cand_it) {
            if (*root_it != *cand_it)
                return std::nullopt;
        }
        if (root_it != root.end())
            return std::nullopt;

        return candidate.string();
    }

    fs::path joined = canonicalize(fs::path(model_folder) / relative_path);

    // Verify joined still has root as a prefix (lexical containment check).
    auto root_it = root.begin();
    auto joined_it = joined.begin();
    for (; root_it != root.end() && joined_it != joined.end(); ++root_it, ++joined_it) {
        if (*root_it != *joined_it)
            return std::nullopt;
    }
    if (root_it != root.end())
        return std::nullopt;

    return joined.string();
}

bool looks_like_http_url(const std::string& url) {
    return url.starts_with("http://") || url.starts_with("https://");
}

int64_t now_unix_ms() {
    return rac_get_current_time_ms();
}

std::string make_resume_token(const std::string& task_id, const std::string& model_id) {
    const std::string& identity = !task_id.empty() ? task_id : model_id;
    return identity.empty() ? std::string() : ("racdl:" + identity);
}

std::string transport_checksum_from_descriptor(const rav1::ModelFileDescriptor& file) {
    if (file.has_checksum_sha256() && !file.checksum_sha256().empty()) {
        return file.checksum_sha256();
    }
    return "";
}

rac_inference_framework_t proto_framework_to_c(rav1::InferenceFramework framework) {
    switch (framework) {
        case rav1::INFERENCE_FRAMEWORK_ONNX:
            return RAC_FRAMEWORK_ONNX;
        case rav1::INFERENCE_FRAMEWORK_LLAMA_CPP:
            return RAC_FRAMEWORK_LLAMACPP;
        case rav1::INFERENCE_FRAMEWORK_FOUNDATION_MODELS:
            return RAC_FRAMEWORK_FOUNDATION_MODELS;
        case rav1::INFERENCE_FRAMEWORK_SYSTEM_TTS:
            return RAC_FRAMEWORK_SYSTEM_TTS;
        case rav1::INFERENCE_FRAMEWORK_FLUID_AUDIO:
            return RAC_FRAMEWORK_FLUID_AUDIO;
        case rav1::INFERENCE_FRAMEWORK_BUILT_IN:
            return RAC_FRAMEWORK_BUILTIN;
        case rav1::INFERENCE_FRAMEWORK_MLX:
            return RAC_FRAMEWORK_MLX;
        case rav1::INFERENCE_FRAMEWORK_COREML:
            return RAC_FRAMEWORK_COREML;
        case rav1::INFERENCE_FRAMEWORK_SHERPA:
            return RAC_FRAMEWORK_SHERPA;
        case rav1::INFERENCE_FRAMEWORK_QHEXRT:
            return RAC_FRAMEWORK_QHEXRT;
        case rav1::INFERENCE_FRAMEWORK_NONE:
            return RAC_FRAMEWORK_NONE;
        default:
            return RAC_FRAMEWORK_UNKNOWN;
    }
}

rac_model_format_t proto_format_to_c(rav1::ModelFormat format) {
    const int value = static_cast<int>(format);
    return rav1::ModelFormat_IsValid(value) ? static_cast<rac_model_format_t>(value)
                                            : RAC_MODEL_FORMAT_UNKNOWN;
}

std::string http_status_message(rac_http_download_status_t status, int32_t http_status) {
    switch (status) {
        case RAC_HTTP_DL_OK:
            return "";
        case RAC_HTTP_DL_NETWORK_ERROR:
            return "network error";
        case RAC_HTTP_DL_FILE_ERROR:
            return "file error";
        case RAC_HTTP_DL_INSUFFICIENT_STORAGE:
            return "insufficient storage";
        case RAC_HTTP_DL_INVALID_URL:
            return "invalid URL";
        case RAC_HTTP_DL_CHECKSUM_FAILED:
            return "checksum verification failed";
        case RAC_HTTP_DL_CANCELLED:
            return "download cancelled";
        case RAC_HTTP_DL_SERVER_ERROR:
            // Surface auth failures distinctly from generic 5xx/4xx so users
            // see the actionable cause instead of "server error". 401/403 on a
            // model download is almost always a missing/expired Hugging Face
            // token or a private/gated repo the account can't reach.
            if (http_status == 401 || http_status == 403) {
                return "authentication failed (HTTP " + std::to_string(http_status) +
                       ") — check your Hugging Face token / repo access";
            }
            return "server error: HTTP " + std::to_string(http_status);
        case RAC_HTTP_DL_TIMEOUT:
            return "download timed out";
        case RAC_HTTP_DL_NETWORK_UNAVAILABLE:
            return "network unavailable";
        case RAC_HTTP_DL_DNS_ERROR:
            return "DNS error";
        case RAC_HTTP_DL_SSL_ERROR:
            return "SSL error";
        default:
            return "download failed";
    }
}

rac_result_t serialize_proto_to_buffer(const ::google::protobuf::MessageLite& message,
                                       rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    std::string bytes;
    if (!message.SerializeToString(&bytes)) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_INTERNAL,
                                          "failed to serialize proto result");
    }
    return rac_proto_buffer_copy(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                                 out_result);
}

rac_result_t parse_failure(rac_proto_buffer_t* out_result, const char* message) {
    if (out_result) {
        rac_proto_buffer_set_error(out_result, RAC_ERROR_INVALID_ARGUMENT, message);
    }
    return RAC_ERROR_INVALID_ARGUMENT;
}

void copy_file_descriptor_plan(const rav1::ModelFileDescriptor& input,
                               rav1::DownloadFilePlan* output) {
    if (!output) {
        return;
    }
    *output->mutable_file() = input;
}

std::shared_ptr<proto_download_task> find_task(const std::string& task_id,
                                               const std::string& model_id,
                                               const std::string& resume_token = "") {
    std::lock_guard<std::mutex> lock(proto_state().mutex);
    if (!task_id.empty()) {
        auto it = proto_state().tasks.find(task_id);
        if (it != proto_state().tasks.end()) {
            return it->second;
        }
    }
    if (!resume_token.empty()) {
        for (auto& pair : proto_state().tasks) {
            if (pair.second && pair.second->resume_token == resume_token) {
                return pair.second;
            }
        }
    }
    if (!model_id.empty()) {
        // When looking up by model_id only, prefer non-terminal
        // (active) tasks over terminal ones. `proto_state().tasks` is sorted
        // by task_id, so the older (likely terminal) entry would be returned
        // first if we did a single-pass scan — cancel(model_id=X) and
        // pollProgress(model_id=X) would then act on the stale task instead
        // of the running one. Two-pass: first scan returns any active match;
        // second pass falls back to any terminal match (preserves the
        // historical behaviour for callers that legitimately look up a
        // completed task by model id).
        for (auto& pair : proto_state().tasks) {
            if (!pair.second || pair.second->model_id != model_id) {
                continue;
            }
            std::lock_guard<std::mutex> tlock(pair.second->mutex);
            const auto state = pair.second->progress.state();
            const bool active = state == rav1::DOWNLOAD_STATE_PENDING ||
                                state == rav1::DOWNLOAD_STATE_DOWNLOADING ||
                                state == rav1::DOWNLOAD_STATE_EXTRACTING ||
                                state == rav1::DOWNLOAD_STATE_RESUMING;
            if (active) {
                return pair.second;
            }
        }
        for (auto& pair : proto_state().tasks) {
            if (pair.second && pair.second->model_id == model_id) {
                return pair.second;
            }
        }
    }
    return nullptr;
}

void emit_progress(const std::shared_ptr<proto_download_task>& task) {
    if (!task) {
        return;
    }

    auto& sink = progress_sink();
    if (t_progress_callback_depth > 0) {
        // The active callback on this thread already owns sink.mutex, so the
        // queue is only touched by that thread until it drains.
        rav1::DownloadProgress progress;
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            progress = task->progress;
        }
        sink.pending.push_back(std::move(progress));
        return;
    }

    // Serialize into a persistent ring slot so the pointer passed to the
    // async SDK binding (Flutter Dart `NativeCallable.listener`, React
    // Native NitroModules) remains valid until enough subsequent emissions
    // rotate the slot. This prevents `InvalidProtocolBufferException:
    // invalid tag (zero)` caused by the binding reading freed memory after
    // the emission returns.
    std::lock_guard<std::mutex> lock(sink.mutex);
    if (!sink.callback) {
        return;
    }
    // Snapshot after taking the sink lock so a thread that waited behind an
    // in-flight callback cannot deliver a state older than events that callback
    // queued while it held the lock.
    rav1::DownloadProgress progress;
    {
        std::lock_guard<std::mutex> task_lock(task->mutex);
        progress = task->progress;
    }
    const auto deliver = [&sink](const rav1::DownloadProgress& update) {
        std::string& slot = sink.bytes_ring[sink.ring_index];
        sink.ring_index = (sink.ring_index + 1) % proto_progress_sink::kRingSize;
        if (!update.SerializeToString(&slot)) {
            return;
        }
        ProgressCallbackScope scope;
        sink.callback(reinterpret_cast<const uint8_t*>(slot.data()), slot.size(), sink.user_data);
    };
    deliver(progress);
    while (!sink.pending.empty()) {
        rav1::DownloadProgress queued = std::move(sink.pending.front());
        sink.pending.pop_front();
        deliver(queued);
    }
}

int64_t file_size_or_zero(const std::string& path) {
    std::error_code ec;
    if (path.empty() || !fs::exists(path, ec)) {
        return 0;
    }
    auto size = fs::file_size(path, ec);
    if (ec) {
        return 0;
    }
    return static_cast<int64_t>(size);
}

// In-flight partials are written by rac_http_download to "<final>.part" and
// atomically renamed to "<final>" only after checksum/size validation. The
// suffix is shared with the folder deleter (which reclaims the sidecar) and the
// registry rescan (which must not mistake it for a finished artifact), so it has
// exactly one definition in partial_download_internal.h.
std::string part_path_for(const std::string& final_path) {
    return final_path.empty() ? final_path
                              : final_path + std::string(rac::download::kPartialSuffix);
}

// Size of the in-flight partial for a planned file — the ".part" sidecar the
// writer streams into before its finalize rename. Used for resume-offset
// computation, cancel-partial reporting, and free-space accounting so the
// orchestrator observes the bytes actually on disk mid-transfer.
int64_t partial_size_or_zero(const std::string& final_path) {
    return file_size_or_zero(part_path_for(final_path));
}

std::string sidecar_identity_for(const std::string& final_path) {
    const std::string part_path = part_path_for(final_path);
    if (part_path.empty()) {
        return part_path;
    }
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(fs::path(part_path), ec);
    return ec ? part_path : canonical.string();
}

int64_t delete_partial_file(const std::string& path) {
    if (g_fail_partial_delete_for_test.load(std::memory_order_acquire)) {
        return 0;
    }
    int64_t bytes = file_size_or_zero(path);
    std::error_code ec;
    fs::remove(path, ec);
    return ec ? 0 : bytes;
}

bool task_is_active_for_sidecars(const std::shared_ptr<proto_download_task>& task) {
    if (!task) {
        return false;
    }
    std::lock_guard<std::mutex> lock(task->mutex);
    const auto state = task->progress.state();
    return task->running || state == rav1::DOWNLOAD_STATE_PENDING ||
           state == rav1::DOWNLOAD_STATE_DOWNLOADING ||
           state == rav1::DOWNLOAD_STATE_EXTRACTING ||
           state == rav1::DOWNLOAD_STATE_RESUMING;
}

// Delete every planned ".part" sidecar after a cancellation requested removal.
// A restarted task may own the same sidecar, so skip paths another active task
// is writing. Hold the task registry lock through deletion so a new task cannot
// claim a sidecar between the ownership check and the removal.
int64_t delete_planned_partials(const std::shared_ptr<proto_download_task>& task,
                                bool delete_partial, size_t tracked_index = SIZE_MAX,
                                int64_t* tracked_deleted = nullptr) {
    if (tracked_deleted) {
        *tracked_deleted = 0;
    }
    if (!delete_partial || !task) {
        return 0;
    }
    std::lock_guard<std::mutex> registry_lock(proto_state().mutex);
    std::set<std::string> owned_by_other_tasks;
    for (const auto& entry : proto_state().tasks) {
        const auto& other = entry.second;
        if (!other || other.get() == task.get() || !task_is_active_for_sidecars(other)) {
            continue;
        }
        for (const auto& file : other->files) {
            owned_by_other_tasks.insert(sidecar_identity_for(file.destination_path));
        }
    }
    int64_t deleted = 0;
    for (size_t i = 0; i < task->files.size(); ++i) {
        const auto& file = task->files[i];
        const std::string part_path = part_path_for(file.destination_path);
        if (owned_by_other_tasks.count(sidecar_identity_for(file.destination_path)) != 0) {
            continue;
        }
        const int64_t removed = delete_partial_file(part_path);
        deleted += removed;
        if (tracked_deleted && i == tracked_index) {
            *tracked_deleted = removed;
        }
    }
    return deleted;
}

void mark_task_stopped(const std::shared_ptr<proto_download_task>& task) {
    if (!task) {
        return;
    }
    // Snapshot the terminal state under the lock; emit telemetry after releasing
    // it (the emit feeds the event bus / telemetry sink, never the task mutex).
    rav1::DownloadState final_state = rav1::DOWNLOAD_STATE_UNSPECIFIED;
    std::string model_id;
    std::string error_message;
    int64_t bytes = 0;
    double duration_ms = 0.0;
    bool emit_terminal = false;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->running = false;
        final_state = task->progress.state();
        if (!task->download_telemetry_finished && (final_state == rav1::DOWNLOAD_STATE_COMPLETED ||
                                                   final_state == rav1::DOWNLOAD_STATE_FAILED ||
                                                   final_state == rav1::DOWNLOAD_STATE_CANCELLED)) {
            task->download_telemetry_finished = true;
            emit_terminal = true;
            model_id = task->model_id;
            error_message = task->progress.error().message();
            bytes = task->progress.bytes_downloaded();
            if (task->started_at_unix_ms > 0) {
                duration_ms = static_cast<double>(now_unix_ms() - task->started_at_unix_ms);
            }
        }
    }
    task->cv.notify_all();
    if (emit_terminal) {
        switch (final_state) {
            case rav1::DOWNLOAD_STATE_COMPLETED:
                rac::events::emit_model_download_completed(model_id.c_str(), bytes, duration_ms,
                                                           nullptr, task->telemetry_run);
                break;
            case rav1::DOWNLOAD_STATE_FAILED:
                rac::events::emit_model_download_failed(
                    model_id.c_str(), RAC_ERROR_DOWNLOAD_FAILED,
                    error_message.empty() ? "download failed" : error_message.c_str(),
                    task->telemetry_run);
                break;
            case rav1::DOWNLOAD_STATE_CANCELLED:
                rac::events::emit_model_download_cancelled(model_id.c_str(), task->telemetry_run);
                break;
            default:
                break;
        }
    }
}

// `overall_override` (>= 0) lets a caller supply the whole-download fraction
// directly, for the case where it cannot be derived from bytes. Multi-file
// bundles without per-file sizes (total_bytes is then a single file's length,
// not the plan total) would otherwise mix a cumulative numerator with a
// single-file denominator and pin overall_progress to ~100% after the first
// (tiny) file. Callers pass a monotonic file-count fraction instead. Default
// (-1) keeps the byte-derived behavior for single-file / known-total plans.
void set_task_progress(const std::shared_ptr<proto_download_task>& task, rav1::DownloadState state,
                       int64_t bytes_downloaded, int64_t total_bytes,
                       int32_t file_index, const std::string& storage_key,
                       const std::string& local_path, const std::string& error_message,
                       float overall_override = -1.0f) {
    if (!task) {
        return;
    }
    std::lock_guard<std::mutex> lock(task->mutex);
    rav1::DownloadProgress* progress = &task->progress;
    int64_t now_ms = now_unix_ms();
    if (task->started_at_unix_ms <= 0) {
        task->started_at_unix_ms = now_ms;
    }
    progress->set_model_id(task->model_id);
    progress->set_task_id(task->task_id);
    progress->set_state(state);
    progress->set_bytes_downloaded(bytes_downloaded);
    progress->set_total_bytes(total_bytes);
    progress->set_current_file_index(file_index);
    progress->set_total_files(static_cast<int32_t>(task->files.size()));
    progress->set_storage_key(storage_key);
    progress->set_started_at_unix_ms(task->started_at_unix_ms);
    progress->set_updated_at_unix_ms(now_ms);
    if (file_index >= 0 && static_cast<size_t>(file_index) < task->files.size()) {
        progress->set_current_file_name(task->files[static_cast<size_t>(file_index)].filename);
    }
    if (!local_path.empty()) {
        progress->set_local_path(local_path);
    }
    if (!error_message.empty()) {
        rac::foundation::populate_sdk_error(progress->mutable_error(), RAC_ERROR_DOWNLOAD_FAILED);
        progress->mutable_error()->set_message(error_message);
    } else {
        progress->clear_error();
    }

    float stage_progress = 0.0f;
    if (total_bytes > 0) {
        stage_progress = static_cast<float>(std::min<double>(
            1.0, static_cast<double>(bytes_downloaded) / static_cast<double>(total_bytes)));
    } else if (state == rav1::DOWNLOAD_STATE_COMPLETED) {
        stage_progress = 1.0f;
    }
    progress->set_stage_progress(stage_progress);
    float overall_progress;
    if (state == rav1::DOWNLOAD_STATE_COMPLETED) {
        overall_progress = 1.0f;
    } else if (overall_override >= 0.0f) {
        overall_progress = std::min(1.0f, std::max(0.0f, overall_override));
    } else {
        overall_progress = stage_progress;
    }
    progress->set_overall_progress(overall_progress);
    int64_t elapsed_ms = now_ms - task->started_at_unix_ms;
    if (elapsed_ms > 0 && bytes_downloaded > 0) {
        float speed = static_cast<float>(static_cast<double>(bytes_downloaded) /
                                         (static_cast<double>(elapsed_ms) / 1000.0));
        progress->set_bytes_per_second(speed);
        if (total_bytes > bytes_downloaded && speed > 0.0f) {
            progress->set_eta_seconds(
                static_cast<int64_t>(static_cast<double>(total_bytes - bytes_downloaded) / speed));
        } else {
            progress->clear_eta_seconds();
        }
    } else {
        progress->set_bytes_per_second(0.0f);
        progress->clear_eta_seconds();
    }
}

struct proto_download_callback_ctx {
    std::shared_ptr<proto_download_task> task;
    int file_index = 0;
    int64_t completed_before_file = 0;
    int64_t total_expected = 0;
    std::string storage_key;
    std::string destination_path;
    bool aggregate_parallel_files = false;
    std::atomic<bool>* abort_requested = nullptr;
    // Progress-emit throttle. The writer invokes the callback on every
    // transport-delivered chunk (thousands per GB), and each emit serializes a
    // proto and crosses the JNI/FFI boundary into the SDK binding. Cancellation
    // is still checked on EVERY chunk (cheap atomic loads), but the expensive
    // set_task_progress + emit_progress is coalesced to at most one per
    // ~kProgressEmitIntervalMs or per kProgressEmitByteDelta of new bytes.
    int64_t last_emit_ms = 0;
    int64_t last_emit_bytes = 0;
};

// Progress-emit throttle bounds (see proto_download_callback_ctx). ~200 ms keeps
// the UI responsive without flooding; a 1 MiB byte-delta guarantees emits on
// fast links where 200 ms would otherwise batch many megabytes.
constexpr int64_t kProgressEmitIntervalMs = 200;
constexpr int64_t kProgressEmitByteDelta = 1LL * 1024 * 1024;

// Decide whether this chunk should drive a (relatively expensive) progress
// emit. `force` bypasses the throttle for terminal frames. Updates the ctx's
// last-emit watermarks when it returns true.
bool should_emit_progress(proto_download_callback_ctx* ctx, int64_t downloaded_bytes, bool force) {
    int64_t now_ms = now_unix_ms();
    if (force || ctx->last_emit_ms == 0 ||
        (now_ms - ctx->last_emit_ms) >= kProgressEmitIntervalMs ||
        (downloaded_bytes - ctx->last_emit_bytes) >= kProgressEmitByteDelta) {
        ctx->last_emit_ms = now_ms;
        ctx->last_emit_bytes = downloaded_bytes;
        return true;
    }
    return false;
}

struct parallel_progress_snapshot {
    int64_t bytes_downloaded = 0;
    int64_t total_bytes = 0;
    float overall_override = -1.0f;
};

parallel_progress_snapshot
update_parallel_progress(const std::shared_ptr<proto_download_task>& task, size_t file_index,
                         int64_t bytes_written, int64_t total_bytes, int64_t total_expected,
                         bool mark_done) {
    parallel_progress_snapshot snapshot;
    if (!task) {
        return snapshot;
    }

    std::lock_guard<std::mutex> lock(task->mutex);
    const size_t file_count = task->files.size();
    if (task->parallel_file_bytes.size() != file_count) {
        task->parallel_file_bytes.assign(file_count, 0);
    }
    if (task->parallel_file_totals.size() != file_count) {
        task->parallel_file_totals.assign(file_count, 0);
    }
    if (task->parallel_file_done.size() != file_count) {
        task->parallel_file_done.assign(file_count, false);
    }
    if (file_index < file_count) {
        task->parallel_file_bytes[file_index] = std::max<int64_t>(bytes_written, 0);
        if (total_bytes > 0) {
            task->parallel_file_totals[file_index] = total_bytes;
        } else if (task->files[file_index].expected_bytes > 0) {
            task->parallel_file_totals[file_index] = task->files[file_index].expected_bytes;
        }
        if (mark_done) {
            task->parallel_file_done[file_index] = true;
        }
    }

    double file_fraction_sum = 0.0;
    int64_t known_total_sum = 0;
    for (size_t i = 0; i < file_count; ++i) {
        snapshot.bytes_downloaded += std::max<int64_t>(task->parallel_file_bytes[i], 0);
        known_total_sum += std::max<int64_t>(task->parallel_file_totals[i], 0);
        if (task->parallel_file_done[i]) {
            file_fraction_sum += 1.0;
        } else if (task->parallel_file_totals[i] > 0) {
            file_fraction_sum += std::min(
                1.0, static_cast<double>(std::max<int64_t>(task->parallel_file_bytes[i], 0)) /
                         static_cast<double>(task->parallel_file_totals[i]));
        }
    }
    snapshot.total_bytes = total_expected > 0 ? total_expected : known_total_sum;
    if (total_expected <= 0 && file_count > 0) {
        snapshot.overall_override =
            static_cast<float>(std::min(1.0, file_fraction_sum / static_cast<double>(file_count)));
    }
    task->last_partial_bytes = snapshot.bytes_downloaded;
    return snapshot;
}

rac_bool_t proto_http_progress(uint64_t bytes_written, uint64_t total_bytes, void* user_data) {
    auto* ctx = static_cast<proto_download_callback_ctx*>(user_data);
    if (!ctx || !ctx->task) {
        return RAC_TRUE;
    }
    if (ctx->task->cancel_requested.load() ||
        (ctx->abort_requested && ctx->abort_requested->load())) {
        return RAC_FALSE;
    }

    if (ctx->aggregate_parallel_files) {
        // Keep the in-memory parallel accounting current on every chunk (cheap,
        // in-process); only the serialize + cross-boundary emit is throttled.
        parallel_progress_snapshot snapshot =
            update_parallel_progress(ctx->task, static_cast<size_t>(std::max(ctx->file_index, 0)),
                                     static_cast<int64_t>(bytes_written),
                                     static_cast<int64_t>(total_bytes), ctx->total_expected, false);
        if (should_emit_progress(ctx, snapshot.bytes_downloaded, false)) {
            set_task_progress(ctx->task, rav1::DOWNLOAD_STATE_DOWNLOADING,
                              snapshot.bytes_downloaded,
                              snapshot.total_bytes, ctx->file_index, ctx->storage_key, "", "",
                              snapshot.overall_override);
            emit_progress(ctx->task);
        }
        return RAC_TRUE;
    }

    // A single-file transfer has exactly one authority on its size: the response
    // the server is streaming right now. The catalog's expected_bytes is only a
    // pre-flight estimate, and when it drifts the UI contradicts itself — a
    // 620.2 MB asset drew "11.3 MB of 572.2 MB" long after the header landed.
    // Adopt the transport's length as soon as it reports one. (The multi-file
    // aggregate keeps total_expected: per-file Content-Lengths arrive piecemeal,
    // so a plan-wide total cannot be rebuilt from the file in flight.)
    if (total_bytes > 0 && ctx->task->files.size() == 1 &&
        static_cast<int64_t>(total_bytes) != ctx->total_expected) {
        ctx->total_expected = static_cast<int64_t>(total_bytes);
        std::lock_guard<std::mutex> lock(ctx->task->mutex);
        ctx->task->observed_total_bytes = ctx->total_expected;
    }

    int64_t total = ctx->total_expected > 0
                        ? ctx->total_expected
                        : (total_bytes > 0 ? static_cast<int64_t>(total_bytes) : 0);
    int64_t downloaded = ctx->completed_before_file + static_cast<int64_t>(bytes_written);

    {
        std::lock_guard<std::mutex> lock(ctx->task->mutex);
        ctx->task->last_partial_bytes = downloaded;
    }
    // Coalesce the expensive emit; last_partial_bytes above is still updated on
    // every chunk so a concurrent progress poll sees fresh bytes. The final
    // 100% frame (the writer's post-completion callback where downloaded ==
    // total) is force-emitted so listeners always see the completion tick even
    // if the throttle just fired.
    const bool completion_frame = total > 0 && downloaded >= total;
    if (!should_emit_progress(ctx, downloaded, completion_frame)) {
        return RAC_TRUE;
    }
    // For multi-file bundles whose per-file sizes are unknown (total_expected
    // == 0, e.g. HuggingFace NPU bundles), derive a monotonic overall fraction
    // from file count + current file's own fraction, so the bar doesn't pin to
    // 100% after the first (tiny manifest) file.
    float overall_override = -1.0f;
    const size_t num_files = ctx->task->files.size();
    if (ctx->total_expected <= 0 && num_files > 1) {
        double file_fraction = total_bytes > 0 ? std::min(1.0, static_cast<double>(bytes_written) /
                                                                   static_cast<double>(total_bytes))
                                               : 0.0;
        overall_override =
            static_cast<float>((static_cast<double>(ctx->file_index) + file_fraction) /
                               static_cast<double>(num_files));
    }
    set_task_progress(ctx->task, rav1::DOWNLOAD_STATE_DOWNLOADING,
                      downloaded, total, ctx->file_index, ctx->storage_key, "", "",
                      overall_override);
    emit_progress(ctx->task);
    return RAC_TRUE;
}

int64_t plan_total_expected(const std::vector<proto_plan_file>& files) {
    int64_t total = 0;
    for (const auto& file : files) {
        if (file.expected_bytes <= 0) {
            return 0;
        }
        total += file.expected_bytes;
    }
    return total;
}

bool validate_resume_offset(const proto_plan_file& file, int64_t requested_resume_from,
                            bool require_exact_size, int64_t* out_actual_size,
                            std::string* out_error) {
    // Partial bytes live in the ".part" sidecar until the writer's finalize
    // rename, so resume offsets validate against it, not the final path.
    int64_t actual_size = partial_size_or_zero(file.destination_path);
    if (out_actual_size) {
        *out_actual_size = actual_size;
    }

    if (requested_resume_from <= 0) {
        return true;
    }
    if (actual_size <= 0) {
        if (out_error) {
            *out_error = "cannot resume without partial bytes";
        }
        return false;
    }
    if (file.expected_bytes > 0 && requested_resume_from > file.expected_bytes) {
        if (out_error) {
            *out_error = "resume offset exceeds expected byte count";
        }
        return false;
    }
    if (actual_size < requested_resume_from) {
        if (out_error) {
            *out_error = "partial file is smaller than requested resume offset";
        }
        return false;
    }
    if (require_exact_size && actual_size != requested_resume_from) {
        if (out_error) {
            *out_error = "partial byte count changed before resume";
        }
        return false;
    }
    return true;
}

// Bounded resume-retry loop for transient network drops, shared by the
// sequential (process_plan_file) and parallel (run_parallel_direct_download_worker)
// download paths so their retry policy can never diverge. Screen-off / doze on
// Android tears down the socket mid-transfer; OkHttp surfaces that as
// RAC_HTTP_DL_NETWORK_ERROR/TIMEOUT. Rather than failing the whole download,
// re-invoke the stream from the bytes already on disk (the writer keeps them in
// "<dest>.part") with exponential backoff. Only genuinely transient statuses
// retry — server 4xx/5xx, checksum failures, invalid URLs, and cancellation are
// terminal and fall straight through. Both task->cancel_requested and the
// callback ctx's abort flag (set by a sibling parallel part's terminal failure;
// nullptr in the sequential path) are honored between attempts.
//
// `dest_path` is the final path whose ".part" sidecar the writer streams into;
// `base_resume_from` is the initial resume offset (the sequential path passes
// its planner-computed file_resume_from, the parallel path passes 0). On each
// retry the offset is recomputed from the ".part" size so the completed prefix
// is never re-downloaded. `req.resume_from_byte` is set for attempt 0 by the
// caller and re-set here for later attempts; `req` is mutated in place.
rac_http_download_status_t execute_stream_with_retry(rac_http_download_request_t& req,
                                                     proto_download_callback_ctx& cb_ctx,
                                                     const std::string& dest_path,
                                                     uint64_t base_resume_from, size_t i,
                                                     int32_t* out_http_status) {
    const auto& task = cb_ctx.task;
    const std::atomic<bool>* abort = cb_ctx.abort_requested;
    auto stop_requested = [&]() {
        return task->cancel_requested.load() || (abort && abort->load());
    };

    int32_t http_status = 0;
    rac_http_download_status_t status = RAC_HTTP_DL_UNKNOWN;
    constexpr int kMaxAttempts = 4;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (stop_requested()) {
            status = RAC_HTTP_DL_CANCELLED;
            break;
        }
        // On a retry, resume from whatever the writer has flushed to the
        // ".part" sidecar so we never re-download the completed prefix.
        if (attempt > 0) {
            int64_t on_disk = partial_size_or_zero(dest_path);
            req.resume_from_byte = on_disk > 0 ? static_cast<uint64_t>(on_disk) : base_resume_from;
        }
        http_status = 0;
        status = rac::http::execute_stream(req, proto_http_progress, &cb_ctx, &http_status);

        const bool transient = status == RAC_HTTP_DL_NETWORK_ERROR || status == RAC_HTTP_DL_TIMEOUT;
        if (!transient || stop_requested()) {
            break;
        }
        if (attempt + 1 < kMaxAttempts) {
            // Exponential backoff: 500ms, 1s, 2s. Poll cancel/abort while waiting
            // so teardown is still responsive.
            int backoff_ms = 500 << attempt;
            RAC_LOG_WARNING(LOG_TAG,
                            "Transient download error (status=%d) for file %zu; retry %d/%d "
                            "in %d ms (resume from %lld bytes)",
                            static_cast<int>(status), i, attempt + 1, kMaxAttempts - 1, backoff_ms,
                            static_cast<long long>(partial_size_or_zero(dest_path)));
            const int step_ms = 50;
            for (int waited = 0; waited < backoff_ms; waited += step_ms) {
                if (stop_requested()) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
            }
        }
    }

    if (out_http_status) {
        *out_http_status = http_status;
    }
    return status;
}

// Result of processing one planned file. STOP means a terminal
// (CANCELLED/FAILED) progress event was already emitted and the worker should
// return; CONTINUE means proceed to the next file.
enum class plan_file_step { CONTINUE, STOP };

// Download (and optionally extract) one planned file. On cancel / HTTP failure
// / extraction failure it emits the terminal progress event, stops the task and
// returns STOP. On success it sets `final_path` for this file and advances
// `completed_before_file`, returning CONTINUE.
//
// `total_expected` is in/out: for a single-file plan the transport's own
// Content-Length supersedes the catalog estimate mid-transfer (see
// proto_http_progress), and the terminal frames this function emits have to
// quote the same total the progress frames just did.
plan_file_step process_plan_file(const std::shared_ptr<proto_download_task>& task,
                                 const proto_plan_file& file, size_t i, int64_t& total_expected,
                                 uint64_t file_resume_from, int64_t& completed_before_file,
                                 std::string& final_path) {
    // Mirrors total_expected for this file: for a single-file plan the two are
    // the same number, so an adopted transport length has to move both or the
    // extraction frame would quote the stale catalog size.
    int64_t file_expected = file.expected_bytes;
    // Ensure the file's parent directory exists. Most bundles write straight
    // into the per-model folder (already created), but a descriptor may carry a
    // multi-segment subpath (e.g. VLM host-weight fixtures under "vlm/…") whose
    // intermediate directory the HTTP writer will not create on its own.
    {
        fs::path dest_path(file.destination_path);
        if (dest_path.has_parent_path())
            mkdir_p(dest_path.parent_path().string().c_str());
    }

    // A previous attempt may already have landed this file completely (e.g. a
    // size-guard refusal caused by a stale catalog size estimate, or a re-pull
    // after an interrupted finalize). Re-fetching would resume from EOF and
    // draw HTTP 416 from range-aware servers, failing a download whose bytes
    // are already correct. When the on-disk size matches the plan's expected
    // size exactly, skip the network and fall through to extraction/finalize.
    const int64_t existing_final_bytes = file_size_or_zero(file.destination_path);
    const bool already_complete =
        file.expected_bytes > 0 && existing_final_bytes == file.expected_bytes;
    if (already_complete) {
        RAC_LOG_INFO(LOG_TAG,
                     "File %zu (%s) already complete on disk (%lld bytes) — skipping fetch", i,
                     file.storage_key.c_str(), static_cast<long long>(existing_final_bytes));
    }

    // Runtime free-space safety net. The planner gate runs once up front, but
    // free space can shrink between this file's planning and execution.
    if (file.expected_bytes > 0) {
        const int64_t bytes_already_on_disk =
            already_complete ? std::min(existing_final_bytes, file.expected_bytes)
                             : static_cast<int64_t>(file_resume_from);
        const int64_t still_needed = file.expected_bytes - bytes_already_on_disk;
        if (still_needed > 0) {
            int64_t available = filesystem_available_bytes(file.destination_path);
            const int64_t margin = 32LL * 1024 * 1024;  // 32 MiB headroom
            if (available >= 0 && available < still_needed + margin) {
                std::string error =
                    "Not enough storage to finish downloading this model: " + file.filename +
                    " needs about " + human_size(still_needed) + " more but only " +
                    human_size(available) + " is free. Free up space and try again.";
                int64_t partial =
                    completed_before_file + partial_size_or_zero(file.destination_path);
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    task->last_partial_bytes = partial;
                }
                set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                                  partial, total_expected,
                                  static_cast<int32_t>(i), file.storage_key, "", error);
                mark_task_stopped(task);
                emit_progress(task);
                return plan_file_step::STOP;
            }
        }
    }

    if (!already_complete) {
        proto_download_callback_ctx cb_ctx;
        cb_ctx.task = task;
        cb_ctx.file_index = static_cast<int>(i);
        cb_ctx.completed_before_file = completed_before_file;
        cb_ctx.total_expected = total_expected;
        cb_ctx.storage_key = file.storage_key;
        cb_ctx.destination_path = file.destination_path;

        rac_http_download_request_t req{};
        req.url = file.url.c_str();
        req.destination_path = file.destination_path.c_str();
        req.timeout_ms = 0;
        req.follow_redirects = RAC_TRUE;
        req.resume_from_byte = file_resume_from;
        req.expected_sha256_hex =
            file.checksum_sha256.empty() ? nullptr : file.checksum_sha256.c_str();

        // Bounded resume-retry loop for transient network drops (shared with the
        // parallel worker). cb_ctx.abort_requested is nullptr here, so only
        // cancel_requested gates the retries.
        int32_t http_status = 0;
        rac_http_download_status_t status = execute_stream_with_retry(
            req, cb_ctx, file.destination_path, file_resume_from, i, &http_status);

        // Pick up a length the transport reported mid-transfer, before any
        // terminal frame below quotes a total (cancel / failure / extraction /
        // completion all read total_expected).
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            if (task->observed_total_bytes > 0) {
                total_expected = task->observed_total_bytes;
                file_expected = task->observed_total_bytes;
            }
        }

        if (task->cancel_requested.load() || status == RAC_HTTP_DL_CANCELLED) {
            bool delete_partial = false;
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                delete_partial = task->delete_partial_on_cancel;
            }
            const int64_t deleted = delete_planned_partials(task, delete_partial);
            // Measure what remains after the deletion attempt. A failed removal keeps the bytes.
            const int64_t file_partial = partial_size_or_zero(file.destination_path);
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->last_deleted_bytes = deleted;
                task->last_partial_bytes = completed_before_file + file_partial;
            }
            set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                              completed_before_file + file_partial, total_expected,
                              static_cast<int32_t>(i), file.storage_key, "", "download cancelled");
            mark_task_stopped(task);
            emit_progress(task);
            return plan_file_step::STOP;
        }

        if (status != RAC_HTTP_DL_OK) {
            std::string error = http_status_message(status, http_status);
            int64_t partial = completed_before_file + partial_size_or_zero(file.destination_path);
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->last_partial_bytes = partial;
            }
            set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                              partial, total_expected, static_cast<int32_t>(i), file.storage_key,
                              "", error);
            mark_task_stopped(task);
            emit_progress(task);
            return plan_file_step::STOP;
        }
    }

    if (file.requires_extraction) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_EXTRACTING,
                          total_expected > 0 ? completed_before_file + file_expected : 0,
                          total_expected, static_cast<int32_t>(i), file.storage_key, "", "");
        emit_progress(task);

        // Ensure the per-model folder exists. When `rac_download_start_proto`
        // resolved `model_folder_path` via `rac_model_paths_get_model_folder`
        // (archive flow) the folder does not exist yet — libarchive's native
        // extractor silently degrades if the output directory is missing.
        mkdir_p(task->model_folder_path.c_str());

        rac_extraction_result_t extraction_result{};
        rac_result_t extract_rc = rac_extract_archive_native(
            file.destination_path.c_str(), task->model_folder_path.c_str(), nullptr, nullptr,
            nullptr, &extraction_result);
        if (extract_rc != RAC_SUCCESS) {
            // Drop the unreadable archive so the next retry re-downloads
            // instead of re-opening a corrupt OPFS/MEMFS stub.
            delete_file(file.destination_path.c_str());
            set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                              total_expected > 0 ? completed_before_file + file_expected : 0,
                              total_expected, static_cast<int32_t>(i), file.storage_key, "",
                              "archive extraction failed");
            mark_task_stopped(task);
            emit_progress(task);
            return plan_file_step::STOP;
        }

        delete_file(file.destination_path.c_str());

        // Sherpa-ONNX archives (Piper TTS VITS, Whisper STT) ship as
        // `<name>/<files>` — a single top-level nested directory. When
        // we extract into `Models/Sherpa/<model_id>/` we therefore end
        // up with `Models/Sherpa/<model_id>/<nested>/<files>`. Collapse
        // to the nested path so the backend's `load_model()` sees the
        // directory that actually contains `model.onnx`/`tokens.txt`/
        // `espeak-ng-data/`.
        char resolved_path[4096];
        rac_result_t find_rc = rac_find_model_path_after_extraction(
            task->model_folder_path.c_str(), task->archive_structure, task->framework, task->format,
            resolved_path, sizeof(resolved_path));
        if (find_rc == RAC_SUCCESS && resolved_path[0] != '\0') {
            final_path = resolved_path;
        } else {
            final_path = task->model_folder_path;
        }
    } else {
        final_path = file.destination_path;
    }

    if (total_expected > 0) {
        completed_before_file += std::max<int64_t>(file_expected, 0);
    } else {
        completed_before_file += file_size_or_zero(final_path);
    }
    return plan_file_step::CONTINUE;
}

// Post-finalize size guard.
//
// The per-file HTTP runner already enforces a strict body-validation gate
// for tiny error-stub responses (in rac_http_download.cpp), but a download
// orchestration can still finish with a file that is structurally smaller than
// the expected payload — e.g. when the server streams 200 with a short body
// that doesn't match the descriptor's expected_bytes, or when an extraction
// step silently produces a smaller artifact than the archive headers claimed.
// Before registering `is_downloaded = true`, verify each file's on-disk size
// against the descriptor's expected size. If any file is < 80% of its expected
// payload, return false so the task is marked FAILED and callers retry.
//
// 80% (not 100%) because real-world deltas exist: descriptors sometimes round
// expected_bytes from CDN HEAD probes, archive extraction emits files whose
// summed size doesn't equal the archive size, and a few gguf quants ship with a
// smaller-than-declared payload. 20% slack catches the catastrophic case (49 B
// HTML stub for a 386 MB gguf) without false-positives on the slop.
//
// On failure, `failing_index` is set to the offending file so the FAILED event
// reports the actual offender instead of the last file of the plan.
bool validate_downloaded_sizes(const std::shared_ptr<proto_download_task>& task,
                               size_t& failing_index, std::string& sanity_error) {
    if (task->files.empty()) {
        return true;
    }
    for (size_t i = 0; i < task->files.size(); ++i) {
        const auto& file = task->files[i];
        if (file.expected_bytes <= 0) {
            // No expected size declared (e.g. some archives w/ unknown
            // payloads). Skip — we have no ground truth to compare to.
            continue;
        }
        if (file.requires_extraction) {
            // Archive entries were extracted into model_folder_path and the raw
            // archive was deleted. Comparing against expected_bytes would
            // require summing the extracted tree; treat the extraction step as
            // authoritative and skip the per-file size guard for it.
            continue;
        }
        int64_t actual = file_size_or_zero(file.destination_path);
        // 80% threshold via integer math (actual * 5 >= expected * 4) to avoid
        // the floating-point round-trip and stay overflow-safe for 64-bit sizes.
        if (actual * 5 < file.expected_bytes * 4) {
            failing_index = i;
            sanity_error = "post-finalize size guard tripped: file " + file.filename + " is " +
                           std::to_string(actual) + " bytes on disk but expected " +
                           std::to_string(file.expected_bytes) + " bytes (< 80% threshold)";
            RAC_LOG_ERROR(LOG_TAG,
                          "Post-finalize size guard FAILED for task %s file %zu: actual=%lld "
                          "expected=%lld (< 80%% threshold; refusing to register downloaded:true)",
                          task->task_id.c_str(), i, static_cast<long long>(actual),
                          static_cast<long long>(file.expected_bytes));
            return false;
        }
    }
    return true;
}

// For multi-file downloads (e.g. VLM primary .gguf + mmproj, MiniLM model.onnx +
// vocab.txt) report the model *folder* as the resolved local_path instead of the
// last file's destination path. Downstream path resolution scans the folder to
// discover every role (primary_model, vision_projector, tokenizer, ...); a
// last-file local_path made it scan a single file (often the mmproj) and the VLM
// load failed with "primary model not found". Single-file archive extracts must
// do the same so self-heal records the folder, not a discovered sub-file.
std::string resolve_completion_local_path(const std::shared_ptr<proto_download_task>& task,
                                          const std::string& final_path) {
    std::string completion_local_path = final_path;
    if (!task->model_folder_path.empty() && task->model_folder_path != ".") {
        const bool multi_file_plan = task->files.size() > 1;
        const bool archive_extracted =
            task->files.size() == 1 && !task->files.empty() && task->files[0].requires_extraction;
        if (multi_file_plan || archive_extracted) {
            completion_local_path = task->model_folder_path;
        }
    }
    return completion_local_path;
}

// Registry self-heal: when the SDK requested update_registry_on_completion, mark
// the model downloaded and write its resolved local_path back into the registry.
// Replaces the per-SDK self-heal (e.g. Kotlin's markModelDownloadedInRegistry()).
void self_heal_registry(const std::shared_ptr<proto_download_task>& task,
                        const std::string& completion_local_path) {
    if (task->update_registry_on_completion && !completion_local_path.empty()) {
        rac_result_t update_rc = rac_model_registry_update_download_status(
            rac_get_model_registry(), task->model_id.c_str(), completion_local_path.c_str());
        if (update_rc == RAC_SUCCESS) {
            RAC_LOG_INFO(LOG_TAG, "Registry self-heal: marked '%s' downloaded with local_path '%s'",
                         task->model_id.c_str(), completion_local_path.c_str());
            RAC_LOG_INFO(LOG_TAG, "Registered downloaded model %s", task->model_id.c_str());
        } else {
            RAC_LOG_WARNING(LOG_TAG,
                            "Registry self-heal failed for '%s' (rc=%d); SDK fallback may apply",
                            task->model_id.c_str(), update_rc);
        }
    }
}

bool can_download_files_in_parallel(const std::shared_ptr<proto_download_task>& task,
                                    int64_t resume_from) {
    if (!task || task->files.size() <= 1 || resume_from > 0) {
        return false;
    }
    for (const auto& file : task->files) {
        if (file.requires_extraction) {
            return false;
        }
    }
    return true;
}

bool run_parallel_direct_download_worker(const std::shared_ptr<proto_download_task>& task,
                                         int64_t total_expected, int64_t resume_from) {
    if (!task || !can_download_files_in_parallel(task, resume_from)) {
        return false;
    }

    constexpr size_t kMaxParallelFiles = 3;
    const size_t file_count = task->files.size();
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->parallel_file_bytes.assign(file_count, 0);
        task->parallel_file_totals.assign(file_count, 0);
        task->parallel_file_done.assign(file_count, false);
        for (size_t i = 0; i < file_count; ++i) {
            if (task->files[i].expected_bytes > 0) {
                task->parallel_file_totals[i] = task->files[i].expected_bytes;
            }
        }
    }

    RAC_LOG_INFO(LOG_TAG, "Downloading %zu files for model %s with parallelism=%zu", file_count,
                 task->model_id.c_str(), std::min(kMaxParallelFiles, file_count));

    std::atomic<size_t> next_index{0};
    std::atomic<bool> abort_requested{false};
    std::atomic<bool> saw_failure{false};
    std::mutex result_mutex;
    size_t terminal_index = 0;
    std::string terminal_error;
    bool terminal_cancelled = false;

    auto record_terminal = [&](size_t index, bool cancelled, const std::string& error) {
        bool expected = false;
        if (!saw_failure.compare_exchange_strong(expected, true)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(result_mutex);
            terminal_index = index;
            terminal_cancelled = cancelled;
            terminal_error = error;
        }
        abort_requested.store(true);
    };

    auto worker = [&]() {
        while (!abort_requested.load() && !task->cancel_requested.load()) {
            size_t i = next_index.fetch_add(1);
            if (i >= file_count) {
                return;
            }
            const proto_plan_file file = task->files[i];

            {
                fs::path dest_path(file.destination_path);
                if (dest_path.has_parent_path())
                    mkdir_p(dest_path.parent_path().string().c_str());
            }

            const bool already_complete =
                file.expected_bytes > 0 &&
                file_size_or_zero(file.destination_path) == file.expected_bytes;
            if (already_complete) {
                update_parallel_progress(task, i, file.expected_bytes, file.expected_bytes,
                                         total_expected, true);
                continue;
            }

            if (file.expected_bytes > 0) {
                int64_t available = filesystem_available_bytes(file.destination_path);
                const int64_t margin = 32LL * 1024 * 1024;  // 32 MiB headroom
                if (available >= 0 && available < file.expected_bytes + margin) {
                    record_terminal(
                        i, false,
                        "Not enough storage to finish downloading this model: " + file.filename +
                            " needs about " + human_size(file.expected_bytes) + " but only " +
                            human_size(available) + " is free. Free up space and try again.");
                    return;
                }
            }

            proto_download_callback_ctx cb_ctx;
            cb_ctx.task = task;
            cb_ctx.file_index = static_cast<int>(i);
            cb_ctx.total_expected = total_expected;
            cb_ctx.storage_key = file.storage_key;
            cb_ctx.destination_path = file.destination_path;
            cb_ctx.aggregate_parallel_files = true;
            cb_ctx.abort_requested = &abort_requested;

            rac_http_download_request_t req{};
            req.url = file.url.c_str();
            req.destination_path = file.destination_path.c_str();
            req.timeout_ms = 0;
            req.follow_redirects = RAC_TRUE;
            req.resume_from_byte = 0;
            req.expected_sha256_hex =
                file.checksum_sha256.empty() ? nullptr : file.checksum_sha256.c_str();

            // Same bounded resume-retry policy as the sequential path: a
            // transient network blip resumes from the ".part" sidecar instead of
            // permanently failing this part. cb_ctx.abort_requested points at the
            // shared abort flag, so a sibling part's terminal failure also stops
            // this part's retries between attempts (abort-all is preserved).
            int32_t http_status = 0;
            rac_http_download_status_t status = execute_stream_with_retry(
                req, cb_ctx, file.destination_path, /*base_resume_from=*/0, i, &http_status);

            if (task->cancel_requested.load() || status == RAC_HTTP_DL_CANCELLED) {
                int64_t deleted = 0;
                bool delete_partial = false;
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    delete_partial = task->delete_partial_on_cancel;
                }
                if (delete_partial) {
                    deleted = delete_partial_file(part_path_for(file.destination_path));
                }
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    task->last_deleted_bytes += deleted;
                }
                record_terminal(i, true, "download cancelled");
                return;
            }

            if (status != RAC_HTTP_DL_OK) {
                record_terminal(i, false, http_status_message(status, http_status));
                return;
            }

            const int64_t final_size = file_size_or_zero(file.destination_path);
            update_parallel_progress(task, i, final_size,
                                     file.expected_bytes > 0 ? file.expected_bytes : final_size,
                                     total_expected, true);
        }
    };

    std::vector<std::thread> workers;
    workers.reserve(std::min(kMaxParallelFiles, file_count));
    for (size_t i = 0; i < std::min(kMaxParallelFiles, file_count); ++i) {
        workers.emplace_back(worker);
    }
    for (auto& thread : workers) {
        if (thread.joinable()) {
            thread.join();
        }
    }

    bool delete_partial = false;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        delete_partial = task->delete_partial_on_cancel;
    }
    const int64_t cancel_deleted = delete_planned_partials(task, delete_partial);
    if (delete_partial) {
        std::lock_guard<std::mutex> lock(task->mutex);
        for (size_t i = 0;
             i < task->parallel_file_done.size() && i < task->parallel_file_bytes.size(); ++i) {
            if (!task->parallel_file_done[i]) {
                const int64_t accounted = std::max<int64_t>(task->parallel_file_bytes[i], 0);
                const int64_t remaining =
                    i < task->files.size()
                        ? partial_size_or_zero(task->files[i].destination_path)
                        : 0;
                task->parallel_file_bytes[i] = std::min(accounted, std::max<int64_t>(remaining, 0));
            }
        }
        task->last_deleted_bytes += cancel_deleted;
    }

    parallel_progress_snapshot snapshot =
        update_parallel_progress(task, file_count - 1, task->parallel_file_bytes[file_count - 1],
                                 task->parallel_file_totals[file_count - 1], total_expected, false);

    if (saw_failure.load()) {
        std::lock_guard<std::mutex> lock(result_mutex);
        const rav1::DownloadState state =
            terminal_cancelled ? rav1::DOWNLOAD_STATE_CANCELLED : rav1::DOWNLOAD_STATE_FAILED;
        set_task_progress(
            task, state, snapshot.bytes_downloaded,
            snapshot.total_bytes, static_cast<int32_t>(terminal_index),
            terminal_index < task->files.size() ? task->files[terminal_index].storage_key : "", "",
            terminal_error);
        mark_task_stopped(task);
        emit_progress(task);
        return true;
    }

    if (task->cancel_requested.load()) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                          snapshot.bytes_downloaded, snapshot.total_bytes, 0, "", "",
                          "download cancelled");
        mark_task_stopped(task);
        emit_progress(task);
        return true;
    }

    size_t failing_index = 0;
    std::string sanity_error;
    if (!validate_downloaded_sizes(task, failing_index, sanity_error)) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                          snapshot.bytes_downloaded, snapshot.total_bytes,
                          static_cast<int32_t>(failing_index),
                          task->files[failing_index].storage_key, "", sanity_error);
        mark_task_stopped(task);
        emit_progress(task);
        return true;
    }

    const int64_t completed_bytes = total_expected > 0 ? total_expected : snapshot.bytes_downloaded;
    std::string completion_local_path =
        resolve_completion_local_path(task, task->files.back().destination_path);
    // Relink the registry (set local_path) BEFORE publishing COMPLETED. A caller
    // that observes completion immediately re-reads the registry; if the relink
    // ran after the completion tick, that read races it and sees the model as
    // not-yet-downloaded, so the UI reverts to "download" for a fully downloaded
    // model. Relinking first makes the completed state and the registry consistent.
    self_heal_registry(task, completion_local_path);
    set_task_progress(task, rav1::DOWNLOAD_STATE_COMPLETED,
                      completed_bytes, total_expected, static_cast<int32_t>(task->files.size() - 1),
                      task->files.back().storage_key, completion_local_path, "");
    mark_task_stopped(task);
    emit_progress(task);
    return true;
}

void run_proto_download_worker(const std::shared_ptr<proto_download_task>& task,
                               int64_t resume_from) {
    if (!task) {
        return;
    }

    rac::infra::model_registry::ArtifactWriteLease artifact_write;
    std::string started_model_id;
    int64_t started_total_bytes = 0;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->running = true;
        if (!task->download_telemetry_started) {
            task->download_telemetry_started = true;
            started_model_id = task->model_id;
            started_total_bytes = task->progress.total_bytes();
        }
    }
    if (!started_model_id.empty()) {
        rac::events::emit_model_download_started(started_model_id.c_str(), started_total_bytes,
                                                 nullptr, task->telemetry_run);
    }

    // Non-const: process_plan_file replaces this with the transport's own length
    // for a single-file plan (the catalog estimate is only a pre-flight guess).
    int64_t total_expected = plan_total_expected(task->files);
    if (run_parallel_direct_download_worker(task, total_expected, resume_from)) {
        return;
    }

    int64_t completed_before_file = 0;
    std::string final_path;

    for (size_t i = 0; i < task->files.size(); ++i) {
        proto_plan_file file = task->files[i];
        if (task->cancel_requested.load()) {
            break;
        }

        uint64_t file_resume_from = 0;
        if (i == 0 && resume_from > 0) {
            file_resume_from = static_cast<uint64_t>(resume_from);
        }

        if (process_plan_file(task, file, i, total_expected, file_resume_from,
                              completed_before_file, final_path) == plan_file_step::STOP) {
            return;
        }
    }

    if (task->cancel_requested.load()) {
        bool delete_partial = false;
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            delete_partial = task->delete_partial_on_cancel;
        }
        const int64_t deleted = delete_planned_partials(task, delete_partial);
        int64_t cancel_bytes = completed_before_file;
        if (delete_partial) {
            for (const auto& file : task->files) {
                cancel_bytes += partial_size_or_zero(file.destination_path);
            }
        }
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            task->last_deleted_bytes = deleted;
            if (delete_partial) {
                task->last_partial_bytes = cancel_bytes;
            } else {
                cancel_bytes = std::max(completed_before_file, task->last_partial_bytes);
            }
        }
        set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                          cancel_bytes, total_expected, 0, "", "", "download cancelled");
        mark_task_stopped(task);
        emit_progress(task);
        return;
    }

    int64_t completed_bytes = total_expected > 0 ? total_expected : completed_before_file;

    // Post-finalize size guard: refuse to register if any non-extracted file is
    // < 80% of its declared expected_bytes (see validate_downloaded_sizes).
    size_t failing_index = 0;
    std::string sanity_error;
    if (!validate_downloaded_sizes(task, failing_index, sanity_error)) {
        int64_t failed_bytes = total_expected > 0 ? completed_before_file : 0;
        set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                          failed_bytes, total_expected, static_cast<int32_t>(failing_index),
                          task->files[failing_index].storage_key, "", sanity_error);
        mark_task_stopped(task);
        emit_progress(task);
        return;
    }

    std::string completion_local_path = resolve_completion_local_path(task, final_path);
    // Relink before publishing COMPLETED so an observer's registry re-read cannot
    // race the relink (see the single-file completion path above).
    self_heal_registry(task, completion_local_path);
    set_task_progress(task, rav1::DOWNLOAD_STATE_COMPLETED,
                      completed_bytes, total_expected, static_cast<int32_t>(task->files.size() - 1),
                      task->files.empty() ? "" : task->files.back().storage_key,
                      completion_local_path, "");
    mark_task_stopped(task);
    emit_progress(task);
}

#ifdef __EMSCRIPTEN__
struct emscripten_proto_download_args {
    std::shared_ptr<proto_download_task> task;
    int64_t resume_from = 0;
};

void run_proto_download_worker_async(void* user_data) {
    std::unique_ptr<emscripten_proto_download_args> args(
        static_cast<emscripten_proto_download_args*>(user_data));
    if (!args) {
        return;
    }
    run_proto_download_worker(args->task, args->resume_from);
}

// =============================================================================
// EVENT-DRIVEN ASYNC DOWNLOAD DRIVER (Emscripten / Web)
// =============================================================================
// The synchronous worker above cannot provide live main-thread progress. When
// the platform supplies the async `http_download` adapter slot (the Web SDK
// implements it with streaming fetch + ReadableStream), drive the plan
// event-driven instead: start a file, report each chunk via the progress
// callback, and on completion advance to the next file or finalize. Nothing
// blocks the main thread, so progress is live.
//
// This path reuses every leaf helper the synchronous worker uses
// (set_task_progress / emit_progress / extraction / validate_downloaded_sizes /
// resolve_completion_local_path / self_heal_registry). Only the *sequencing*
// differs (callback continuation vs a blocking loop). The synchronous worker
// and all native code are left untouched and remain the fallback when the slot
// is absent.
//
// Integrity: the slot delivers bytes to the platform (MEMFS), never to C++, so
// the streaming SHA-256 the synchronous path computes cannot run here. The
// post-download size guard (validate_downloaded_sizes) plus HTTPS transport
// integrity cover truncation/stub responses; per-byte checksum is a Web-path
// tradeoff (the native path keeps full SHA-256).
struct web_download_driver {
    rac::infra::model_registry::ArtifactWriteLease artifact_write;
    std::shared_ptr<proto_download_task> task;
    int64_t total_expected = 0;
    int64_t completed_before_file = 0;
    size_t file_index = 0;
    std::string final_path;
    char* current_task_id = nullptr;  // owned C string from http_download out_task_id
    bool cancel_abort_sent = false;
};

// Keeps each driver alive across the async callbacks (the callbacks carry only a
// raw driver* as user_data). Erasing drops the last owner and frees the driver.
std::map<web_download_driver*, std::shared_ptr<web_download_driver>>& web_download_registry() {
    static std::map<web_download_driver*, std::shared_ptr<web_download_driver>> registry;
    return registry;
}

void web_download_start_file(web_download_driver* drv);
void web_download_finalize_all(web_download_driver* drv);

// MUST be the final action on a driver in any terminal branch — frees the
// driver, so nothing may touch `drv` afterwards.
void web_download_finish(web_download_driver* drv) {
    if (!drv) {
        return;
    }
    if (drv->current_task_id) {
        free(drv->current_task_id);
        drv->current_task_id = nullptr;
    }
    web_download_registry().erase(drv);
}

// rac_http_progress_callback_fn: void (int64 bytes, int64 total, void* user_data).
void web_download_on_progress(int64_t bytes_downloaded, int64_t total_bytes, void* user_data) {
    auto* drv = static_cast<web_download_driver*>(user_data);
    if (!drv) {
        return;
    }
    const std::shared_ptr<proto_download_task>& task = drv->task;

    // Cooperative cancel: abort the in-flight fetch once; on_complete then fires
    // with RAC_ERROR_CANCELLED and emits the terminal event.
    if (task->cancel_requested.load() && !drv->cancel_abort_sent) {
        drv->cancel_abort_sent = true;
        const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
        if (adapter && adapter->http_download_cancel && drv->current_task_id) {
            adapter->http_download_cancel(drv->current_task_id, adapter->user_data);
        }
        return;
    }

    const int64_t downloaded = drv->completed_before_file + bytes_downloaded;
    const proto_plan_file& file = task->files[drv->file_index];
    // See proto_http_progress: for a single file the response being streamed is
    // the authority on its size, not the catalog's expected_bytes estimate.
    if (total_bytes > 0 && task->files.size() == 1 && total_bytes != drv->total_expected) {
        drv->total_expected = total_bytes;
    }
    // See proto_http_progress: multi-file bundles without per-file sizes need a
    // monotonic file-count overall fraction (a byte ratio against an unknown
    // plan total would otherwise stay at 0 the whole download, then snap to 1).
    float overall_override = -1.0f;
    const size_t num_files = task->files.size();
    if (drv->total_expected <= 0 && num_files > 1) {
        double file_fraction = total_bytes > 0
                                   ? std::min(1.0, static_cast<double>(bytes_downloaded) /
                                                       static_cast<double>(total_bytes))
                                   : 0.0;
        overall_override =
            static_cast<float>((static_cast<double>(drv->file_index) + file_fraction) /
                               static_cast<double>(num_files));
    }
    set_task_progress(task, rav1::DOWNLOAD_STATE_DOWNLOADING,
                      downloaded, drv->total_expected, static_cast<int32_t>(drv->file_index),
                      file.storage_key, "", "", overall_override);
    emit_progress(task);
}

// rac_http_complete_callback_fn: void (rac_result_t, const char* path, void* user_data).
void web_download_on_complete(rac_result_t result, const char* /*downloaded_path*/,
                              void* user_data) {
    auto* drv = static_cast<web_download_driver*>(user_data);
    if (!drv) {
        return;
    }
    // Keep the task alive independently of the driver (web_download_finish frees
    // the driver at the end of the terminal branches).
    std::shared_ptr<proto_download_task> task = drv->task;
    if (drv->current_task_id) {
        free(drv->current_task_id);
        drv->current_task_id = nullptr;
    }

    const size_t i = drv->file_index;
    const proto_plan_file& file = task->files[i];
    // For a single-file plan the transport's own length superseded the catalog
    // estimate mid-transfer (see web_download_on_progress), so the frames below
    // have to quote the same number the progress frames just did — otherwise the
    // extraction frame reports more bytes done than the total it is shown against.
    const int64_t file_expected = (task->files.size() == 1 && drv->total_expected > 0)
                                      ? drv->total_expected
                                      : file.expected_bytes;

    const bool cancelled = task->cancel_requested.load() || result == RAC_ERROR_CANCELLED;
    if (cancelled) {
        int64_t file_partial = file_size_or_zero(file.destination_path);
        int64_t deleted = 0;
        bool delete_partial = false;
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            delete_partial = task->delete_partial_on_cancel;
        }
        if (delete_partial) {
            deleted = delete_partial_file(file.destination_path);
            file_partial = file_size_or_zero(file.destination_path);
        }
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            task->last_deleted_bytes = deleted;
            task->last_partial_bytes = drv->completed_before_file + file_partial;
        }
        set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                          drv->completed_before_file + file_partial, drv->total_expected,
                          static_cast<int32_t>(i), file.storage_key, "", "download cancelled");
        mark_task_stopped(task);
        emit_progress(task);
        web_download_finish(drv);
        return;
    }

    if (result != RAC_SUCCESS) {
        int64_t partial = drv->completed_before_file + file_size_or_zero(file.destination_path);
        {
            std::lock_guard<std::mutex> lock(task->mutex);
            task->last_partial_bytes = partial;
        }
        set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                          partial, drv->total_expected, static_cast<int32_t>(i), file.storage_key,
                          "", "download failed");
        mark_task_stopped(task);
        emit_progress(task);
        web_download_finish(drv);
        return;
    }

    // Success: extract (if archive) and advance the cumulative counter — mirrors
    // the post-download tail of process_plan_file.
    if (file.requires_extraction) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_EXTRACTING,
                          drv->total_expected > 0 ? drv->completed_before_file + file_expected
                                                  : 0,
                          drv->total_expected, static_cast<int32_t>(i), file.storage_key, "", "");
        emit_progress(task);

        mkdir_p(task->model_folder_path.c_str());

        rac_extraction_result_t extraction_result{};
        rac_result_t extract_rc = rac_extract_archive_native(
            file.destination_path.c_str(), task->model_folder_path.c_str(), nullptr, nullptr,
            nullptr, &extraction_result);
        if (extract_rc != RAC_SUCCESS) {
            // Corrupt/incomplete OPFS archives must not stick around for the
            // next Voice AI setup retry (web 416 path previously kept them).
            delete_file(file.destination_path.c_str());
            set_task_progress(
                task, rav1::DOWNLOAD_STATE_FAILED,
                drv->total_expected > 0 ? drv->completed_before_file + file_expected : 0,
                drv->total_expected, static_cast<int32_t>(i), file.storage_key, "",
                "archive extraction failed");
            mark_task_stopped(task);
            emit_progress(task);
            web_download_finish(drv);
            return;
        }

        delete_file(file.destination_path.c_str());

        char resolved_path[4096];
        rac_result_t find_rc = rac_find_model_path_after_extraction(
            task->model_folder_path.c_str(), task->archive_structure, task->framework, task->format,
            resolved_path, sizeof(resolved_path));
        drv->final_path = (find_rc == RAC_SUCCESS && resolved_path[0] != '\0')
                              ? std::string(resolved_path)
                              : task->model_folder_path;
    } else {
        drv->final_path = file.destination_path;
    }

    if (drv->total_expected > 0) {
        drv->completed_before_file += std::max<int64_t>(file_expected, 0);
    } else {
        drv->completed_before_file += file_size_or_zero(drv->final_path);
    }

    drv->file_index += 1;
    if (drv->file_index < task->files.size()) {
        web_download_start_file(drv);
    } else {
        web_download_finalize_all(drv);
    }
}

void web_download_start_file(web_download_driver* drv) {
    const std::shared_ptr<proto_download_task>& task = drv->task;
    const size_t i = drv->file_index;
    const proto_plan_file& file = task->files[i];

    if (task->cancel_requested.load()) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                          drv->completed_before_file, drv->total_expected, static_cast<int32_t>(i),
                          file.storage_key, "", "download cancelled");
        mark_task_stopped(task);
        emit_progress(task);
        web_download_finish(drv);
        return;
    }

    // Ensure the file's parent directory exists (multi-segment subpaths such as
    // VLM host-weight fixtures under "vlm/…" need their intermediate dir).
    {
        fs::path dest_path(file.destination_path);
        if (dest_path.has_parent_path())
            mkdir_p(dest_path.parent_path().string().c_str());
    }

    // A previous attempt may already have landed this file completely; skip the
    // fetch and run the success tail directly (extraction + advance).
    const int64_t existing_final_bytes = file_size_or_zero(file.destination_path);
    const bool already_complete =
        file.expected_bytes > 0 && existing_final_bytes == file.expected_bytes;
    if (already_complete) {
        web_download_on_complete(RAC_SUCCESS, file.destination_path.c_str(), drv);
        return;
    }

    set_task_progress(task, rav1::DOWNLOAD_STATE_DOWNLOADING,
                      drv->completed_before_file, drv->total_expected, static_cast<int32_t>(i),
                      file.storage_key, "", "");
    emit_progress(task);

    const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
    char* task_id = nullptr;
    rac_result_t rc = adapter->http_download(file.url.c_str(), file.destination_path.c_str(),
                                             web_download_on_progress, web_download_on_complete,
                                             drv, &task_id, adapter->user_data);
    drv->current_task_id = task_id;
    if (rc != RAC_SUCCESS) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                          drv->completed_before_file, drv->total_expected, static_cast<int32_t>(i),
                          file.storage_key, "", "failed to start download");
        mark_task_stopped(task);
        emit_progress(task);
        web_download_finish(drv);
    }
}

void web_download_finalize_all(web_download_driver* drv) {
    const std::shared_ptr<proto_download_task>& task = drv->task;

    if (task->cancel_requested.load()) {
        set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                          drv->completed_before_file, drv->total_expected, 0, "", "",
                          "download cancelled");
        mark_task_stopped(task);
        emit_progress(task);
        web_download_finish(drv);
        return;
    }

    const int64_t completed_bytes =
        drv->total_expected > 0 ? drv->total_expected : drv->completed_before_file;

    size_t failing_index = 0;
    std::string sanity_error;
    if (!validate_downloaded_sizes(task, failing_index, sanity_error)) {
        int64_t failed_bytes = drv->total_expected > 0 ? drv->completed_before_file : 0;
        set_task_progress(task, rav1::DOWNLOAD_STATE_FAILED,
                          failed_bytes, drv->total_expected, static_cast<int32_t>(failing_index),
                          task->files[failing_index].storage_key, "", sanity_error);
        mark_task_stopped(task);
        emit_progress(task);
        web_download_finish(drv);
        return;
    }

    std::string completion_local_path = resolve_completion_local_path(task, drv->final_path);
    // Relink before publishing COMPLETED so an observer's registry re-read cannot
    // race the relink (see the single-file completion path above).
    self_heal_registry(task, completion_local_path);
    set_task_progress(
        task, rav1::DOWNLOAD_STATE_COMPLETED, completed_bytes,
        drv->total_expected, static_cast<int32_t>(task->files.size() - 1),
        task->files.empty() ? "" : task->files.back().storage_key, completion_local_path, "");
    mark_task_stopped(task);
    emit_progress(task);
    web_download_finish(drv);
}

// Non-blocking entry: kick off file 0; the adapter's async callbacks drive the
// rest. Mirrors run_proto_download_worker's telemetry-start preamble.
void web_download_start(const std::shared_ptr<proto_download_task>& task, int64_t /*resume_from*/) {
    auto drv = std::make_shared<web_download_driver>();
    drv->task = task;
    drv->total_expected = plan_total_expected(task->files);
    web_download_registry()[drv.get()] = drv;

    std::string started_model_id;
    int64_t started_total_bytes = 0;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->running = true;
        if (!task->download_telemetry_started) {
            task->download_telemetry_started = true;
            started_model_id = task->model_id;
            started_total_bytes = task->progress.total_bytes();
        }
    }
    if (!started_model_id.empty()) {
        rac::events::emit_model_download_started(started_model_id.c_str(), started_total_bytes,
                                                 nullptr, task->telemetry_run);
    }

    if (task->files.empty()) {
        web_download_finalize_all(drv.get());
        return;
    }
    web_download_start_file(drv.get());
}

void start_proto_download_worker(const std::shared_ptr<proto_download_task>& task,
                                 int64_t resume_from) {
    // Prefer the async streaming slot when the platform supplies it (Web): it
    // reports progress per chunk without blocking the main thread. Otherwise
    // fall back to the synchronous worker on a deferred tick.
    const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
    if (adapter && adapter->http_download) {
        web_download_start(task, resume_from);
        return;
    }
    auto* args = new emscripten_proto_download_args{task, resume_from};
    emscripten_async_call(run_proto_download_worker_async, args, 0);
}
#else
void start_proto_download_worker(const std::shared_ptr<proto_download_task>& task,
                                 int64_t resume_from) {
    std::thread([task, resume_from]() { run_proto_download_worker(task, resume_from); }).detach();
}
#endif

std::string destination_from_model_file(const std::string& model_folder,
                                        const rav1::ModelFileDescriptor& file,
                                        const std::string& url,
                                        const std::string& fallback_model_id) {
    // security-privacy-storage-network-001: descriptor.destination_path is
    // app/catalog metadata, not a trusted filesystem policy. Reject absolute
    // paths and any relative path that lexically escapes model_folder before
    // the worker can hand it to rac_http_download_execute.
    if (file.has_destination_path() && !file.destination_path().empty()) {
        if (auto safe = safe_descriptor_path_under(model_folder, file.destination_path())) {
            return *safe;
        }
        RAC_LOG_WARNING(
            LOG_TAG,
            "Rejecting unsafe descriptor destination_path '%s' for model_folder '%s' "
            "(security-privacy-storage-network-001); falling back to filename-only path.",
            file.destination_path().c_str(), model_folder.c_str());
        // Intentionally fall through to the filename-based path below so the
        // download still completes safely instead of aborting the whole plan.
    }

    // A descriptor may declare a multi-segment relative subpath (in
    // relative_path, or carried inline in filename) so a bundle preserves its
    // on-disk directory layout — e.g. InternVL VLM host-weight fixtures staged
    // under "vlm/pe_w.bin" that the QHexRT runtime resolves via fixture_dir.
    // A plain `filename` is a single segment (is_safe_path_segment forbids
    // separators); only route through the subdir-aware joiner when separators
    // are actually present, so the common single-file case is unchanged.
    // safe_descriptor_path_under validates every segment ('.'/'..'/empty/
    // backslash are rejected) and enforces containment under model_folder, so
    // this preserves the path-traversal hardening while allowing legit subdirs.
    auto subpath_destination = [&](const std::string& rel) -> std::optional<std::string> {
        if (rel.empty() ||
            (rel.find('/') == std::string::npos && rel.find('\\') == std::string::npos))
            return std::nullopt;
        return safe_descriptor_path_under(model_folder, rel);
    };
    if (file.has_relative_path()) {
        if (auto safe = subpath_destination(file.relative_path()))
            return *safe;
    }
    if (auto safe = subpath_destination(file.filename()))
        return *safe;

    std::string filename = file.filename();
    if (!filename.empty() && !is_safe_path_segment(filename)) {
        RAC_LOG_WARNING(LOG_TAG,
                        "Rejecting unsafe descriptor filename '%s' "
                        "(security-privacy-storage-network-001); deriving from URL.",
                        filename.c_str());
        filename.clear();
    }
    if (filename.empty()) {
        filename = get_filename(url.c_str());
        if (!filename.empty() && !is_safe_path_segment(filename)) {
            RAC_LOG_WARNING(LOG_TAG,
                            "Rejecting unsafe URL-derived filename '%s' "
                            "(security-privacy-storage-network-001); using model_id fallback.",
                            filename.c_str());
            filename.clear();
        }
    }
    if (filename.empty()) {
        filename = fallback_model_id;
    }
    if (!is_safe_path_segment(filename)) {
        // Last-ditch sanitization: if every input collapsed to an unsafe
        // value, return model_folder unchanged so the writer fails cleanly
        // (it will reject an attempt to open a directory for write) rather
        // than silently writing outside the root.
        return model_folder;
    }
    return join_path(model_folder, filename);
}

void append_planned_file(rav1::DownloadPlanResult* result,
                         const rav1::ModelFileDescriptor& descriptor,
                         const std::string& model_folder, const std::string& model_id,
                         const std::string& url, int64_t expected_bytes,
                         const std::string& checksum_sha256, bool requires_extraction,
                         bool is_resume_candidate) {
    rav1::DownloadFilePlan* out_file = result->add_files();
    copy_file_descriptor_plan(descriptor, out_file);
    if (out_file->file().url().empty()) {
        out_file->mutable_file()->set_url(url);
    }
    std::string destination =
        destination_from_model_file(model_folder, out_file->file(), url, model_id);

    if (requires_extraction) {
        // Archive downloads stage the raw archive under the shared
        // `{base}/RunAnywhere/Downloads/` temp dir before extraction. The
        // framework parameter is IGNORED by rac_download_compute_destination
        // on the archive branch (it only computes a per-framework path for
        // direct/non-archive files), so passing RAC_FRAMEWORK_UNKNOWN here is
        // both correct and self-documenting — the final per-model location is
        // resolved later via rac_model_paths_get_model_folder() in the
        // download worker, keyed off the registry entry's framework.
        char computed[4096];
        rac_bool_t ignored = RAC_FALSE;
        if (rac_download_compute_destination(model_id.c_str(), url.c_str(), RAC_FRAMEWORK_UNKNOWN,
                                             RAC_MODEL_FORMAT_UNKNOWN, computed, sizeof(computed),
                                             &ignored) == RAC_SUCCESS) {
            destination = computed;
        }
    }

    std::string filename = get_filename(url.c_str());
    if (filename.empty()) {
        filename = model_id;
    }

    out_file->set_storage_key("model://" + model_id + "/" + filename);
    out_file->set_destination_path(destination);
    out_file->set_expected_bytes(expected_bytes);
    out_file->set_requires_extraction(requires_extraction);
    out_file->set_checksum_sha256(checksum_sha256);
    out_file->set_is_resume_candidate(is_resume_candidate);
}

// Seed is_resume_candidate on a just-appended plan entry from on-disk partial
// bytes. Oversized partials (existing > declared expected size) are
// SELF-HEALED here when validate_existing_bytes was requested: the stale
// partial is deleted and the entry replanned as a fresh download. This used
// to be per-SDK filesystem logic (Swift/Kotlin/Flutter each carried an
// identical delete-and-replan loop); planning owns it now so every consumer
// gets the heal for free. Returns true only when an oversized partial could
// NOT be removed (caller fails the plan with OVERSIZE_PARTIAL_BYTES).
//
// Starting a download IS resuming it (DownloadPlanRequest.resume_existing
// was deleted) — any valid on-disk partial is always a resume candidate, so
// this always runs the seed/self-heal logic.
bool seed_resume_candidate(rav1::DownloadFilePlan* planned, int64_t expected_bytes,
                           bool validate_existing_bytes) {
    // Resumable bytes live in the ".part" sidecar until the writer's finalize
    // rename; the final path only appears once the download is complete.
    const std::string part_path = part_path_for(planned->destination_path());
    int64_t existing_bytes = file_size_or_zero(part_path);
    if (validate_existing_bytes && expected_bytes > 0 && existing_bytes > expected_bytes) {
        RAC_LOG_WARNING(LOG_TAG,
                        "Existing partial '%s' is %lld bytes but %lld are expected — deleting "
                        "the stale partial and replanning as a fresh download",
                        part_path.c_str(), static_cast<long long>(existing_bytes),
                        static_cast<long long>(expected_bytes));
        std::error_code ec;
        fs::remove(part_path, ec);
        existing_bytes = file_size_or_zero(part_path);
        if (existing_bytes > expected_bytes) {
            planned->set_is_resume_candidate(false);
            return true;  // deletion failed — surface OVERSIZE_PARTIAL_BYTES
        }
    }
    bool candidate =
        existing_bytes > 0 && (expected_bytes <= 0 || existing_bytes <= expected_bytes);
    planned->set_is_resume_candidate(candidate);
    return false;
}

// security-privacy-storage-network-001: defensive check
// applied to plan entries flowing in via rac_download_start_proto (which
// lets callers skip the trusted planner). The trusted planner always emits
// absolute paths rooted under either the per-model folder
// (rac_model_paths_get_model_folder) or the shared archive-staging
// downloads dir (rac_model_paths_get_downloads_directory), so we accept
// absolute paths but require lexical containment under one of those known
// roots. Reject any '..' / '.' / empty / backslash path components — those
// are the traversal vectors that allow a malicious plan to escape the
// storage root even when the path looks rooted. Without the containment
// check, well-formed absolute paths outside model_folder (e.g.
// `/etc/passwd`, `/Users/victim/.ssh/authorized_keys`) would pass.
bool path_has_unsafe_components(const std::string& path) {
    if (path.empty())
        return true;
    size_t start = 0;
    while (start < path.size()) {
        size_t end = path.find_first_of("/\\", start);
        if (end == std::string::npos)
            end = path.size();
        // Tolerate the leading '/' on POSIX absolute paths and the
        // leading '\\' on UNC-style Windows paths by allowing exactly one
        // empty segment at position 0.
        if (end == start) {
            if (start == 0) {
                start = end + 1;
                continue;
            }
            return true;  // double separator inside the path
        }
        std::string component = path.substr(start, end - start);
        if (component == "." || component == "..")
            return true;
        if (end == path.size())
            break;
        start = end + 1;
    }
    return false;
}

// Returns true if `path` is rooted under `root` after both have been
// normalized AND symlink-resolved for their existing prefixes
// (weakly_canonical). Pure lexical comparison breaks on macOS where /tmp is a
// symlink to /private/tmp: a resume plan whose existing partial file
// canonicalized to /private/tmp/... must still count as contained under a
// /tmp/... root (and canonicalizing both sides also closes symlink-escape
// holes the lexical check could not see). Empty `root` is vacuously false (we
// never accept a bypass-plan path when we couldn't resolve a containment
// root).
bool path_is_under_root(const std::string& path, const std::string& root) {
    if (path.empty() || root.empty())
        return false;
    std::error_code path_ec;
    std::error_code root_ec;
    fs::path norm_path = fs::weakly_canonical(path, path_ec);
    fs::path norm_root = fs::weakly_canonical(root, root_ec);
    if (path_ec || norm_path.empty())
        norm_path = fs::path(path).lexically_normal();
    if (root_ec || norm_root.empty())
        norm_root = fs::path(root).lexically_normal();
    auto root_it = norm_root.begin();
    auto path_it = norm_path.begin();
    for (; root_it != norm_root.end() && path_it != norm_path.end(); ++root_it, ++path_it) {
        if (*root_it != *path_it)
            return false;
    }
    return root_it == norm_root.end();
}

bool is_traversal_safe_destination(const std::string& path, const std::string& model_folder,
                                   const std::string& downloads_dir) {
    if (path_has_unsafe_components(path))
        return false;
    // Platform-trusted absolute mount roots (e.g. Emscripten /opfs/) are
    // sandboxed by the platform itself — accept verbatim once unsafe
    // components have been ruled out above. This is the bypass-planner
    // analog of the planner-side exception in safe_descriptor_path_under.
    if (is_platform_trusted_absolute_prefix(path))
        return true;
    // Require lexical containment under at least one known-safe root:
    // either the per-model folder (direct-write destinations) or the
    // shared archive-staging downloads dir (extraction-bearing files).
    if (path_is_under_root(path, model_folder))
        return true;
    if (path_is_under_root(path, downloads_dir))
        return true;
    return false;
}

std::vector<proto_plan_file> files_from_plan(const rav1::DownloadPlanResult& plan,
                                             const std::string& model_folder,
                                             const std::string& downloads_dir) {
    std::vector<proto_plan_file> files;
    files.reserve(static_cast<size_t>(plan.files_size()));
    for (const auto& input : plan.files()) {
        // security-privacy-storage-network-001:
        // DownloadPlanResult.files can originate from rac_download_plan_proto
        // (trusted, already validated by destination_from_model_file) OR from
        // a caller-supplied DownloadStartRequest.plan_files that bypasses
        // planning. The traversal-safe check defends the bypass path by
        // requiring containment under model_folder or the downloads staging
        // dir, in addition to rejecting '..'/'.'/empty components.
        const std::string& destination = input.destination_path();
        if (!is_traversal_safe_destination(destination, model_folder, downloads_dir)) {
            RAC_LOG_WARNING(LOG_TAG,
                            "Skipping plan entry with unsafe destination_path '%s' "
                            "(not contained under model_folder='%s' or downloads_dir='%s'; "
                            "security-privacy-storage-network-001).",
                            destination.c_str(), model_folder.c_str(), downloads_dir.c_str());
            continue;
        }

        proto_plan_file file;
        file.url = input.file().url();
        file.destination_path = destination;
        file.storage_key = input.storage_key();
        file.expected_bytes = input.expected_bytes();
        file.checksum_sha256 = input.checksum_sha256();
        file.requires_extraction = input.requires_extraction();
        file.is_resume_candidate = input.is_resume_candidate();
        file.filename = input.file().filename();
        if (!file.filename.empty() && !is_safe_path_segment(file.filename)) {
            RAC_LOG_WARNING(LOG_TAG,
                            "Replacing unsafe plan filename '%s' with URL-derived basename "
                            "(security-privacy-storage-network-001).",
                            file.filename.c_str());
            file.filename.clear();
        }
        if (file.filename.empty()) {
            file.filename = get_filename(file.url.c_str());
        }
        files.push_back(std::move(file));
    }
    return files;
}

}  // namespace
#endif  // RAC_HAVE_PROTOBUF

// =============================================================================
// POST-EXTRACTION MODEL PATH FINDING (ported from Swift ExtractionService)
// =============================================================================

/**
 * Find a single model file in a directory, searching recursively up to max_depth levels.
 * Ported from Swift's ExtractionService.findSingleModelFile().
 */
static bool find_single_model_file(const char* directory, int depth, int max_depth, char* out_path,
                                   size_t path_size) {
    if (depth >= max_depth)
        return false;

    DIR* dir = opendir(directory);
    if (!dir)
        return false;

    struct dirent* entry;
    std::string found_model;
    std::vector<std::string> subdirs;

    while ((entry = readdir(dir)) != nullptr) {
        // Skip . and ..
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        // Skip hidden files and macOS resource forks
        if (entry->d_name[0] == '.')
            continue;

        std::string full_path = std::string(directory) + "/" + entry->d_name;

        struct stat st;
        if (stat(full_path.c_str(), &st) != 0)
            continue;

        if (S_ISREG(st.st_mode)) {
            // Check if this is a model file
            const char* dot = strrchr(entry->d_name, '.');
            if (dot && is_model_extension(dot + 1)) {
                found_model = full_path;
                break;  // Found it
            }
        } else if (S_ISDIR(st.st_mode)) {
            subdirs.push_back(full_path);
        }
    }
    closedir(dir);

    if (!found_model.empty()) {
        snprintf(out_path, path_size, "%s", found_model.c_str());
        return true;
    }

    // Recursively check subdirectories
    for (const auto& subdir : subdirs) {
        if (find_single_model_file(subdir.c_str(), depth + 1, max_depth, out_path, path_size)) {
            return true;
        }
    }

    return false;
}

/**
 * Find the nested directory (single visible subdirectory) in an extracted archive.
 * Ported from Swift's ExtractionService.findNestedDirectory().
 *
 * Common pattern: archive contains one subdirectory with all the files.
 * e.g., sherpa-onnx archives extract to: extractedDir/vits-xxx/
 */
static std::string find_nested_directory(const char* extracted_dir) {
    DIR* dir = opendir(extracted_dir);
    if (!dir)
        return extracted_dir;

    struct dirent* entry;
    std::vector<std::string> visible_dirs;

    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        // Skip hidden files and macOS resource forks
        if (entry->d_name[0] == '.')
            continue;
        if (strncmp(entry->d_name, "._", 2) == 0)
            continue;

        std::string full_path = std::string(extracted_dir) + "/" + entry->d_name;

        struct stat st;
        if (stat(full_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            visible_dirs.push_back(full_path);
        }
    }
    closedir(dir);

    // If there's exactly one visible subdirectory, return it
    if (visible_dirs.size() == 1) {
        return visible_dirs[0];
    }

    if (visible_dirs.size() > 1) {
        RAC_LOG_WARNING(LOG_TAG,
                        "find_nested_directory: found %zu subdirectories in '%s', "
                        "falling back to root (expected exactly 1)",
                        visible_dirs.size(), extracted_dir);
    }

    return extracted_dir;
}

// =============================================================================
// PUBLIC API — DOWNLOAD ORCHESTRATION
// =============================================================================

#ifdef RAC_HAVE_PROTOBUF
extern "C" rac_result_t
rac_download_set_progress_proto_callback(rac_download_proto_progress_callback_fn callback,
                                         void* user_data) {
    if (t_progress_callback_depth > 0) {
        return RAC_ERROR_INVALID_STATE;
    }
    struct SetterWaiterScope {
        SetterWaiterScope() {
            g_progress_callback_setter_waiters.fetch_add(1, std::memory_order_acq_rel);
        }
        ~SetterWaiterScope() {
            g_progress_callback_setter_waiters.fetch_sub(1, std::memory_order_acq_rel);
        }
    } setter_waiter_scope;
    std::lock_guard<std::mutex> lock(progress_sink().mutex);
    auto& sink = progress_sink();
    sink.callback = callback;
    sink.user_data = user_data;
    if (!callback) {
        sink.pending.clear();
        // Free ring memory once no subscriber remains. Leaving the ring
        // allocated on clear would otherwise pin up to 32 serialized
        // DownloadProgress buffers for the lifetime of the process.
        for (auto& slot : sink.bytes_ring) {
            std::string().swap(slot);
        }
        sink.ring_index = 0;
    }
    return RAC_SUCCESS;
}

namespace rac::download {

int progress_callback_setter_waiters_for_test() {
    return g_progress_callback_setter_waiters.load(std::memory_order_acquire);
}

void set_partial_delete_failure_for_test(bool fail) {
    g_fail_partial_delete_for_test.store(fail, std::memory_order_release);
}

}  // namespace rac::download

// Builds a DownloadPlanResult from a DownloadPlanRequest. Factored out of
// rac_download_plan_proto so rac_download_start_proto can compute the same
// plan internally when the caller starts a download without a
// separately-approved plan (DownloadStartRequest.plan is optional -- absent
// means "plan and start in one call").
void build_download_plan(const rav1::DownloadPlanRequest& request, rav1::DownloadPlanResult& result) {
    std::string model_id = request.model_id();
    if (model_id.empty() && request.has_model()) {
        model_id = request.model().id();
    }
    result.set_model_id(model_id);
    result.set_storage_namespace(request.storage_namespace());
    result.set_required_free_bytes_after_download(request.required_free_bytes_after_download());

    if (model_id.empty()) {
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_ARGUMENT);
        result.mutable_error()->set_message("model_id is required");
        return;
    }
    if (!request.has_model()) {
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_ARGUMENT);
        result.mutable_error()->set_message("model metadata is required for download planning");
        return;
    }

    const rav1::ModelInfo& model = request.model();

    // ModelInfo.expected_files (top-level) was deleted: the artifact oneof is
    // the only declaration of bundle shape now. Compute the effective
    // expected-files manifest by walking the oneof -- single_file/archive
    // expose their own expected_files, and multi_file synthesises a
    // files-only manifest from its descriptors so the per-descriptor
    // download loop below picks up the real URLs each ModelFileDescriptor
    // carries (mirrors artifact_expected_files_proto.cpp's resolution order).
    rav1::ExpectedModelFiles effective_expected_files;
    bool has_effective_expected_files = false;
    switch (model.artifact_case()) {
        case rav1::ModelInfo::kSingleFile:
            if (model.single_file().has_expected_files()) {
                effective_expected_files = model.single_file().expected_files();
                has_effective_expected_files = true;
            }
            break;
        case rav1::ModelInfo::kArchive:
            if (model.archive().has_expected_files()) {
                effective_expected_files = model.archive().expected_files();
                has_effective_expected_files = true;
            }
            break;
        case rav1::ModelInfo::kMultiFile:
            if (model.multi_file().files_size() > 0) {
                effective_expected_files.mutable_files()->CopyFrom(model.multi_file().files());
                has_effective_expected_files = true;
            }
            break;
        default:
            break;
    }

    // A model can be registered as an archive artifact (ZIP/TAR) whose download
    // URL carries no archive file extension — e.g. a Google Drive / CDN link
    // that ends in a query string ("...&export=download&confirm=t"). The URL
    // sniff (rac_archive_type_from_path) only catches the extension case, so
    // consult the registered artifact metadata as the authoritative signal and
    // fall back to it below when the URL itself is opaque.
    //
    // model.artifact_type() (top-level, restating the oneof) was reserved --
    // the archive oneof arm's own .type() below is now the only signal.
    const rac_archive_type_t registered_archive_type = [&]() -> rac_archive_type_t {
        if (model.has_archive()) {
            switch (model.archive().type()) {
                case rav1::ARCHIVE_TYPE_ZIP:
                    return RAC_ARCHIVE_TYPE_ZIP;
                case rav1::ARCHIVE_TYPE_TAR_GZ:
                    return RAC_ARCHIVE_TYPE_TAR_GZ;
                case rav1::ARCHIVE_TYPE_TAR_BZ2:
                    return RAC_ARCHIVE_TYPE_TAR_BZ2;
                case rav1::ARCHIVE_TYPE_TAR_XZ:
                    return RAC_ARCHIVE_TYPE_TAR_XZ;
                default:
                    break;
            }
        }
        return RAC_ARCHIVE_TYPE_NONE;
    }();

    rac_inference_framework_t framework = proto_framework_to_c(model.framework());
    if (framework == RAC_FRAMEWORK_UNKNOWN) {
        framework = RAC_FRAMEWORK_LLAMACPP;
        result.add_warnings("unknown framework; using llama.cpp storage path");
    }
    rac_model_format_t format = proto_format_to_c(model.format());

    char model_folder[4096];
    rac_result_t path_rc = rac_model_paths_get_model_folder(model_id.c_str(), framework,
                                                            model_folder, sizeof(model_folder));
    if (path_rc != RAC_SUCCESS) {
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), path_rc);
        result.mutable_error()->set_message("failed to compute model storage path");
        return;
    }

    // Network/progress accounting is the exact transport byte count. Storage
    // planning is tracked separately because an archive's declared extracted
    // total can exceed the bytes fetched over HTTP.
    int64_t total_bytes = 0;
    int64_t total_storage_bytes = 0;
    bool all_sizes_known = true;
    // Set when a NON-archive file's size cannot be resolved (no catalog size and
    // the HEAD probe failed). Archive members are intentionally left unsized
    // (we don't pre-size the extracted tree), so their unknown size must NOT
    // trip the fail-closed storage gate — only a genuinely unsized plain file
    // does, since we cannot bound the disk it will consume.
    bool unsized_nonarchive_file = false;
    // Set when a HEAD size probe was rejected with 401/403 — the size is unknown
    // because access was denied (missing HF token / private repo), not because
    // the server omitted Content-Length. Lets the fail-closed gate surface the
    // actionable auth cause instead of a generic "size unknown".
    bool head_auth_denied = false;
    bool any_extraction = false;
    bool invalid_existing_bytes = false;
    std::string model_checksum = model.has_checksum_sha256() ? model.checksum_sha256() : "";

    if (has_effective_expected_files && effective_expected_files.files_size() > 0) {
        for (const auto& file : effective_expected_files.files()) {
            std::string url = file.url();
            if (url.empty() && !model.download_url().empty() && file.has_relative_path() &&
                !file.relative_path().empty()) {
                url = model.download_url();
                if (!url.empty() && url.back() != '/') {
                    url += "/";
                }
                url += file.relative_path();
            }

            if (!looks_like_http_url(url)) {
                result.set_can_start(false);
                rac::foundation::populate_sdk_error(result.mutable_error(),
                                                    RAC_ERROR_INVALID_ARGUMENT);
                result.mutable_error()->set_message("invalid or missing file URL");
                return;
            }

            rac_archive_type_t archive_type;
            bool requires_extraction =
                rac_archive_type_from_path(url.c_str(), &archive_type) == RAC_TRUE;
            any_extraction = any_extraction || requires_extraction;

            int64_t expected_bytes = file.has_size_bytes() ? file.size_bytes() : 0;
            if (expected_bytes <= 0 && !requires_extraction) {
                // Multi-file NPU/VLM bundles register without per-file sizes.
                // Probe the server (HEAD → Content-Length) so the pre-flight
                // storage gate can size the bundle before any bytes land.
                int32_t head_status = 0;
                int64_t probed = http_head_content_length(url, &head_status);
                if (probed > 0) {
                    expected_bytes = probed;
                } else if (head_status == 401 || head_status == 403) {
                    head_auth_denied = true;
                }
            }
            if (expected_bytes > 0) {
                total_bytes += expected_bytes;
                total_storage_bytes += expected_bytes;
            } else {
                all_sizes_known = false;
                if (!requires_extraction) {
                    unsized_nonarchive_file = true;
                }
            }
            std::string checksum = transport_checksum_from_descriptor(file);
            if (!request.skip_checksum_verification() && checksum.empty()) {
                result.add_warnings(
                    "checksum verification requested but a file checksum is missing");
            }
            append_planned_file(&result, file, model_folder, model_id, url, expected_bytes,
                                checksum, requires_extraction, false);
            rav1::DownloadFilePlan* planned = result.mutable_files(result.files_size() - 1);
            if (seed_resume_candidate(planned, expected_bytes,
                                      request.validate_existing_bytes())) {
                invalid_existing_bytes = true;
            }
        }
    } else {
        std::string url = model.download_url();
        if (!looks_like_http_url(url)) {
            result.set_can_start(false);
            rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_ARGUMENT);
            result.mutable_error()->set_message("model.download_url must be an http(s) URL");
            return;
        }

        rac_bool_t needs_extraction = RAC_FALSE;
        char destination[4096];
        rac_result_t dest_rc =
            rac_download_compute_destination(model_id.c_str(), url.c_str(), framework, format,
                                             destination, sizeof(destination), &needs_extraction);
        if (dest_rc != RAC_SUCCESS) {
            result.set_can_start(false);
            rac::foundation::populate_sdk_error(result.mutable_error(), dest_rc);
            result.mutable_error()->set_message("failed to compute download destination");
            return;
        }

        // The URL carried no archive extension (rac_download_compute_destination
        // resolved a direct-to-model-folder path) but the model is registered as
        // an archive artifact. Re-stage to the shared downloads temp dir and force
        // extraction so the bundle is unpacked into the per-model folder — mirrors
        // the archive branch of rac_download_compute_destination.
        if (needs_extraction == RAC_FALSE && registered_archive_type != RAC_ARCHIVE_TYPE_NONE) {
            char downloads_dir[4096];
            if (rac_model_paths_get_downloads_directory(downloads_dir, sizeof(downloads_dir)) ==
                RAC_SUCCESS) {
                std::string stem = get_filename_stem(url.c_str());
                if (stem.empty()) {
                    stem = model_id;
                }
                const std::string model_stem = safe_filename_stem(model_id);
                const std::string archive_stem = safe_filename_stem(stem);
                snprintf(destination, sizeof(destination), "%s/%s-%s.%s", downloads_dir,
                         model_stem.c_str(), archive_stem.c_str(),
                         rac_archive_type_extension(registered_archive_type));
                needs_extraction = RAC_TRUE;
            }
        }

        rav1::ModelFileDescriptor descriptor;
        descriptor.set_url(url);
        descriptor.set_filename(get_filename(url.c_str()));
        descriptor.set_destination_path(destination);

        int64_t expected_bytes = model.download_size_bytes();
        if (needs_extraction == RAC_FALSE) {
            // For a direct (non-archive) file the server's Content-Length is the
            // ground truth for both the pre-flight storage gate and the
            // post-finalize size guard. The caller's download_size_bytes is
            // frequently a stale catalog estimate — or a RAM/memory hint wrongly
            // copied into the field — that can exceed the real file by more than
            // the guard's 20% slack and trip it after an otherwise successful
            // download. Probe HEAD and prefer a definitive Content-Length when it
            // disagrees with the caller value beyond that slack (mirrors the
            // multi-file resolver's "prefer the fresh total over a stale caller
            // download_size_bytes" rule in register_model_from_url.cpp). When
            // HEAD omits Content-Length (gzip/transfer-encoding, or a server that
            // won't declare it) keep the caller value so legitimate size-unknown
            // files still plan.
            int32_t head_status = 0;
            int64_t probed = http_head_content_length(url, &head_status);
            if (probed > 0) {
                const bool disagrees_beyond_guard_slack =
                    expected_bytes <= 0 || probed * 5 < expected_bytes * 4 ||
                    expected_bytes * 5 < probed * 4;
                if (disagrees_beyond_guard_slack) {
                    expected_bytes = probed;
                }
            } else if (expected_bytes <= 0 && (head_status == 401 || head_status == 403)) {
                head_auth_denied = true;
            }
        }
        if (expected_bytes > 0) {
            descriptor.set_size_bytes(expected_bytes);
            total_bytes += expected_bytes;
            total_storage_bytes += expected_bytes;
        } else {
            all_sizes_known = false;
            if (needs_extraction == RAC_FALSE) {
                unsized_nonarchive_file = true;
            }
        }
        descriptor.set_is_optional(false);  // files are required by default; explicit for clarity
        any_extraction = needs_extraction == RAC_TRUE;
        if (!request.skip_checksum_verification() && model_checksum.empty()) {
            result.add_warnings("checksum verification requested but model checksum is missing");
        }
        append_planned_file(&result, descriptor, model_folder, model_id, url, expected_bytes,
                            model_checksum, any_extraction, false);
        result.mutable_files(0)->set_destination_path(destination);
        if (seed_resume_candidate(result.mutable_files(0), expected_bytes,
                                  request.validate_existing_bytes())) {
            invalid_existing_bytes = true;
        }
    }

    if (!all_sizes_known) {
        // A curated multi-file registration can carry an exact aggregate
        // download_size_bytes even when an older persisted descriptor has no
        // per-file size. Treat that aggregate as the storage-planning bound
        // when every known descriptor fits inside it and leaves a positive
        // byte budget for the unknown files. This keeps planning
        // deterministic when a transient HEAD request omits Content-Length,
        // while preserving per-file expected_bytes == 0 (and therefore never
        // applying a made-up per-file size/checksum guard).
        const int64_t declared_total_bytes = model.download_size_bytes();
        if (declared_total_bytes > total_bytes) {
            total_bytes = declared_total_bytes;
            total_storage_bytes = std::max(total_storage_bytes, declared_total_bytes);
            unsized_nonarchive_file = false;
            result.add_warnings(
                "one or more per-file sizes are unknown; using model download_size_bytes for "
                "storage planning");
        } else {
            total_bytes = 0;
            total_storage_bytes = 0;
            result.add_warnings("one or more file sizes are unknown");
        }
    }

    // Starting a download IS resuming it: any valid partial on disk is always
    // picked up (resume_existing was deleted, there is no opt-out).
    int64_t resume_from = 0;
    if (result.files_size() > 0) {
        // Partial bytes are in the ".part" sidecar until the writer's finalize
        // rename; probe it, not the (not-yet-existing) final path.
        resume_from = partial_size_or_zero(result.files(0).destination_path());
        if (result.files(0).expected_bytes() > 0 &&
            resume_from > result.files(0).expected_bytes()) {
            resume_from = 0;
        }
    }

    // Free space: prefer the value the SDK supplied; otherwise query the
    // device filesystem directly so the gate works even when the app passes
    // nothing (the common case for the NPU bundles).
    int64_t available_bytes = request.available_storage_bytes();
    if (available_bytes <= 0) {
        available_bytes = filesystem_available_bytes(model_folder);
    }

    // Resumable bytes already on disk don't need to be re-downloaded, so they
    // count toward the space we still have to find.
    int64_t required_bytes = total_storage_bytes > 0 ? total_storage_bytes : total_bytes;
    if (required_bytes > 0) {
        if (resume_from > 0 && resume_from < required_bytes) {
            required_bytes -= resume_from;
        }
        // Headroom so we never fill the disk to the last byte (FS metadata,
        // extraction temp space, other writers): max(128 MiB, 3% of payload).
        int64_t margin = std::max<int64_t>(128LL * 1024 * 1024, required_bytes / 33);
        required_bytes += margin;
        if (request.required_free_bytes_after_download() > 0) {
            required_bytes += request.required_free_bytes_after_download();
        }
    }

    // Disk-space gate. The original gate only fired when BOTH the free-space
    // figure AND the total payload size were known (> 0), so a failed FS query
    // (available_bytes <= 0) OR an unknown total (total_bytes == 0 because a
    // plain file's size could not be resolved even after a HEAD probe) let the
    // download proceed unchecked — which fills the device and strands a partial.
    // Make the gate FAIL-CLOSED for non-trivial downloads: refuse when we cannot
    // prove there is room, rather than optimistically starting.
    //
    // Two scoping guards keep the fail-closed from over-refusing:
    //   - Archive members are intentionally left unsized (we don't pre-size the
    //     extracted tree); their unknown size is expected, so an archive-only
    //     unknown total keeps the prior permissive behavior. Only a genuinely
    //     unsized PLAIN file (unsized_nonarchive_file) trips the unknown-total
    //     refusal, because there we truly cannot bound the disk consumed.
    //   - WASM/MEMFS reports available_bytes == -1 (no POSIX statvfs) and the
    //     browser enforces its own quota, so BOTH storage fail-closed arms are
    //     scoped to native platforms. There is no device filesystem here to fill
    //     and no figure to compare against, so refusing an unsized plain file
    //     protects nothing — it only converts a download that would have
    //     succeeded into a hard failure with no request issued, which is exactly
    //     how every bare .gguf in the web catalogue came to look like a dead
    //     artifact. The browser is the authority on its own quota and reports a
    //     real quota error if the write does not fit.
    const bool free_space_known = available_bytes > 0;
#if defined(__EMSCRIPTEN__)
    const bool require_free_space = false;
    const bool require_plain_file_size = false;
#else
    const bool require_free_space = true;
    const bool require_plain_file_size = true;
#endif
    if (invalid_existing_bytes) {
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_STATE);
        result.mutable_error()->set_message("existing partial bytes exceed expected byte count");
        result.set_failure_reason(runanywhere::v1::DOWNLOAD_FAILURE_REASON_OVERSIZE_PARTIAL_BYTES);
    } else if (result.files_size() == 0) {
        result.set_can_start(false);
    } else if (unsized_nonarchive_file && head_auth_denied) {
        // Access was denied, not merely unsized. Worth refusing on every
        // platform: the download itself is going to fail the same way, and the
        // caller has something actionable to do about it.
        //
        // failure_reason stays UNSPECIFIED: DownloadFailureReason has no
        // authentication value, and every one it does have is a storage or
        // partial-bytes condition. Borrowing INSUFFICIENT_STORAGE here would be
        // read literally downstream — the Web SDK maps that reason to a
        // retryable storage error, so a denied token would render as "free up
        // space" beside a Retry that reproduces the denial exactly. With the
        // field unset the SDKs fall back to the RAC_ERROR_AUTHENTICATION_FAILED
        // code and this message, which name the real cause and the real fix.
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(),
                                            RAC_ERROR_AUTHENTICATION_FAILED);
        result.mutable_error()->set_message(
            "authentication failed while checking the download — check your Hugging Face "
            "token / repo access, then try again.");
    } else if (unsized_nonarchive_file && require_plain_file_size) {
        // A plain (non-archive) file has an unknown size — on a device we cannot
        // size the storage gate for it, so refuse rather than risk filling the
        // disk. The caller can retry once the server exposes a Content-Length.
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INSUFFICIENT_STORAGE);
        result.mutable_error()->set_message(
            "Cannot verify there is enough storage: the total download size is unknown (the "
            "server did not report a file size). Try again later or check the model source.");
        result.set_failure_reason(runanywhere::v1::DOWNLOAD_FAILURE_REASON_INSUFFICIENT_STORAGE);
    } else if (unsized_nonarchive_file) {
        // Browser target: start with the size unknown. Progress is indeterminate
        // until the response declares a length, which is the honest state and is
        // what every SDK's unknown-total path already renders.
        result.add_warnings("download size is unknown; progress will be indeterminate");
        result.set_can_start(true);
    } else if (total_bytes > 0 && require_free_space && !free_space_known) {
        // We know the payload is non-trivial but could not read free space —
        // fail closed instead of proceeding blind.
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INSUFFICIENT_STORAGE);
        result.mutable_error()->set_message(
            "Cannot verify there is enough storage to download this model (about " +
            human_size(total_bytes) +
            "): free space could not be determined. Free up space and try again.");
        result.set_failure_reason(runanywhere::v1::DOWNLOAD_FAILURE_REASON_INSUFFICIENT_STORAGE);
    } else if (free_space_known && required_bytes > 0 && required_bytes > available_bytes) {
        result.set_can_start(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INSUFFICIENT_STORAGE);
        result.mutable_error()->set_message(
            "Not enough storage to download this model: it needs about " +
            human_size(total_bytes) + " but only " + human_size(available_bytes) +
            " is free on the device. Free up space and try again.");
        result.set_failure_reason(runanywhere::v1::DOWNLOAD_FAILURE_REASON_INSUFFICIENT_STORAGE);
    } else {
        result.set_can_start(result.files_size() > 0);
    }
    result.set_total_bytes(total_bytes);
    result.set_requires_extraction(any_extraction);
    result.set_can_resume(resume_from > 0);
    result.set_resume_from_bytes(resume_from);
}

extern "C" rac_result_t rac_download_plan_proto(const uint8_t* request_bytes, size_t request_size,
                                                rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (!request_bytes || request_size == 0) {
        return parse_failure(out_result, "DownloadPlanRequest bytes are required");
    }

    rav1::DownloadPlanRequest request;
    if (!request.ParseFromArray(request_bytes, static_cast<int>(request_size))) {
        return parse_failure(out_result, "failed to parse DownloadPlanRequest");
    }

    rac::infra::model_registry::ArtifactWriteLease artifact_write;
    rav1::DownloadPlanResult result;
    build_download_plan(request, result);
    return serialize_proto_to_buffer(result, out_result);
}

extern "C" rac_result_t rac_download_start_proto(const uint8_t* request_bytes, size_t request_size,
                                                 rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (!request_bytes || request_size == 0) {
        return parse_failure(out_result, "DownloadStartRequest bytes are required");
    }

    rav1::DownloadStartRequest request;
    if (!request.ParseFromArray(request_bytes, static_cast<int>(request_size))) {
        return parse_failure(out_result, "failed to parse DownloadStartRequest");
    }

    // Before the plan, which can wait for the server while another account starts.
    const uint32_t telemetry_run = rac_telemetry_current_run();
    rac::infra::model_registry::ArtifactWriteLease artifact_write;
    rav1::DownloadStartResult result;
    std::string model_id =
        request.model_id().empty() ? request.plan().model_id() : request.model_id();
    result.set_model_id(model_id);

    if (model_id.empty()) {
        result.set_accepted(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_ARGUMENT);
        result.mutable_error()->set_message("model_id is required");
        return serialize_proto_to_buffer(result, out_result);
    }

    // DownloadStartRequest.plan is optional: ABSENT (the common path) means
    // plan internally and start in one call; PRESENT means execute this
    // exact previously-approved plan. Either way the executed plan is echoed
    // back on the result so a one-call caller still gets the byte numbers.
    rav1::DownloadPlanResult computed_plan;
    const rav1::DownloadPlanResult* plan = nullptr;
    if (request.has_plan()) {
        plan = &request.plan();
    } else {
        rav1::DownloadPlanRequest plan_request;
        plan_request.set_model_id(model_id);
        uint8_t* model_proto_bytes = nullptr;
        size_t model_proto_size = 0;
        if (rac_model_registry_get_proto(rac_get_model_registry(), model_id.c_str(),
                                         &model_proto_bytes, &model_proto_size) == RAC_SUCCESS &&
            model_proto_bytes) {
            plan_request.mutable_model()->ParseFromArray(model_proto_bytes,
                                                          static_cast<int>(model_proto_size));
            rac_model_registry_proto_free(model_proto_bytes);
        }
        build_download_plan(plan_request, computed_plan);
        plan = &computed_plan;
    }
    *result.mutable_plan() = *plan;

    if (plan->files_size() == 0 || !plan->can_start()) {
        result.set_accepted(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_ARGUMENT);
        result.mutable_error()->set_message("start request requires a startable plan");
        return serialize_proto_to_buffer(result, out_result);
    }
    if (rac_http_transport_is_registered() == RAC_FALSE) {
        result.set_accepted(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_ADAPTER_NOT_SET);
        result.mutable_error()->set_message("no HTTP transport adapter registered");
        return serialize_proto_to_buffer(result, out_result);
    }

    // Idempotent start: if a non-terminal task already exists for this
    // model_id, return the in-flight task instead of spawning a duplicate
    // worker. Fixes SWIFT-IOS-001 (double-tap of Get cancelling the first
    // download) at the commons layer so every SDK gets the same guarantee.
    //
    // Starting a download IS resuming it now (there is no separate resume
    // verb), so a second start call for a model_id already in flight must
    // always coalesce onto the existing task rather than spawn a second
    // worker writing to the same destination file.
    {
        std::lock_guard<std::mutex> lock(proto_state().mutex);
        for (const auto& entry : proto_state().tasks) {
            const auto& existing = entry.second;
            if (!existing || existing->model_id != model_id)
                continue;
            std::lock_guard<std::mutex> task_lock(existing->mutex);
            const auto state = existing->progress.state();
            const bool active = state == rav1::DOWNLOAD_STATE_PENDING ||
                                state == rav1::DOWNLOAD_STATE_DOWNLOADING ||
                                state == rav1::DOWNLOAD_STATE_EXTRACTING ||
                                state == rav1::DOWNLOAD_STATE_RESUMING;
            if (active && existing->cancel_requested.load()) {
                // It only ends as cancelled. A second worker would write to the same file.
                result.set_accepted(false);
                rac::foundation::populate_sdk_error(result.mutable_error(),
                                                    RAC_ERROR_INVALID_STATE);
                result.mutable_error()->set_message(
                    "the cancelled download of this model has not stopped yet");
                return serialize_proto_to_buffer(result, out_result);
            }
            if (active) {
                result.set_accepted(true);
                result.set_task_id(existing->task_id);
                *result.mutable_initial_progress() = existing->progress;
                return serialize_proto_to_buffer(result, out_result);
            }
        }
    }

    auto task = std::make_shared<proto_download_task>();
    task->model_id = model_id;
    task->telemetry_run = telemetry_run;

    // Resolve the canonical per-model folder + archive structure from the
    // registry. The download plan stages archive-bearing files under the
    // shared `Downloads/` temp dir (so HTTP completion can write + verify
    // the raw archive before extraction), which makes `parent_path(first
    // file)` the shared `Downloads/` dir — NOT the per-model destination.
    //
    // Without this lookup, extraction target + reported `local_path`
    // collapse to `Downloads/` (shared) and the backend later tries to
    // load e.g. `Downloads/model.onnx` — fine for the first extracted
    // model (only one nested subdir in `Downloads/`), broken as soon as
    // two archive models have been extracted (`find_nested_directory`
    // falls back to the root because it sees multiple subdirs).
    //
    // Also drives the per-file destination-path containment
    // check performed by files_from_plan() below — must run BEFORE
    // files_from_plan() so the bypass-planner path validation has known-
    // safe roots to assert containment against.
    rac_model_info_t* model_registry_info = nullptr;
    if (rac_get_model(model_id.c_str(), &model_registry_info) == RAC_SUCCESS &&
        model_registry_info) {
        task->framework = model_registry_info->framework;
        task->format = model_registry_info->format;
        task->archive_structure = model_registry_info->artifact_info.archive_structure;
        rac_model_info_free(model_registry_info);
        model_registry_info = nullptr;
    }

    // Resolve the two known-safe roots BEFORE validating the
    // bypass-planner plan entries. files_from_plan() requires each
    // destination_path to be lexically rooted under model_folder OR under
    // downloads_dir (archive staging), in addition to rejecting '..'/'.'
    // components. The trusted planner always emits paths under one of
    // these roots, so any plan entry whose path falls outside both is a
    // bypass-planner attempt to write to an arbitrary filesystem location.
    //
    // When the framework cannot be resolved (model not registered yet, as
    // in the plan-then-start happy path), fall back to the parent
    // `{base}/RunAnywhere/Models/` root which is the lexical parent of
    // every per-framework model folder — this still rejects /etc/passwd
    // while admitting the trusted planner's outputs.
    std::string containment_model_folder;
    std::string containment_downloads_dir;
    std::string canonical_model_folder;
    if (task->framework != RAC_FRAMEWORK_UNKNOWN) {
        char model_folder_buf[4096];
        if (rac_model_paths_get_model_folder(model_id.c_str(), task->framework, model_folder_buf,
                                             sizeof(model_folder_buf)) == RAC_SUCCESS) {
            containment_model_folder = model_folder_buf;
            canonical_model_folder = model_folder_buf;
        }
    }
    if (containment_model_folder.empty()) {
        char models_dir_buf[4096];
        if (rac_model_paths_get_models_directory(models_dir_buf, sizeof(models_dir_buf)) ==
            RAC_SUCCESS) {
            containment_model_folder = models_dir_buf;
        }
    }
    {
        char downloads_dir_buf[4096];
        if (rac_model_paths_get_downloads_directory(downloads_dir_buf, sizeof(downloads_dir_buf)) ==
            RAC_SUCCESS) {
            containment_downloads_dir = downloads_dir_buf;
        }
    }
    if (containment_model_folder.empty() && containment_downloads_dir.empty()) {
        // Without any resolved root we cannot safely admit caller-supplied
        // absolute paths; reject the start request rather than fall back
        // to the syntactic-only check (which accepted /etc/passwd).
        result.set_accepted(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_STATE);
        result.mutable_error()->set_message(
            "start request rejected: cannot resolve a model-folder or downloads-dir root "
            "to validate plan destination paths against (security-privacy-storage-network-001)");
        return serialize_proto_to_buffer(result, out_result);
    }

    task->files = files_from_plan(*plan, containment_model_folder, containment_downloads_dir);
    // files_from_plan() defensively skips entries with traversal-unsafe
    // destination paths (security-privacy-storage-network-001). If every
    // entry in the plan was skipped, reject the start request rather than
    // proceeding into UB on the empty task->files vector below.
    if (task->files.empty()) {
        result.set_accepted(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_PATH);
        result.mutable_error()->set_message(
            "start request rejected: every plan entry has a traversal-unsafe destination path");
        return serialize_proto_to_buffer(result, out_result);
    }
    task->task_id = "download-proto-" + std::to_string(proto_state().next_task_id.fetch_add(1));
    task->resume_token = make_resume_token(task->task_id, model_id);

    if (!canonical_model_folder.empty()) {
        // Keep the canonical per-model root even when the first descriptor is
        // nested (for example context/model.bin plus a root manifest). Using
        // first_dest.parent_path() in that case publishes the nested directory
        // as local_path and makes the root manifest invisible to loaders.
        task->model_folder_path = canonical_model_folder;
    }

    if (task->model_folder_path.empty()) {
        // Unregistered/bypass-planner fallback: use the first file's parent.
        fs::path first_dest(task->files.front().destination_path);
        if (first_dest.has_parent_path()) {
            task->model_folder_path = first_dest.parent_path().string();
        }
    }
    if (task->model_folder_path.empty()) {
        task->model_folder_path = ".";
    }

    // Starting a download IS resuming it: unconditionally pick up any valid
    // on-disk partial bytes rather than gating on a resume flag/verb.
    int64_t resume_from = plan->resume_from_bytes();
    {
        int64_t actual_size = 0;
        if (resume_from <= 0) {
            // Partial bytes live in the ".part" sidecar until finalize.
            resume_from = partial_size_or_zero(task->files.front().destination_path);
        }
        std::string resume_error;
        if (!validate_resume_offset(task->files.front(), resume_from, false, &actual_size,
                                    &resume_error)) {
            result.set_accepted(false);
            rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_STATE);
            result.mutable_error()->set_message(resume_error);
            return serialize_proto_to_buffer(result, out_result);
        }
        if (actual_size > resume_from) {
            if (task->files.front().expected_bytes > 0 &&
                actual_size > task->files.front().expected_bytes) {
                result.set_accepted(false);
                rac::foundation::populate_sdk_error(result.mutable_error(),
                                                    RAC_ERROR_INVALID_STATE);
                result.mutable_error()->set_message(
                    "existing partial bytes exceed expected byte count");
                result.set_failure_reason(
                    runanywhere::v1::DOWNLOAD_FAILURE_REASON_OVERSIZE_PARTIAL_BYTES);
                return serialize_proto_to_buffer(result, out_result);
            }
            resume_from = actual_size;
        }
    }

    // The registry is updated on completion by default; skip_registry_update
    // opts OUT (staging flows).
    task->update_registry_on_completion = !request.skip_registry_update();

    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->last_partial_bytes = resume_from;
    }
    set_task_progress(
        task, resume_from > 0 ? rav1::DOWNLOAD_STATE_RESUMING : rav1::DOWNLOAD_STATE_PENDING,
        resume_from, plan->total_bytes(), 0,
        task->files.front().storage_key, "", "");
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        task->running = true;
    }
    {
        std::lock_guard<std::mutex> lock(proto_state().mutex);
        proto_state().tasks[task->task_id] = task;
    }

    result.set_accepted(true);
    result.set_task_id(task->task_id);
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        *result.mutable_initial_progress() = task->progress;
    }

    // Persist the durable folder manifest BEFORE bytes flow so a process
    // death mid-download still leaves a restorable identity on disk: the
    // cold-launch / lookup-miss restore re-registers the entry as incomplete
    // and a pull/download by id resumes from the partial bytes. Best-effort —
    // a metadata write must never block the download itself.
    (void)rac::infra::model_manifest::persist(rac_get_model_registry(), task->model_id.c_str());

    start_proto_download_worker(task, resume_from);

    emit_progress(task);
    return serialize_proto_to_buffer(result, out_result);
}

extern "C" rac_result_t rac_download_cancel_proto(const uint8_t* request_bytes, size_t request_size,
                                                  rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (!request_bytes || request_size == 0) {
        return parse_failure(out_result, "DownloadCancelRequest bytes are required");
    }

    rav1::DownloadCancelRequest request;
    if (!request.ParseFromArray(request_bytes, static_cast<int>(request_size))) {
        return parse_failure(out_result, "failed to parse DownloadCancelRequest");
    }

    rac::infra::model_registry::ArtifactWriteLease artifact_write;
    rav1::DownloadCancelResult result;
    result.set_task_id(request.task_id());
    result.set_model_id(request.model_id());

    auto task = find_task(request.task_id(), request.model_id());
    if (!task) {
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_NOT_FOUND);
        result.mutable_error()->set_message("download task not found");
        return serialize_proto_to_buffer(result, out_result);
    }

    int64_t deleted = 0;
    int64_t preserved_bytes = 0;
    bool was_running = false;
    bool already_cancelled = false;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        if (!task->running && task->progress.state() == rav1::DOWNLOAD_STATE_COMPLETED) {
            result.set_task_id(task->task_id);
            result.set_model_id(task->model_id);
            rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_INVALID_STATE);
            result.mutable_error()->set_message("download task already completed");
            return serialize_proto_to_buffer(result, out_result);
        }
        already_cancelled =
            !task->running && task->progress.state() == rav1::DOWNLOAD_STATE_CANCELLED;
        task->cancel_requested.store(true);
        // A cancel that timed out is sent again, or the shutdown sends one. Neither takes back
        // that the bytes have to go.
        if (request.delete_partial_bytes()) {
            task->delete_partial_on_cancel = true;
        }
        was_running = task->running;
        result.set_task_id(task->task_id);
        result.set_model_id(task->model_id);
    }

    bool worker_observed_stop = !was_running;
    if (was_running && t_progress_callback_depth > 0) {
        // Inside a progress callback the sink lock is held, so the worker
        // cannot drain: when the callback runs on the worker itself it cannot
        // return until the callback does, and when it runs on another thread
        // the worker may be blocked emitting through the same sink lock.
        // Record the cancellation and let the worker finish teardown after the
        // callback unwinds instead of waiting for it here.
        int64_t partial = 0;
        if (!request.delete_partial_bytes()) {
            std::lock_guard<std::mutex> lock(task->mutex);
            partial = task->last_partial_bytes;
        }
        result.set_was_running(true);
        result.set_partial_bytes_deleted(0);
        result.set_partial_bytes_preserved(!request.delete_partial_bytes() && partial > 0);
        return serialize_proto_to_buffer(result, out_result);
    }
    if (was_running) {
        std::unique_lock<std::mutex> lock(task->mutex);
        // Honor the cv.wait_for return value. If the worker
        // doesn't drain within the timeout, the partial_bytes_*/deleted
        // fields below would be stale (initial 0 or a pre-cancel snapshot)
        // and the worker may still race ahead to delete the partial file
        // after we returned `partial_bytes_preserved=true`. Surface the
        // failure to the caller instead of lying about a clean cancel.
        worker_observed_stop =
            task->cv.wait_for(lock, std::chrono::seconds(2), [&task] { return !task->running; });
        if (worker_observed_stop) {
            deleted = task->last_deleted_bytes;
            preserved_bytes = task->last_partial_bytes;
        }
    } else {
        if (already_cancelled) {
            if (request.delete_partial_bytes()) {
                int64_t total_bytes = 0;
                int32_t file_index = 0;
                int64_t existing_bytes = 0;
                std::string storage_key;
                std::string local_path;
                bool parallel_accounting = false;
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    total_bytes = task->progress.total_bytes();
                    file_index = task->progress.current_file_index();
                    existing_bytes = task->progress.bytes_downloaded();
                    storage_key = task->progress.storage_key();
                    local_path = task->progress.local_path();
                    parallel_accounting = !task->parallel_file_done.empty() &&
                                          task->parallel_file_done.size() == task->files.size();
                }
                int64_t current_deleted = 0;
                const bool track_current = !parallel_accounting && file_index >= 0 &&
                    static_cast<size_t>(file_index) < task->files.size();
                deleted = delete_planned_partials(
                    task, true,
                    track_current ? static_cast<size_t>(file_index) : SIZE_MAX,
                    track_current ? &current_deleted : nullptr);
                int64_t retained_bytes = existing_bytes;
                if (parallel_accounting) {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    retained_bytes = 0;
                    for (size_t i = 0; i < task->parallel_file_done.size() &&
                                       i < task->parallel_file_bytes.size();
                         ++i) {
                        if (!task->parallel_file_done[i]) {
                            const int64_t accounted =
                                std::max<int64_t>(task->parallel_file_bytes[i], 0);
                            const int64_t remaining =
                                i < task->files.size()
                                    ? partial_size_or_zero(task->files[i].destination_path)
                                    : 0;
                            task->parallel_file_bytes[i] =
                                std::min(accounted, std::max<int64_t>(remaining, 0));
                        }
                        retained_bytes += std::max<int64_t>(task->parallel_file_bytes[i], 0);
                    }
                } else {
                    retained_bytes = std::max<int64_t>(0, existing_bytes - current_deleted);
                }
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    task->last_deleted_bytes = deleted;
                    task->last_partial_bytes = retained_bytes;
                }
                if (retained_bytes != existing_bytes) {
                    set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED, retained_bytes,
                                      total_bytes, file_index, storage_key, local_path,
                                      "download cancelled");
                }
            } else {
                // No sidecars changed; leave stored progress and last_partial_bytes intact.
                for (const auto& file : task->files) {
                    preserved_bytes += partial_size_or_zero(file.destination_path);
                }
            }
        } else {
            int64_t total_bytes = 0;
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                total_bytes = task->progress.total_bytes();
            }
            if (request.delete_partial_bytes()) {
                deleted = delete_planned_partials(task, true);
                for (const auto& file : task->files) {
                    preserved_bytes += partial_size_or_zero(file.destination_path);
                }
            } else if (!task->files.empty()) {
                // Partial bytes live in the ".part" sidecar until finalize; probe /
                // delete it, not the final path.
                preserved_bytes = partial_size_or_zero(task->files.front().destination_path);
            }
            {
                std::lock_guard<std::mutex> lock(task->mutex);
                task->last_deleted_bytes = deleted;
                task->last_partial_bytes = preserved_bytes;
            }
            set_task_progress(task, rav1::DOWNLOAD_STATE_CANCELLED,
                              preserved_bytes, total_bytes, 0,
                              task->files.empty() ? "" : task->files.front().storage_key, "",
                              "download cancelled");
            emit_progress(task);
        }
    }

    if (!worker_observed_stop) {
        result.set_was_running(true);
        result.set_partial_bytes_deleted(0);
        result.set_partial_bytes_preserved(false);
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_TIMEOUT);
        result.mutable_error()->set_message("cancel timed out waiting for worker to drain");
        return serialize_proto_to_buffer(result, out_result);
    }

    result.set_was_running(was_running);
    result.set_partial_bytes_deleted(deleted);
    result.set_partial_bytes_preserved(!request.delete_partial_bytes() && preserved_bytes > 0);
    return serialize_proto_to_buffer(result, out_result);
}

// DownloadResumeRequest / DownloadResumeResult were deleted from
// idl/download_service.proto: starting a download IS resuming it now
// (rac_download_start_proto{model_id} continues from any valid on-disk
// partial, and a second start call for the same model_id coalesces onto the
// transfer already in flight). This ABI entry point has no request/result
// proto shape left to parse into, so it is retired to a stub. Callers should
// use rac_download_start_proto for both the initial start and any resume.
extern "C" rac_result_t rac_download_resume_proto(const uint8_t* request_bytes, size_t request_size,
                                                  rac_proto_buffer_t* out_result) {
    (void)request_bytes;
    (void)request_size;
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    return rac_proto_buffer_set_error(
        out_result, RAC_ERROR_NOT_IMPLEMENTED,
        "rac_download_resume_proto is retired -- rac_download_start_proto resumes automatically");
}

extern "C" rac_result_t rac_download_progress_poll_proto(const uint8_t* request_bytes,
                                                         size_t request_size,
                                                         rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (!request_bytes || request_size == 0) {
        return parse_failure(out_result, "DownloadSubscribeRequest bytes are required");
    }

    rav1::DownloadSubscribeRequest request;
    if (!request.ParseFromArray(request_bytes, static_cast<int>(request_size))) {
        return parse_failure(out_result, "failed to parse DownloadSubscribeRequest");
    }

    auto task = find_task(request.task_id(), request.model_id());
    if (!task) {
        return rac_proto_buffer_set_error(out_result, RAC_ERROR_NOT_FOUND,
                                          "download task not found");
    }

    rav1::DownloadProgress progress;
    {
        std::lock_guard<std::mutex> lock(task->mutex);
        progress = task->progress;
    }
    return serialize_proto_to_buffer(progress, out_result);
}

// Erase proto_state().tasks entries whose worker has
// reached a terminal state. Without this hook the map grows for every
// successful, cancelled, or failed download — the SDK has no other way to
// release the per-task slot since rac_download_cancel_proto / _resume_proto
// must continue to resolve a task by id after its worker exits.
extern "C" rac_result_t rac_download_cleanup_terminal_tasks_proto(size_t* out_purged_count) {
    size_t purged = 0;
    {
        std::lock_guard<std::mutex> lock(proto_state().mutex);
        for (auto it = proto_state().tasks.begin(); it != proto_state().tasks.end();) {
            const auto& task = it->second;
            bool terminal = false;
            if (task) {
                std::lock_guard<std::mutex> tlock(task->mutex);
                const auto state = task->progress.state();
                terminal = !task->running && (state == rav1::DOWNLOAD_STATE_COMPLETED ||
                                              state == rav1::DOWNLOAD_STATE_FAILED ||
                                              state == rav1::DOWNLOAD_STATE_CANCELLED);
            } else {
                terminal = true;  // null shared_ptr — drop the slot
            }
            if (terminal) {
                it = proto_state().tasks.erase(it);
                ++purged;
            } else {
                ++it;
            }
        }
    }
    if (out_purged_count) {
        *out_purged_count = purged;
    }
    return RAC_SUCCESS;
}
#else
extern "C" rac_result_t
rac_download_set_progress_proto_callback(rac_download_proto_progress_callback_fn, void*) {
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

extern "C" rac_result_t rac_download_plan_proto(const uint8_t*, size_t,
                                                rac_proto_buffer_t* out_result) {
    if (out_result) {
        rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                   "protobuf support is not available");
    }
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

extern "C" rac_result_t rac_download_start_proto(const uint8_t*, size_t,
                                                 rac_proto_buffer_t* out_result) {
    if (out_result) {
        rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                   "protobuf support is not available");
    }
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

extern "C" rac_result_t rac_download_cancel_proto(const uint8_t*, size_t,
                                                  rac_proto_buffer_t* out_result) {
    if (out_result) {
        rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                   "protobuf support is not available");
    }
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

extern "C" rac_result_t rac_download_resume_proto(const uint8_t*, size_t,
                                                  rac_proto_buffer_t* out_result) {
    if (out_result) {
        rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                   "protobuf support is not available");
    }
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

extern "C" rac_result_t rac_download_progress_poll_proto(const uint8_t*, size_t,
                                                         rac_proto_buffer_t* out_result) {
    if (out_result) {
        rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                   "protobuf support is not available");
    }
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

extern "C" rac_result_t rac_download_cleanup_terminal_tasks_proto(size_t* out_purged_count) {
    if (out_purged_count) {
        *out_purged_count = 0;
    }
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}
#endif

// =============================================================================
// PUBLIC API — POST-EXTRACTION MODEL PATH FINDING
// =============================================================================

rac_result_t rac_find_model_path_after_extraction(const char* extracted_dir,
                                                  rac_archive_structure_t structure,
                                                  rac_inference_framework_t framework,
                                                  [[maybe_unused]] rac_model_format_t format,
                                                  char* out_path, size_t path_size) {
    if (!extracted_dir || !out_path || path_size == 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // For directory-based frameworks (ONNX), the directory itself is the model path
    if (rac_framework_uses_directory_based_models(framework) == RAC_TRUE) {
        // Check for nested directory pattern
        std::string nested = find_nested_directory(extracted_dir);
        snprintf(out_path, path_size, "%s", nested.c_str());
        return RAC_SUCCESS;
    }

    // Handle based on archive structure
    switch (structure) {
        case RAC_ARCHIVE_STRUCTURE_SINGLE_FILE_NESTED: {
            // Look for a single model file, possibly in a subdirectory (up to 2 levels deep)
            if (find_single_model_file(extracted_dir, 0, 2, out_path, path_size)) {
                return RAC_SUCCESS;
            }
            // Fallback: return extracted dir
            snprintf(out_path, path_size, "%s", extracted_dir);
            return RAC_SUCCESS;
        }

        case RAC_ARCHIVE_STRUCTURE_NESTED_DIRECTORY: {
            // Common pattern: archive contains one subdirectory with all the files
            std::string nested = find_nested_directory(extracted_dir);
            snprintf(out_path, path_size, "%s", nested.c_str());
            return RAC_SUCCESS;
        }

        case RAC_ARCHIVE_STRUCTURE_DIRECTORY_BASED: {
            // Directory-based archives (SmolVLM tarball, multi-file ONNX bundles)
            // contain several artifacts at the extraction root. Register the
            // folder so `rac_model_paths_resolve_artifact` can assign primary
            // vs mmproj roles. Picking the first .gguf here often selects
            // mmproj and breaks VLM load ("primary model not found").
            snprintf(out_path, path_size, "%s", extracted_dir);
            return RAC_SUCCESS;
        }

        case RAC_ARCHIVE_STRUCTURE_UNKNOWN:
        default: {
            // Try to find a model file first
            if (find_single_model_file(extracted_dir, 0, 2, out_path, path_size)) {
                return RAC_SUCCESS;
            }
            // Check for nested directory
            std::string nested = find_nested_directory(extracted_dir);
            snprintf(out_path, path_size, "%s", nested.c_str());
            return RAC_SUCCESS;
        }
    }
}

// =============================================================================
// PUBLIC API — UTILITY FUNCTIONS
// =============================================================================

rac_result_t rac_download_compute_destination(const char* model_id, const char* download_url,
                                              rac_inference_framework_t framework,
                                              [[maybe_unused]] rac_model_format_t format,
                                              char* out_path, size_t path_size,
                                              rac_bool_t* out_needs_extraction) {
    if (!model_id || !download_url || !out_path || path_size == 0 || !out_needs_extraction) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // Check if extraction is needed
    rac_archive_type_t archive_type;
    bool needs_extraction = rac_archive_type_from_path(download_url, &archive_type) == RAC_TRUE;
    *out_needs_extraction = needs_extraction ? RAC_TRUE : RAC_FALSE;

    if (needs_extraction) {
        // Temp path in downloads directory
        char downloads_dir[4096];
        rac_result_t result =
            rac_model_paths_get_downloads_directory(downloads_dir, sizeof(downloads_dir));
        if (result != RAC_SUCCESS)
            return result;

        std::string ext = get_file_extension(download_url);
        std::string stem = get_filename_stem(download_url);
        if (stem.empty())
            stem = model_id;

        snprintf(out_path, path_size, "%s/%s%s%s", downloads_dir, stem.c_str(),
                 ext.empty() ? "" : ".", ext.empty() ? "" : ext.c_str());
    } else {
        // Direct to model folder
        char model_folder[4096];
        rac_result_t result = rac_model_paths_get_model_folder(model_id, framework, model_folder,
                                                               sizeof(model_folder));
        if (result != RAC_SUCCESS)
            return result;

        std::string ext = get_file_extension(download_url);
        std::string stem = get_filename_stem(download_url);
        if (stem.empty())
            stem = model_id;

        snprintf(out_path, path_size, "%s/%s%s%s", model_folder, stem.c_str(),
                 ext.empty() ? "" : ".", ext.empty() ? "" : ext.c_str());
    }

    return RAC_SUCCESS;
}

rac_bool_t rac_download_requires_extraction(const char* download_url) {
    if (!download_url)
        return RAC_FALSE;

    rac_archive_type_t type;
    return rac_archive_type_from_path(download_url, &type);
}

int32_t rac_download_progress_percent(float overall_progress, int64_t bytes_downloaded,
                                      int64_t total_bytes) {
    auto clamp_pct = [](double raw) -> int32_t {
        if (raw < 0.0) {
            return 0;
        }
        if (raw > 100.0) {
            return 100;
        }
        return static_cast<int32_t>(std::lround(raw));
    };

    if (std::isfinite(overall_progress) && overall_progress >= 0.0f && overall_progress <= 1.0f) {
        return clamp_pct(static_cast<double>(overall_progress) * 100.0);
    }
    if (total_bytes > 0 && bytes_downloaded >= 0) {
        return clamp_pct(100.0 * static_cast<double>(bytes_downloaded) /
                         static_cast<double>(total_bytes));
    }
    return 0;
}

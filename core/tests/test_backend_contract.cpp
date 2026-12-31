/**
 * @file test_backend_contract.cpp
 * @brief The requests every SDK sends to the backend, checked on the wire.
 *
 * The core owns the endpoint paths, the methods, the header rules and the
 * bodies; a binding only carries the bytes. A fake HTTP transport stands in for
 * the network and records what the real two-phase init sends:
 *
 *   POST /api/v1/auth/sdk/authenticate       apikey, no bearer
 *   POST /api/v1/auth/sdk/refresh            apikey, no bearer
 *   POST /api/v1/devices/register            bearer required
 *   GET  /api/v1/model-assignments/for-sdk   apikey + bearer
 *   POST /api/v2/sdk/telemetry/{modality}    bearer with a key, open without
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "infrastructure/device/device_registration_internal.h"
#include "infrastructure/device/rac_device_live_state_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#include "infrastructure/network/auth_session_internal.h"
#include "rac/core/rac_core.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/device/rac_device_manager.h"
#include "rac/infrastructure/download/rac_download_orchestrator.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/http/rac_http_transport.h"
#include "rac/infrastructure/model_management/rac_model_assignment.h"
#include "rac/infrastructure/model_management/rac_model_paths.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/infrastructure/network/rac_auth_manager.h"
#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"
#include "rac/lifecycle/rac_sdk_init.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "download_service.pb.h"
#include "model_types.pb.h"
#include "sdk_events.pb.h"
#include "sdk_init.pb.h"
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                                       \
    do {                                                                                         \
        ++test_count;                                                                            \
        if (!(cond)) {                                                                           \
            ++fail_count;                                                                        \
            std::fprintf(stderr, "  FAIL: %s (%s:%d) - %s\n", label, __FILE__, __LINE__, #cond); \
        } else {                                                                                 \
            std::fprintf(stdout, "  ok:   %s\n", label);                                         \
        }                                                                                        \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

using ::runanywhere::v1::SDKEnvironment;
using ::runanywhere::v1::SdkInitPhase1Request;
using ::runanywhere::v1::SdkInitResult;

constexpr const char* kBaseUrl = "https://backend.contract.test";
constexpr const char* kApiKey = "contract-test-api-key";

struct SentRequest {
    std::string method;
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    bool requires_auth = false;
    std::string base_url;  // what a binding can read while it sends
    std::string token;

    bool has_header(const char* name) const { return headers.count(name) > 0; }
    std::string header(const char* name) const {
        const auto it = headers.find(name);
        return it == headers.end() ? "" : it->second;
    }
    bool body_has(const char* text) const { return body.find(text) != std::string::npos; }
};

std::vector<SentRequest> g_http;       // sent by the core through the transport
std::vector<SentRequest> g_device;     // handed to the binding's device callback
std::vector<SentRequest> g_telemetry;  // handed to the binding's telemetry callback
bool g_callback_shuts_down = false;    // a second shutdown while the first one sends
int g_token_lifetime_seconds = 3600;
bool g_telemetry_fails = false;  // the binding cannot send a batch
bool g_registration_fails = false;

enum class Answer { kTokens, kRefused, kBusy, kMissing, kMalformed, kEmptyToken, kUnreachable };
Answer g_authenticate_answer = Answer::kTokens;
Answer g_refresh_answer = Answer::kTokens;
Answer g_assignments_answer = Answer::kTokens;
// The bindings that send inside the telemetry or device callback read the token there.
bool g_callback_reads_token = false;
const char* g_sign_out_during = nullptr;  // the app signs out before this path is answered
bool g_backend_knows_device = true;
bool g_backend_says_registered = true;  // an older one leaves the field out
bool g_delete_fails = false;  // the secure storage cannot delete
// Each runs once, inside the callback.
std::function<void()> g_on_contract_event;
std::function<void()> g_on_device_info;
std::function<void()> g_on_device_post;
std::function<void()> g_on_set_registered;
std::function<void()> g_on_flag_read;
int g_registered = 0;  // how often the platform stored that the device is registered
bool g_registered_flag = false;
bool g_flag_is_kept = false;       // whether the platform can read that again
bool g_flag_cannot_clear = false;  // it can only be set
std::function<void()> g_on_refresh;
std::function<void()> g_on_authenticate;
std::function<void()> g_on_assignments;
std::function<void()> g_on_size_request;
std::function<void()> g_on_download;  // on the thread of the download

const SentRequest* find_http(const std::string& path) {
    for (const auto& request : g_http) {
        if (request.url.rfind(kBaseUrl + path, 0) == 0)
            return &request;
    }
    return nullptr;
}

size_t count_http(const std::string& path) {
    size_t count = 0;
    for (const auto& request : g_http) {
        if (request.url.rfind(kBaseUrl + path, 0) == 0)
            ++count;
    }
    return count;
}

size_t count_telemetry(const char* event_type) {
    size_t count = 0;
    for (const auto& batch : g_telemetry) {
        if (batch.body_has(event_type))
            ++count;
    }
    return count;
}

std::string token_response(const char* access_token) {
    const std::string registered =
        std::string(",\"device_registered\":") + (g_backend_knows_device ? "true" : "false");
    return std::string("{\"access_token\":\"") + access_token +
           "\",\"refresh_token\":\"refresh-token\",\"device_id\":\"backend-device\","
           "\"organization_id\":\"org\",\"token_type\":\"bearer\",\"expires_in\":" +
           std::to_string(g_token_lifetime_seconds) +
           (g_backend_says_registered ? registered : "") + "}";
}

rac_result_t fake_download(void*, const rac_http_request_t*, rac_http_body_chunk_fn, void*,
                           rac_http_response_t* response) {
    if (const auto hook = std::exchange(g_on_download, nullptr))
        hook();
    response->status = 404;
    return RAC_SUCCESS;
}

rac_result_t fake_send(void*, const rac_http_request_t* request, rac_http_response_t* response) {
    SentRequest sent;
    sent.method = request->method;
    sent.url = request->url;
    for (size_t i = 0; i < request->header_count; ++i) {
        sent.headers[request->headers[i].name] = request->headers[i].value;
    }
    if (request->body_bytes && request->body_len > 0) {
        sent.body.assign(reinterpret_cast<const char*>(request->body_bytes), request->body_len);
    }
    g_http.push_back(sent);
    if (sent.method == "HEAD") {
        if (const auto hook = std::exchange(g_on_size_request, nullptr))
            hook();
    }
    if (g_sign_out_during && sent.url.find(g_sign_out_during) != std::string::npos)
        rac_auth_clear();

    std::string body = "{\"models\":[]}";
    Answer answer = Answer::kTokens;
    if (sent.url.find("/model-assignments/") != std::string::npos) {
        if (const auto hook = std::exchange(g_on_assignments, nullptr))
            hook();
        answer = g_assignments_answer;
        body = R"({"models":[{"id":"assigned-model","name":"Assigned"},
                             {"id":"second-model","name":"Assigned too"}]})";
    }
    if (sent.url.find("/auth/sdk/authenticate") != std::string::npos) {
        if (const auto hook = std::exchange(g_on_authenticate, nullptr))
            hook();
        answer = g_authenticate_answer;
        body = token_response("access-token");
    } else if (sent.url.find("/auth/sdk/refresh") != std::string::npos) {
        if (const auto hook = std::exchange(g_on_refresh, nullptr))
            hook();
        answer = g_refresh_answer;
        g_token_lifetime_seconds = 3600;
        body = token_response("refreshed-token");
    }
    if (answer == Answer::kUnreachable)
        return RAC_ERROR_NETWORK_ERROR;
    if (answer == Answer::kMalformed)
        body = "not json";
    if (answer == Answer::kEmptyToken)
        body = token_response("");
    response->status = answer == Answer::kRefused   ? 401
                       : answer == Answer::kBusy    ? 503
                       : answer == Answer::kMissing ? 404
                                                    : 200;
    response->body_len = body.size();
    response->body_bytes = static_cast<uint8_t*>(std::malloc(body.size()));
    if (!response->body_bytes)
        return RAC_ERROR_OUT_OF_MEMORY;
    std::memcpy(response->body_bytes, body.data(), body.size());
    return RAC_SUCCESS;
}

void fake_device_info(rac_device_registration_info_t* info, void*) {
    if (const auto hook = std::exchange(g_on_device_info, nullptr))
        hook();
    info->device_id = "contract-device";
    info->device_model = "Contract Model";
    info->device_name = "Contract Device";
    info->platform = "ios";
    info->os_version = "1.0";
}

const char* fake_device_id(void*) {
    return "contract-device";
}

rac_bool_t fake_is_registered(void*) {
    if (const auto hook = std::exchange(g_on_flag_read, nullptr))
        hook();
    if (!g_flag_is_kept || !g_registered_flag)
        return RAC_FALSE;
    rac_state_set_device_registered(true);  // as the desktop does
    return RAC_TRUE;
}

void fake_set_registered(rac_bool_t registered, void*) {
    if (registered == RAC_FALSE) {
        g_registered_flag = g_flag_cannot_clear && g_registered_flag;
        return;
    }
    if (const auto hook = std::exchange(g_on_set_registered, nullptr))
        hook();
    g_registered_flag = true;
    ++g_registered;
}

rac_result_t fake_device_post(const char* endpoint, const char* json, rac_bool_t requires_auth,
                              rac_device_http_response_t* response, void*) {
    SentRequest sent;
    sent.url = endpoint;
    sent.body = json;
    sent.requires_auth = requires_auth == RAC_TRUE;
    if (g_callback_reads_token) {
        const char* token = rac_sdk_get_fresh_access_token();
        sent.token = token ? token : "";
    }
    g_device.push_back(sent);
    if (const auto hook = std::exchange(g_on_device_post, nullptr))
        hook();
    if (g_registration_fails) {
        response->result = RAC_ERROR_SERVER_ERROR;
        response->status_code = 500;
        return RAC_SUCCESS;
    }
    response->result = RAC_SUCCESS;
    response->status_code = 200;
    response->response_body = "{\"device_id\":\"backend-device\"}";
    return RAC_SUCCESS;
}

void fake_telemetry_post(void* manager, const char* endpoint, const char* json, size_t length,
                         rac_bool_t requires_auth) {
    SentRequest sent;
    sent.url = endpoint;
    sent.body.assign(json, length);
    sent.requires_auth = requires_auth == RAC_TRUE;
    if (g_callback_shuts_down) {
        rac_state_shutdown();
    }
    if (sent.body_has("contract.event")) {
        if (const auto hook = std::exchange(g_on_contract_event, nullptr))
            hook();
    }
    sent.base_url = rac_state_get_base_url();
    if (g_callback_reads_token) {
        const char* token = rac_sdk_get_fresh_access_token();
        sent.token = token ? token : "";
    }
    if (g_telemetry_fails) {
        rac_telemetry_manager_http_complete(static_cast<rac_telemetry_manager_t*>(manager),
                                            RAC_FALSE, nullptr, "no HTTP yet");
        return;
    }
    g_telemetry.push_back(sent);
    rac_telemetry_manager_http_complete(static_cast<rac_telemetry_manager_t*>(manager), RAC_TRUE,
                                        nullptr, nullptr);
}

// Secure storage that outlives an SDK lifetime, like a Keychain.
std::map<std::string, std::string> g_secure_storage;
std::function<void()> g_on_secure_write;
int g_secure_storage_calls = 0;

int fake_secure_store(const char* key, const char* value, void*) {
    ++g_secure_storage_calls;
    if (const auto hook = std::exchange(g_on_secure_write, nullptr))
        hook();
    g_secure_storage[key] = value;
    return 0;
}

int fake_secure_retrieve(const char* key, char* out, size_t size, void*) {
    ++g_secure_storage_calls;
    const auto it = g_secure_storage.find(key);
    if (it == g_secure_storage.end())
        return RAC_ERROR_FILE_NOT_FOUND;
    if (it->second.size() >= size)
        return RAC_ERROR_BUFFER_TOO_SMALL;
    std::memcpy(out, it->second.c_str(), it->second.size() + 1);
    return static_cast<int>(it->second.size());
}

int fake_secure_delete(const char* key, void*) {
    ++g_secure_storage_calls;
    if (const auto hook = std::exchange(g_on_secure_write, nullptr))
        hook();
    if (g_delete_fails)
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    g_secure_storage.erase(key);
    return 0;
}

bool g_platform_storage_is_locked = false;
bool g_platform_storage_is_read_only = false;
std::function<void()> g_on_platform_store;
std::function<void()> g_on_platform_load;
/** Runs once, while the platform logs a message with this text. */
struct {
    const char* text = "";
    std::function<void()> hook;
} g_on_log;

/** The core gets the same storage from the platform, which only keeps that the device is
 *  registered, and the backend says nothing about that. */
void use_platform_storage() {
    g_flag_is_kept = true;
    g_backend_says_registered = false;
    static rac_platform_adapter_t adapter = {};
    adapter.secure_get = [](const char* key, char** out, void*) -> rac_result_t {
        if (const auto hook = std::exchange(g_on_platform_load, nullptr))
            hook();
        if (g_platform_storage_is_locked)
            return RAC_ERROR_SECURE_STORAGE_FAILED;
        const auto it = g_secure_storage.find(key);
        if (it == g_secure_storage.end())
            return RAC_ERROR_FILE_NOT_FOUND;
        *out = rac_strdup(it->second.c_str());
        return RAC_SUCCESS;
    };
    adapter.secure_set = [](const char* key, const char* value, void*) -> rac_result_t {
        if (const auto hook = std::exchange(g_on_platform_store, nullptr))
            hook();
        if (g_platform_storage_is_locked || g_platform_storage_is_read_only)
            return RAC_ERROR_SECURE_STORAGE_FAILED;
        g_secure_storage[key] = value;
        return RAC_SUCCESS;
    };
    adapter.log = [](rac_log_level_t, const char*, const char* message, void*) {
        if (!std::strstr(message, g_on_log.text))
            return;
        if (const auto hook = std::exchange(g_on_log.hook, nullptr))
            hook();
    };
    rac_set_platform_adapter(&adapter);
}

/** One SDK lifetime: the real two-phase init against the fakes above. */
class SdkSession {
   public:
    SdkSession(SDKEnvironment environment, const char* api_key, const char* base_url = kBaseUrl)
        : base_url_(base_url) {
        g_http.clear();
        g_device.clear();
        g_telemetry.clear();
        g_authenticate_answer = Answer::kTokens;
        g_refresh_answer = Answer::kTokens;
        g_assignments_answer = Answer::kTokens;
        g_callback_reads_token = false;
        g_backend_knows_device = true;
        rac_state_shutdown();

        // Some bindings restore the stored account before phase 1.
        const rac_secure_storage_t storage = {fake_secure_store, fake_secure_retrieve,
                                              fake_secure_delete, nullptr};
        rac_auth_init(&storage);
        rac_auth_load_stored_tokens();

        transport_.request_send = fake_send;
        transport_.request_stream = fake_download;
        rac_http_transport_register(&transport_, nullptr);

        rac_device_callbacks_t device = {};
        device.get_device_info = fake_device_info;
        device.get_device_id = fake_device_id;
        device.is_registered = fake_is_registered;
        device.set_registered = fake_set_registered;
        device.http_post = fake_device_post;
        rac_device_manager_set_callbacks(&device);

        const bool production = environment == ::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION;
        make_manager(production ? RAC_ENV_PRODUCTION : RAC_ENV_DEVELOPMENT);
        start(environment, api_key);
    }

    /** The two phases, with the telemetry manager this session has. */
    void start(SDKEnvironment environment, const char* api_key) {
        start_phase_1(environment, api_key);

        g_telemetry_fails = false;  // the bindings configure HTTP between the phases
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        rac_sdk_init_phase2_proto(nullptr, 0, &out);
        check_success(out, "phase 2 succeeds");
        rac_telemetry_manager_flush(telemetry_);
    }

    void start_phase_1(SDKEnvironment environment, const char* api_key) {
        rac_proto_buffer_t out = run_phase_1(environment, api_key);
        check_success(out, "phase 1 succeeds");
    }

    rac_proto_buffer_t run_phase_1(SDKEnvironment environment, const char* api_key) {
        SdkInitPhase1Request request;
        request.set_environment(environment);
        request.set_api_key(api_key);
        request.set_base_url(base_url_);
        request.set_device_id("contract-device");
        request.set_platform("ios");
        request.set_sdk_version("0.0.0");
        const std::string bytes = request.SerializeAsString();
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        rac_sdk_init_phase1_proto(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(),
                                  &out);
        return out;
    }

    void set_base_url(const char* base_url) { base_url_ = base_url; }

    void replace_manager() {
        rac_events_set_telemetry_sink(nullptr);
        rac_telemetry_manager_destroy(telemetry_);
        make_manager(RAC_ENV_DEVELOPMENT);
    }

    ~SdkSession() {
        rac_events_set_telemetry_sink(nullptr);
        rac_telemetry_manager_destroy(telemetry_);
        rac_device_manager_clear_callbacks();
        rac_http_transport_register(nullptr, nullptr);
        rac_state_shutdown();
        rac_auth_init(nullptr);
        rac_model_assignment_clear_cache();
    }

    void send_telemetry() {
        g_telemetry.clear();
        track_event();
        flush_telemetry();
    }

    void track_event(const char* modality = "system", const char* type = "contract.event") {
        rac_telemetry_payload_t event = rac_telemetry_payload_default();
        event.id = "contract-event";
        event.event_type = type;
        event.modality = modality;
        rac_telemetry_manager_track(telemetry_, &event);
    }

    void flush_telemetry() const { rac_telemetry_manager_flush(telemetry_); }

    void attach_manager() { rac_events_set_telemetry_sink(telemetry_); }

    SdkSession(const SdkSession&) = delete;
    SdkSession& operator=(const SdkSession&) = delete;

   private:
    void make_manager(rac_environment_t environment) {
        telemetry_ = rac_telemetry_manager_create(environment, "contract-device", "ios", "0.0.0");
        rac_telemetry_manager_set_http_callback(telemetry_, fake_telemetry_post, telemetry_);
        attach_manager();
    }

    static void check_success(rac_proto_buffer_t& out, const char* label) {
        SdkInitResult result;
        CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)) &&
                  !result.has_error(),
              label);
        rac_proto_buffer_free(&out);
    }

    // The core keeps the pointer until the transport is unregistered.
    rac_http_transport_ops_t transport_ = {};
    rac_telemetry_manager_t* telemetry_ = nullptr;
    const char* base_url_;
};

/** What a binding calls to sign in or renew again. */
SdkInitResult retry_http() {
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_sdk_retry_http_proto(&out);
    SdkInitResult result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)),
          "the retry answers");
    rac_proto_buffer_free(&out);
    return result;
}

void check_sdk_headers(const SentRequest& request) {
    CHECK(request.header("X-Platform") == "ios", "names the platform");
    CHECK(request.has_header("X-SDK-Client"), "names the SDK");
    CHECK(request.has_header("X-SDK-Version"), "names the SDK version");
    CHECK(request.header("Content-Type") == "application/json", "sends JSON");
}

void run_authenticated_session() {
    std::fprintf(stdout, "-- with an API key --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);

    const SentRequest* auth = find_http("/api/v1/auth/sdk/authenticate");
    CHECK(auth != nullptr, "authenticates");
    if (auth) {
        CHECK(auth->method == "POST", "authenticate is a POST");
        CHECK(auth->header("apikey") == kApiKey, "authenticate sends the key as apikey");
        CHECK(!auth->has_header("Authorization"), "authenticate sends no bearer");
        CHECK(auth->body_has("\"api_key\"") && auth->body_has("\"platform\"") &&
                  auth->body_has("\"sdk_version\""),
              "authenticate body has the required fields");
        check_sdk_headers(*auth);
    }

    CHECK(g_device.size() == 1, "registers the device once");
    if (!g_device.empty()) {
        CHECK(g_device[0].url.find("/api/v1/devices/register") != std::string::npos,
              "register path");
        CHECK(g_device[0].requires_auth, "register asks for the bearer token");
        CHECK(g_device[0].body_has("\"device_info\""), "register body has device_info");
    }

    const SentRequest* assignments = find_http("/api/v1/model-assignments/for-sdk");
    CHECK(assignments != nullptr, "fetches model assignments");
    if (assignments) {
        CHECK(assignments->method == "GET", "model assignments is a GET");
        CHECK(assignments->header("Authorization") == "Bearer access-token",
              "model assignments sends the access token");
        CHECK(assignments->header("apikey") == kApiKey, "model assignments sends the key");
        check_sdk_headers(*assignments);
    }

    CHECK(!g_telemetry.empty(), "sends telemetry");
    for (const auto& batch : g_telemetry) {
        CHECK(batch.url.rfind("/api/v2/sdk/telemetry/", 0) == 0, "telemetry path");
        CHECK(batch.requires_auth, "telemetry asks for the bearer token");
        CHECK(batch.body_has("\"device_id\"") && batch.body_has("\"timestamp\"") &&
                  batch.body_has("\"events\""),
              "telemetry body has the required fields");
    }
}

void run_shutdown() {
    std::fprintf(stdout, "-- shutdown sends the last batch --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);

    g_telemetry.clear();
    g_callback_shuts_down = true;
    rac_state_shutdown();
    g_callback_shuts_down = false;
    CHECK(!g_telemetry.empty(), "the shutdown event is sent");
    for (const auto& batch : g_telemetry) {
        CHECK(batch.base_url == kBaseUrl, "a second shutdown leaves the URL to it");
    }
    CHECK(std::string(rac_state_get_base_url()).empty(), "then the URL is cleared");
    CHECK(std::string(rac_state_get_api_key()).empty(), "and the key");
}

void run_token_refresh(SDKEnvironment environment) {
    std::fprintf(stdout, "-- an expiring token is refreshed (environment %d) --\n", environment);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(environment, kApiKey);

    retry_http();

    const SentRequest* refresh = find_http("/api/v1/auth/sdk/refresh");
    CHECK(refresh != nullptr, "refreshes");
    if (refresh) {
        CHECK(refresh->method == "POST", "refresh is a POST");
        CHECK(refresh->header("apikey") == kApiKey, "refresh sends the key as apikey");
        CHECK(!refresh->has_header("Authorization"), "refresh sends no bearer");
        CHECK(refresh->body_has("\"refresh_token\":\"refresh-token\""),
              "refresh body has the refresh token");
    }
    const char* token = rac_auth_get_access_token();
    CHECK(token && std::string(token) == "refreshed-token", "the new token replaces the old one");
}

/** A token runs out while the app is up; the next request needs a new one. */
void run_token_renewal(const char* label, Answer refresh, Answer authenticate,
                       const char* expected_token, size_t expected_sign_ins) {
    std::fprintf(stdout, "-- renewal before a request: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    // Development sends every event at once.
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_http.clear();
    g_token_lifetime_seconds = 3600;
    g_refresh_answer = refresh;
    g_authenticate_answer = authenticate;
    g_callback_reads_token = true;

    session.send_telemetry();
    CHECK(!g_telemetry.empty() && g_telemetry.back().token == expected_token,
          "telemetry goes out with the right token");
    CHECK(!g_telemetry.empty() && g_telemetry.back().requires_auth,
          "and says it needs one, so without a token the binding does not send it");
    CHECK(count_http("/api/v1/auth/sdk/refresh") == 1, "one refresh");
    CHECK(count_http("/api/v1/auth/sdk/authenticate") == expected_sign_ins,
          "signs in with the key only when the refresh is refused");
    g_callback_reads_token = false;

    if (rac_auth_is_authenticated() && !rac_auth_needs_refresh()) {
        rac_sdk_get_fresh_access_token();
        CHECK(count_http("/api/v1/auth/sdk/refresh") == 1, "a fresh token is not renewed again");
    }
}

/** The backend does not answer as it should for a while. The account must survive that. */
void run_renewal_while_the_backend_is_down(const char* label, Answer refresh, Answer authenticate) {
    std::fprintf(stdout, "-- renewal while the backend is down: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_refresh_answer = refresh;
    g_authenticate_answer = authenticate;
    g_callback_reads_token = true;

    session.send_telemetry();
    CHECK(rac_auth_is_authenticated() && !g_secure_storage.empty(), "the account is kept");

    g_refresh_answer = Answer::kTokens;
    session.send_telemetry();
    CHECK(!g_telemetry.empty() && g_telemetry.back().token == "refreshed-token",
          "and the next batch renews the token");
}

/** Registering asks for a token, and the sign-in for it asks for a registration. */
void run_renewal_inside_a_registration() {
    std::fprintf(stdout, "-- renewal inside a device registration --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_device.clear();
    g_token_lifetime_seconds = 3600;
    g_refresh_answer = Answer::kRefused;
    g_backend_knows_device = false;
    g_callback_reads_token = true;

    CHECK(rac_device_manager_register_if_needed(RAC_ENV_PRODUCTION, nullptr) == RAC_SUCCESS,
          "the registration ends");
    CHECK(g_device.size() == 1, "one registration is sent");
    CHECK(!g_device.empty() && g_device[0].token == "access-token", "with the new token");
}

/**
 * The backend asks for a registration in the answer to a sign-in. A binding may
 * send it on another thread, which finds the new token about to run out.
 */
void run_renewal_on_another_thread_for_a_registration() {
    std::fprintf(stdout, "-- renewal on another thread for a device registration --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    rac_auth_clear();
    g_token_lifetime_seconds = 1;
    g_backend_knows_device = false;

    std::string token;
    std::promise<void> renewed;
    std::thread sender;
    bool in_time = false;
    g_on_device_info = [&] {
        sender = std::thread([&] {
            token = rac_sdk_get_fresh_access_token();
            renewed.set_value();
        });
        in_time = renewed.get_future().wait_for(std::chrono::seconds(2)) ==
                  std::future_status::ready;
    };
    retry_http();
    if (sender.joinable())
        sender.join();
    CHECK(in_time, "the registration gets its token");
    CHECK(token == "refreshed-token", "and it is the new one");
}

/** Telemetry needs a token while the start, or a retry, already renews it. */
void run_two_renewals_at_once() {
    std::fprintf(stdout, "-- two threads need a new token --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_http.clear();

    std::promise<void> renewing;
    g_on_refresh = [&renewing] {
        renewing.set_value();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    };
    std::thread retry([] { retry_http(); });
    renewing.get_future().wait();
    const char* token = rac_sdk_get_fresh_access_token();
    retry.join();
    CHECK(token && std::string(token) == "refreshed-token", "both use the new token");
    CHECK(count_http("/api/v1/auth/sdk/refresh") == 1, "which was asked for once");
}

/** Another thread reads the battery level while the backend asks for a registration. */
void run_registration_while_the_device_is_read() {
    std::fprintf(stdout, "-- registration while telemetry reads the device --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_device.clear();
    g_backend_knows_device = false;

    std::promise<void> reading;
    g_on_device_info = [&reading] {
        reading.set_value();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    };
    std::thread reader([] {
        rac_device_live_state_t live = {};
        rac_device_manager_sample_live_state(&live);
    });
    reading.get_future().wait();
    rac_auth_handle_authenticate_response(token_response("access-token").c_str());
    reader.join();
    CHECK(g_device.size() == 1, "the registration waits for the reader");
}

/** The app starts with another key while the device of the first account is registered. */
void run_switch_during_a_registration(const char* label, std::function<void()>& during,
                                      size_t expected_requests) {
    std::fprintf(stdout, "-- another key while %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_registered = 0;
    g_device.clear();
    during = [] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
    };
    CHECK(rac_device_manager_register_if_needed(RAC_ENV_DEVELOPMENT, nullptr) ==
              RAC_ERROR_CANCELLED,
          "the registration says it was stopped");
    CHECK(g_device.size() == expected_requests, "nothing is sent after the switch");
    CHECK(g_registered == 0, "the device does not count as registered for the other account");

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    CHECK(g_registered == 1, "until that one has registered it");
}

/** The desktop's callback reads the token itself, after another account can have started. */
void run_registration_knows_its_session() {
    std::fprintf(stdout, "-- the session of a device registration --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    const rac::auth::Session first = rac::auth::current_session();
    bool is_the_first = false;
    g_on_device_post = [&] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
        is_the_first =
            rac::device::registration_session() == first && first != rac::auth::current_session();
    };
    CHECK(rac_device_manager_register_if_needed(RAC_ENV_DEVELOPMENT, nullptr) ==
              RAC_ERROR_CANCELLED,
          "the registration says it was stopped");
    CHECK(is_the_first, "its callback gets the session that it belongs to");
    CHECK(rac::auth::access_token(first) == nullptr, "which has no token any more");
    CHECK(rac::device::registration_session() == rac::auth::Session{}, "and later there is none");
}

/** Starts with an empty storage and registers the device for the first account. */
void register_the_first_account() {
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    g_registered_flag = false;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    CHECK(g_device.size() == 1, "an account registers the device");
}

void run_registration_for_another_account() {
    std::fprintf(stdout, "-- the device is registered for another account --\n");
    register_the_first_account();
    {
        SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
        CHECK(g_device.empty() && rac_device_manager_is_registered() == RAC_TRUE,
              "which counts at its next start");
        rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
        CHECK(rac_device_manager_is_registered() == RAC_FALSE && !rac_state_is_device_registered(),
              "but not for another account");
        session.start(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
        CHECK(g_device.size() == 1, "which registers the device as well");
    }
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
        CHECK(g_device.size() == 1, "also after a restart of the app");
    }

    // An install from before the account was stored.
    g_secure_storage.clear();
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
        CHECK(g_device.empty(), "a registration from before the update counts");
    }
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
        CHECK(g_device.size() == 1, "for the first account only");
    }
}

/** The platform cannot store, read or clear what says for whom the device is registered. */
void run_registration_with_a_failing_storage() {
    std::fprintf(stdout, "-- a failing storage and another account --\n");
    register_the_first_account();
    g_flag_cannot_clear = true;
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
        CHECK(g_device.size() == 1, "it registers the device when the flag cannot be cleared");
    }
    g_flag_cannot_clear = false;

    register_the_first_account();
    g_platform_storage_is_locked = true;
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
        CHECK(g_device.size() == 1, "and when the account cannot be read");
        CHECK(!g_registered_flag, "the flag is not stored without its account");
        CHECK(rac_state_is_device_registered(), "but the device is registered for this run");
    }
    g_platform_storage_is_locked = false;
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
        CHECK(g_device.size() == 1, "so another account registers the device");
    }

    register_the_first_account();
    g_secure_storage["com.runanywhere.sdk.device.registeredAccount"] = "";
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
        CHECK(g_device.size() == 1, "also when an interrupted write left an empty one");
    }

    // An install from before the account was stored.
    register_the_first_account();
    g_secure_storage.clear();
    g_platform_storage_is_read_only = true;
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
        CHECK(!g_registered_flag, "nor is a flag from before the update kept without one");
    }
    g_platform_storage_is_read_only = false;
}

/** The app starts with another key while the platform reads for whom the device is registered. */
void run_switch_while_the_registration_is_read() {
    std::fprintf(stdout, "-- another key while the registration is read --\n");
    register_the_first_account();
    g_platform_storage_is_locked = true;  // the core has no account to compare yet
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_platform_storage_is_locked = false;
    g_registered_flag = true;
    g_on_platform_load = [] {
        rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
    };
    CHECK(rac_device_manager_is_registered() == RAC_FALSE, "it does not count for the new account");
    CHECK(g_on_platform_load == nullptr, "which starts in between");
    CHECK(!rac_state_is_device_registered(), "and has no device registered");
}

/** The same while the platform reads its flag, after the core has compared the account. */
void run_switch_while_the_flag_is_read() {
    std::fprintf(stdout, "-- another key while the flag is read --\n");
    register_the_first_account();
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_on_flag_read = [] {
        rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
    };
    CHECK(rac_device_manager_is_registered() == RAC_FALSE, "it does not count for the new account");
    CHECK(g_on_flag_read == nullptr && g_registered_flag, "which starts in between");
}

/** The app starts with another key while the account of a flag from before it is stored. */
void run_switch_while_an_older_registration_is_stored() {
    std::fprintf(stdout, "-- another key while an older registration gets its account --\n");
    register_the_first_account();
    g_secure_storage.clear();
    g_on_platform_store = [] {
        rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
    };
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    CHECK(g_on_platform_store == nullptr, "the app starts again in between");
    g_telemetry.clear();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
    CHECK(g_device.size() == 1, "the new account registers the device");
    CHECK(count_telemetry("device.registered") == 1, "and reports only that");
}

/** The app starts with another key while the platform logs that the queue is full. */
void run_switch_while_the_full_queue_is_logged() {
    std::fprintf(stdout, "-- another key while a full queue is logged --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    rac_auth_clear();  // events wait for the next sign-in
    std::future<void> next_start;
    bool has_started = false;
    g_on_log.text = "Queue full";
    g_on_log.hook = [&] {
        next_start = std::async(std::launch::async, [] {
            rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
        });
        has_started = next_start.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    };
    for (int i = 0; i < 300 && g_on_log.hook; ++i)
        session.track_event();
    CHECK(g_on_log.hook == nullptr, "the queue is full");
    CHECK(has_started, "the start does not wait for the log");
}

/** The app starts with another key while the platform stores the registration. */
void run_switch_while_the_registration_is_stored(const char* label, std::function<void()>& hook,
                                                 bool flag_is_stored) {
    std::fprintf(stdout, "-- another key while the platform stores %s --\n", label);
    register_the_first_account();
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    rac_state_initialize(RAC_ENV_PRODUCTION, "second-key", kBaseUrl, "contract-device");
    rac_device_manager_clear_registration();
    hook = [] {
        rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
    };
    CHECK(rac_device_manager_register_if_needed(RAC_ENV_PRODUCTION, nullptr) == RAC_ERROR_CANCELLED,
          "the registration says it was stopped");
    CHECK(hook == nullptr && g_registered_flag == flag_is_stored, "while it was stored");
    CHECK(rac_device_manager_is_registered() == RAC_FALSE, "it does not count for the new account");
    g_device.clear();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
    CHECK(g_device.size() == 1, "which registers the device itself");
}

/** The backend refuses the key, and the stored tokens cannot be deleted. */
void run_refused_key_with_a_locked_storage() {
    std::fprintf(stdout, "-- the key is refused and the storage cannot delete --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_refresh_answer = Answer::kRefused;
    g_authenticate_answer = Answer::kRefused;

    g_delete_fails = true;
    const SdkInitResult result = retry_http();
    g_delete_fails = false;
    CHECK(result.warning().find(rac_error_message(RAC_ERROR_SECURE_STORAGE_FAILED)) !=
              std::string::npos,
          "and says that the tokens are still stored");
    CHECK(!rac_auth_is_authenticated(), "the account has ended");
}

/** A development run with a key: no batch leaves as an anonymous one. */
void run_start_of_development_with_a_key() {
    std::fprintf(stdout, "-- development with a key: the start --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
        CHECK(count_telemetry("sdk.init.started") == 1, "the first event of the start is sent");
        CHECK(count_telemetry("sdk.init.completed") == 1, "and the last one");
        for (const auto& batch : g_telemetry) {
            CHECK(batch.requires_auth, "each batch says it needs the account");
        }
    }

    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    CHECK(count_telemetry("sdk.init.started") == 1, "without a key it is sent as well");
    for (const auto& batch : g_telemetry) {
        CHECK(!batch.requires_auth, "and needs no account");
    }
}

/** Batches that failed are sent again at the end of the start, and by a shutdown. */
void run_failed_batches_of_a_short_run() {
    std::fprintf(stdout, "-- failed batches of a short run --\n");
    g_secure_storage.clear();
    g_telemetry_fails = true;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    CHECK(count_telemetry("sdk.init.started") == 1 && count_telemetry("sdk.init.completed") == 1,
          "the events from before the binding had HTTP are sent by phase 2");

    g_telemetry_fails = true;
    session.send_telemetry();
    g_telemetry_fails = false;
    session.flush_telemetry();
    CHECK(count_telemetry("contract.event") == 0, "a failed batch waits for its next try");
    rac_state_shutdown();
    CHECK(count_telemetry("contract.event") == 1, "but not when the SDK stops");
}

/** A batch asks for a token, so a renewal that sent one of its own would never end. */
void run_renewal_sends_no_batch(const char* label, Answer answer, const char* event_type) {
    std::fprintf(stdout, "-- a renewal sends no batch of its own: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_telemetry("auth.succeeded") == 1, "the first sign-in does");
    g_refresh_answer = answer;
    g_authenticate_answer = answer;
    g_telemetry.clear();

    rac_sdk_get_fresh_access_token();
    CHECK(count_http("/api/v1/auth/sdk/refresh") == 1, "it asks for a token");
    CHECK(g_telemetry.empty(), "and sends nothing");
    session.send_telemetry();
    CHECK(count_telemetry(event_type) == 1, "its event goes with the next batch");
    g_token_lifetime_seconds = 3600;
}

/** The sign-in after a refused refresh can ask for a registration of the device as well. */
void run_renewal_with_a_registration_sends_no_batch(const char* label, bool registration_fails,
                                                    const char* event_type) {
    std::fprintf(stdout, "-- nor does the registration it asks for: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;  // also the new token has to be renewed for the next batch
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_telemetry("device.registered") == 1, "the registration of the start does");
    g_refresh_answer = Answer::kRefused;
    g_backend_knows_device = false;
    g_registration_fails = registration_fails;
    g_device.clear();
    g_telemetry.clear();

    CHECK(rac_sdk_get_fresh_access_token() != nullptr, "it signs in with the key");
    CHECK(g_device.size() == 1, "and registers the device");
    CHECK(g_telemetry.empty(), "and sends nothing");
    session.send_telemetry();
    CHECK(count_telemetry(event_type) == 1, "its event goes with the next batch");
    g_registration_fails = false;
    g_token_lifetime_seconds = 3600;
}

/** Events that waited for the account when the SDK stopped. */
void run_unsent_events_after_shutdown() {
    std::fprintf(stdout, "-- development with a key: unsent events after shutdown --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_auth_clear();
    session.send_telemetry();
    CHECK(g_telemetry.empty(), "they wait for a sign-in");

    // React Native makes its manager after phase 1.
    rac_telemetry_manager_t* late =
        rac_telemetry_manager_create(RAC_ENV_DEVELOPMENT, "contract-device", "ios", "0.0.0");
    rac_telemetry_manager_set_http_callback(late, fake_telemetry_post, late);
    rac_telemetry_payload_t event = rac_telemetry_payload_default();
    event.id = "late-event";
    event.event_type = "contract.event";
    rac_telemetry_manager_track(late, &event);
    rac_telemetry_manager_flush(late);
    CHECK(g_telemetry.empty(), "so do those of a manager made after phase 1");

    rac_state_shutdown();
    session.flush_telemetry();
    rac_telemetry_manager_flush(late);
    rac_telemetry_manager_destroy(late);
    CHECK(g_telemetry.empty(), "and none goes out without the account");
}

/** An app that keeps its telemetry manager when it starts the SDK again. */
void run_restart_with_the_same_manager() {
    std::fprintf(stdout, "-- a start without a key after a run with one, same manager --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_telemetry_fails = true;
    session.send_telemetry();
    rac_state_shutdown();
    session.track_event();
    g_telemetry_fails = false;
    CHECK(count_telemetry("contract.event") == 0, "the first run could not send its events");

    // Some bindings store the key before phase 1.
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "", kBaseUrl, "contract-device");
    session.flush_telemetry();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    session.flush_telemetry();
    CHECK(count_telemetry("contract.event") == 0, "the second one does not send them for it");
    CHECK(count_telemetry("sdk.init.started") == 1 && count_telemetry("sdk.init.completed") == 1,
          "but its own events");
    session.send_telemetry();
    CHECK(count_telemetry("contract.event") == 1, "and those that follow");

    rac_state_shutdown();
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "", kBaseUrl, "contract-device");
    g_telemetry_fails = true;
    session.send_telemetry();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    CHECK(count_telemetry("contract.event") == 1, "also what comes just before phase 1");
}

/** The manager keeps the environment it was made for, but the SDK runs in the next one. */
void run_restart_in_another_environment_with_the_same_manager() {
    std::fprintf(stdout, "-- development without a key after production, same manager --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1 && g_telemetry.back().requires_auth, "production has an account");
    rac_state_shutdown();

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1 && !g_telemetry.back().requires_auth, "the next run has none");
    g_telemetry_fails = true;
    session.track_event();
    rac_state_shutdown();
    g_telemetry_fails = false;
    session.send_telemetry();
    CHECK(count_telemetry("contract.event") == 1 && !g_telemetry.back().requires_auth,
          "also after its shutdown");

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1 && g_telemetry.back().requires_auth, "and production again has");
}

/** An app that takes its manager away for the start with another account, and gives it back. */
void run_restart_with_a_detached_manager() {
    std::fprintf(stdout, "-- a start without a key while the manager is detached --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    // Flutter takes its batches out one by one.
    rac_telemetry_manager_t* polled =
        rac_telemetry_manager_create(RAC_ENV_DEVELOPMENT, "contract-device", "ios", "0.0.0");
    rac_telemetry_manager_set_http_wakeup(polled, [](void*) {}, nullptr);
    rac_telemetry_payload_t event = rac_telemetry_payload_default();
    event.id = "polled-event";
    event.event_type = "contract.event";
    rac_telemetry_manager_track(polled, &event);

    rac_auth_clear();
    session.send_telemetry();
    CHECK(g_telemetry.empty(), "the event waits for a sign-in");
    rac_events_set_telemetry_sink(nullptr);
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "", kBaseUrl, "contract-device");
    session.attach_manager();
    session.flush_telemetry();
    CHECK(g_telemetry.empty(), "and is not sent for the next run");
    session.send_telemetry();
    CHECK(count_telemetry("contract.event") == 1, "one of that run is");

    rac_proto_buffer_t batch;
    rac_proto_buffer_init(&batch);
    CHECK(rac_telemetry_manager_poll_http_request(polled, &batch) == RAC_ERROR_NOT_FOUND,
          "a batch that waits to be taken is gone as well");
    rac_proto_buffer_free(&batch);
    rac_telemetry_manager_destroy(polled);
}

/** The app starts with another account when it is asked to send the first of two batches. */
void run_switch_while_a_detached_manager_sends() {
    std::fprintf(stdout, "-- a start without a key while a detached manager sends --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    static int sent = 0;
    sent = 0;
    rac_telemetry_manager_t* detached =
        rac_telemetry_manager_create(RAC_ENV_PRODUCTION, "contract-device", "ios", "0.0.0");
    rac_telemetry_manager_set_http_callback(
        detached,
        [](void*, const char*, const char*, size_t, rac_bool_t) {
            ++sent;
            rac_state_initialize(RAC_ENV_DEVELOPMENT, "", kBaseUrl, "contract-device");
        },
        nullptr);
    rac_telemetry_payload_t event = rac_telemetry_payload_default();
    event.id = "detached-event";
    event.event_type = "contract.event";
    for (const char* modality : {"llm", "system"}) {
        event.modality = modality;
        rac_telemetry_manager_track(detached, &event);
    }
    rac_telemetry_manager_flush(detached);
    CHECK(sent == 1, "the second batch is not sent for the new run");
    rac_telemetry_manager_destroy(detached);
}

/** A manager that sent for a run without an account, and gets an event of one with an account. */
void run_unsent_event_of_a_detached_manager() {
    std::fprintf(stdout, "-- an account after a run without one, manager detached --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1 && !g_telemetry.back().requires_auth, "the first has none");

    rac_events_set_telemetry_sink(nullptr);
    rac_state_initialize(RAC_ENV_PRODUCTION, kApiKey, kBaseUrl, "contract-device");
    g_telemetry.clear();
    session.track_event();
    rac_state_shutdown();
    session.flush_telemetry();
    CHECK(g_telemetry.empty(), "the event of the second does not go out without its account");
}

/** An app that goes on with the core's telemetry after it stopped the SDK. */
void run_new_manager_after_shutdown() {
    std::fprintf(stdout, "-- a manager made after a run with an account --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_auth_clear();
    session.track_event();
    rac_state_shutdown();
    g_telemetry.clear();
    session.replace_manager();
    CHECK(g_telemetry.empty(), "what waited in the old one is not sent");
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1 && !g_telemetry.back().requires_auth,
          "the new one sends at once, without an account");
    rac_state_shutdown();
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1, "also after a second shutdown");
    rac_proto_buffer_t out = session.run_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "");
    rac_proto_buffer_free(&out);
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1, "and after a start that was refused");
}

/** An app that makes its manager anew when it hears that the SDK stops. */
void run_new_manager_during_shutdown() {
    std::fprintf(stdout, "-- a manager made in a shutdown with an account --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    static SdkSession* running = nullptr;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    running = &session;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (running && event.ParseFromArray(bytes, static_cast<int>(size)) &&
                event.initialization().stage() == ::runanywhere::v1::INITIALIZATION_STAGE_SHUTDOWN)
                std::exchange(running, nullptr)->replace_manager();
        },
        nullptr);
    g_telemetry.clear();
    rac_state_shutdown();
    rac_sdk_event_unsubscribe(subscription);
    CHECK(running == nullptr && !g_telemetry.empty() && g_telemetry.back().requires_auth,
          "the last event goes out with the account");
}

/** An app that starts and stops the SDK once more when it hears that the last run ends. */
void run_restart_inside_a_shutdown() {
    std::fprintf(stdout, "-- a short run with an account inside a shutdown --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    static SdkSession* running = nullptr;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    running = &session;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (!running || !event.ParseFromArray(bytes, static_cast<int>(size)) ||
                event.initialization().stage() != ::runanywhere::v1::INITIALIZATION_STAGE_SHUTDOWN)
                return;
            SdkSession* ended = std::exchange(running, nullptr);
            rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
            rac_state_shutdown();
            ended->replace_manager();
        },
        nullptr);
    rac_state_shutdown();
    rac_sdk_event_unsubscribe(subscription);
    CHECK(running == nullptr, "the app hears of it");
    session.send_telemetry();
    CHECK(g_telemetry.size() == 1 && !g_telemetry.back().requires_auth,
          "a manager made after both sends without an account");
}

/** An app that starts with another key when a shutdown says that no device is registered. */
void run_switch_at_the_beginning_of_a_shutdown() {
    std::fprintf(stdout, "-- another key at the beginning of a shutdown --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_state_set_device_registered(true);
    static bool has_started = false;
    has_started = false;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (has_started || !event.ParseFromArray(bytes, static_cast<int>(size)) ||
                !event.has_device())
                return;
            has_started = true;
            rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
        },
        nullptr);
    rac_state_shutdown();
    rac_sdk_event_unsubscribe(subscription);
    CHECK(has_started && rac_state_is_initialized(), "the new run goes on");
    g_telemetry.clear();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    CHECK(count_telemetry("sdk.init.completed") == 1, "it sends its events");
    CHECK(count_telemetry("\"sdk.init\"") == 0, "and not the shutdown of the last one");
}

/** An app that starts again before phase 2 ran, with an event that waits for the sign-in. */
void run_restart_before_phase_2(const char* label, const char* next_key, const char* next_url,
                                size_t expected) {
    std::fprintf(stdout, "-- %s before phase 2 --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    session.start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    session.send_telemetry();
    CHECK(g_telemetry.empty(), "the event waits for the sign-in");

    session.set_base_url(next_url);
    session.start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, next_key);
    session.flush_telemetry();
    CHECK(count_telemetry("contract.event") == 0, "and is not sent before the next one");
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, next_key);
    CHECK(count_telemetry("contract.event") == expected, "only its own account gets it");
    CHECK(count_telemetry("sdk.init.started") > 0, "the next run sends its own events");
}

/** The app starts without a key while the device is read for an event of the last account. */
void run_switch_while_an_event_is_tracked() {
    std::fprintf(stdout, "-- a start without a key while an event is tracked --\n");
    rac_telemetry_enable_live_platform_sampling();
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_state_set_device_registered(true);
    session.replace_manager();  // the device is read again for the first event
    g_telemetry.clear();
    g_on_device_info = [] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "", kBaseUrl, "contract-device");
    };
    session.track_event();
    CHECK(g_on_device_info == nullptr, "the app starts again in between");
    session.flush_telemetry();
    CHECK(count_telemetry("contract.event") == 0, "the event is not sent for the new run");
    session.send_telemetry();
    CHECK(count_telemetry("contract.event") == 1, "the next one is");
}

/** What the core answers to a download request. */
template <typename Result, typename Request>
Result ask_download(rac_result_t (*call)(const uint8_t*, size_t, rac_proto_buffer_t*),
                    const Request& request) {
    const std::string bytes = request.SerializeAsString();
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    call(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &out);
    Result result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)),
          "the core answers");
    rac_proto_buffer_free(&out);
    return result;
}

/** A model that the server does not have. */
void register_missing_model() {
    ::runanywhere::v1::ModelInfo model;
    model.set_id("missing-model");
    model.set_name("Missing");
    model.set_download_url("https://models.contract.test/model.gguf");
    model.set_download_size_bytes(1024);
    model.set_framework(::runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_format(::runanywhere::v1::MODEL_FORMAT_GGUF);
    const std::string bytes = model.SerializeAsString();
    CHECK(rac_model_registry_register_proto(rac_get_model_registry(),
                                            reinterpret_cast<const uint8_t*>(bytes.data()),
                                            bytes.size()) == RAC_SUCCESS,
          "the model is known");
}

/** Downloads it, up to the end of the worker. The app does `during` in the transfer. */
void run_failing_download(const std::function<void()>& during = [] {}) {
    std::promise<void> accepted;
    std::promise<void> failed;
    g_on_download = [&] {
        accepted.get_future().wait();
        during();
    };
    rac_download_set_progress_proto_callback(
        [](const uint8_t* bytes, size_t size, void* done) {
            ::runanywhere::v1::DownloadProgress progress;
            if (progress.ParseFromArray(bytes, static_cast<int>(size)) &&
                progress.state() == ::runanywhere::v1::DOWNLOAD_STATE_FAILED)
                static_cast<std::promise<void>*>(done)->set_value();
        },
        &failed);
    ::runanywhere::v1::DownloadStartRequest request;
    request.set_model_id("missing-model");
    const std::string bytes = request.SerializeAsString();
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_download_start_proto(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &out);
    ::runanywhere::v1::DownloadStartResult result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)) &&
              result.accepted(),
          "the download begins");
    rac_proto_buffer_free(&out);
    accepted.set_value();
    // No CHECK before that: `during` counts its own on the worker.
    failed.get_future().wait();
    rac_download_set_progress_proto_callback(nullptr, nullptr);
    g_on_download = nullptr;
}

/** The app starts with another key while a model is downloaded for the last account. */
void run_switch_during_a_download(const char* next_key, bool before_the_transfer) {
    std::fprintf(stdout, "-- a start with key '%s' %s --\n", next_key,
                 before_the_transfer ? "while a download asks for the size" : "during a download");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const auto models =
        std::filesystem::temp_directory_path() /
        ("contract-download-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    rac_model_paths_set_base_dir(models.string().c_str());
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    register_missing_model();
    const auto start_with_next_key = [&] {
        session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, next_key);
        g_telemetry.clear();
    };
    if (before_the_transfer) {
        g_on_size_request = start_with_next_key;
        run_failing_download();
        CHECK(g_on_size_request == nullptr, "the start happens in between");
    } else {
        run_failing_download(start_with_next_key);
    }
    session.flush_telemetry();
    CHECK(count_telemetry("model.download") == 0, "it is not reported for the new account");
    run_failing_download();
    session.flush_telemetry();
    CHECK(count_telemetry("model.download.failed") == 1, "the next one is");
    std::filesystem::remove_all(models);
}

/** The app starts without a key when it is told about an event of the last account. */
void run_switch_while_the_app_is_told_of_an_event() {
    std::fprintf(stdout, "-- a start without a key while the app hears of an event --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_state_set_device_registered(false);
    g_telemetry.clear();
    static bool has_started = false;
    has_started = false;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (has_started || !event.ParseFromArray(bytes, static_cast<int>(size)) ||
                !event.has_device())
                return;
            has_started = true;
            rac_state_initialize(RAC_ENV_DEVELOPMENT, "", kBaseUrl, "contract-device");
        },
        nullptr);
    rac_state_set_device_registered(true);
    rac_sdk_event_unsubscribe(subscription);
    CHECK(has_started, "the app starts again in between");
    session.flush_telemetry();
    CHECK(count_telemetry("device.registered") == 0, "the event is not sent for the new run");
    rac_state_set_device_registered(false);
    rac_state_set_device_registered(true);
    session.flush_telemetry();
    CHECK(count_telemetry("device.registered") == 1, "the next one is");
}

/** The app starts with another key, which waits for the stored tokens, and tracks an event. */
void run_switch_while_tokens_are_stored() {
    std::fprintf(stdout, "-- another key and an event while the tokens are stored --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    std::promise<void> begins;
    std::thread next_start;
    g_on_secure_write = [&] {
        next_start = std::thread([&] {
            begins.set_value();
            rac_state_initialize(RAC_ENV_PRODUCTION, "another-key", kBaseUrl, "contract-device");
        });
        begins.get_future().wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        session.track_event();
    };
    rac_auth_save_tokens();
    next_start.join();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "another-key");
    CHECK(count_telemetry("sdk.init.started") > 0, "the new account sends its events");
    CHECK(count_telemetry("contract.event") == 0, "but not one from before it was set");
}

/** Waits until a start on another thread has begun and waits for the stored tokens. The SDK does
 *  not run otherwise, so telemetry goes out at once until then. */
bool wait_for_a_start() {
    static int sent = 0;
    rac_telemetry_manager_t* probe =
        rac_telemetry_manager_create(RAC_ENV_DEVELOPMENT, "contract-device", "ios", "0.0.0");
    rac_telemetry_manager_set_http_callback(
        probe, [](void*, const char*, const char*, size_t, rac_bool_t) { ++sent; }, nullptr);
    rac_telemetry_payload_t event = rac_telemetry_payload_default();
    event.id = "probe";
    event.event_type = "probe.event";
    bool has_begun = false;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!has_begun && std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const int before = sent;
        rac_telemetry_manager_track(probe, &event);
        rac_telemetry_manager_flush(probe);
        has_begun = sent == before;
    }
    rac_telemetry_manager_destroy(probe);
    return has_begun;
}

/** The app makes a telemetry manager while a start waits for the stored tokens. */
void run_new_manager_during_a_start() {
    std::fprintf(stdout, "-- a manager made while a start has not set its key yet --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_state_shutdown();
    g_telemetry.clear();
    std::thread next_start;
    bool has_begun = false;
    g_on_secure_write = [&] {
        next_start = std::thread([] {
            rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
        });
        has_begun = wait_for_a_start();
        if (has_begun) {
            session.replace_manager();
            session.send_telemetry();
        }
    };
    rac_auth_save_tokens();
    next_start.join();
    CHECK(has_begun, "the start waits");
    CHECK(g_telemetry.empty(), "nothing is sent before the key is known");
    session.flush_telemetry();
    CHECK(g_telemetry.size() == 1 && g_telemetry.back().requires_auth, "then with the account");
}

/** The same when the last run, which has no key, ends while the start waits. */
void run_new_manager_during_a_start_and_a_shutdown() {
    std::fprintf(stdout, "-- a manager made after a shutdown, while a start waits --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    std::promise<void> begins;
    std::thread next_start;
    bool is_waiting = false;
    g_on_secure_write = [&] {
        next_start = std::thread([&] {
            begins.set_value();
            rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
        });
        begins.get_future().wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rac_state_shutdown();
        is_waiting = wait_for_a_start();
        if (is_waiting) {
            session.replace_manager();
            session.send_telemetry();
        }
    };
    rac_auth_save_tokens();
    next_start.join();
    CHECK(is_waiting, "the start still waits after the shutdown");
    CHECK(g_telemetry.empty(), "nothing is sent before the key is known");
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_telemetry("sdk.init.completed") == 1 && g_telemetry.back().requires_auth,
          "the new run sends with its account");
}

/** The stages of the start that the app was told about. */
std::vector<int> poll_init_stages() {
    std::vector<int> stages;
    rac_proto_buffer_t bytes;
    rac_proto_buffer_init(&bytes);
    while (rac_sdk_event_poll(&bytes) == RAC_SUCCESS && bytes.data) {
        ::runanywhere::v1::SDKEvent event;
        if (event.ParseFromArray(bytes.data, static_cast<int>(bytes.size)) &&
            event.has_initialization())
            stages.push_back(event.initialization().stage());
        rac_proto_buffer_free(&bytes);
    }
    return stages;
}

/** A start whose configuration is refused has no account. */
void run_refused_start() {
    std::fprintf(stdout, "-- a refused start --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_state_shutdown();
    session.flush_telemetry();
    g_telemetry.clear();
    rac_sdk_event_clear_queue();

    rac_proto_buffer_t out = session.run_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, "");
    SdkInitResult result;
    CHECK(out.data && result.ParseFromArray(out.data, static_cast<int>(out.size)) &&
              result.has_error(),
          "production without a key is refused");
    rac_proto_buffer_free(&out);
    CHECK((poll_init_stages() == std::vector<int>{::runanywhere::v1::INITIALIZATION_STAGE_STARTED,
                                                  ::runanywhere::v1::INITIALIZATION_STAGE_FAILED}),
          "and the app is told");

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_telemetry("sdk.init.failed") == 0, "the next account does not report it");
    CHECK(count_telemetry("sdk.init.started") == 1, "only its own start");
}

/** What a platform compares that sends on its own thread. */
void run_count_of_accounts() {
    std::fprintf(stdout, "-- the number of a run --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    const uint32_t first = rac_telemetry_current_run();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_state_shutdown();
    CHECK(rac_telemetry_current_run() == first,
          "a start with the same account and a shutdown keep it");
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
    const uint32_t second = rac_telemetry_current_run();
    CHECK(second != first, "another key changes it");
    rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    CHECK(rac_telemetry_current_run() != first && rac_telemetry_current_run() != second,
          "and the way back does too");
}

/** What a platform compares that reads the URL and the token for a batch it was handed. */
void run_switch_during_a_delivery() {
    std::fprintf(stdout, "-- another key while a batch is delivered --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    static std::vector<bool> is_current;
    is_current.clear();
    static const auto compare = [] {
        is_current.push_back(rac_telemetry_current_batch_run() == rac_telemetry_current_run());
    };
    rac_telemetry_payload_t event = rac_telemetry_payload_default();
    event.id = "contract-event";
    event.event_type = "contract.event";
    event.modality = "system";
    rac_telemetry_manager_t* manager =
        rac_telemetry_manager_create(RAC_ENV_DEVELOPMENT, "contract-device", "ios", "0.0.0");

    rac_telemetry_manager_set_http_callback(
        manager,
        [](void*, const char*, const char*, size_t, rac_bool_t) {
            compare();
            rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
            compare();
        },
        nullptr);
    rac_telemetry_manager_track(manager, &event);
    rac_telemetry_manager_flush(manager);
    CHECK((is_current == std::vector<bool>{true, false}), "a callback sees that its batch is old");

    is_current.clear();
    rac_auth_handle_authenticate_response(token_response("another-token").c_str());
    rac_telemetry_manager_set_http_wakeup(manager, [](void*) {}, nullptr);
    rac_telemetry_manager_track(manager, &event);
    rac_telemetry_manager_flush(manager);
    rac_proto_buffer_t request;
    rac_proto_buffer_init(&request);
    CHECK(rac_telemetry_manager_poll_http_request(manager, &request) == RAC_SUCCESS,
          "the next account's batch can be polled");
    rac_proto_buffer_free(&request);
    compare();
    rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    compare();
    CHECK((is_current == std::vector<bool>{true, false}), "and so does the thread that polled it");
    rac_telemetry_manager_destroy(manager);
}

/** A platform sends the token request itself, and the answer comes after the session ended. */
void run_late_token_answer(const char* label, const std::function<void()>& end_session) {
    std::fprintf(stdout, "-- %s before a token answer --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    const std::string answer = token_response("late-token");
    const uint64_t signed_in = rac_auth_get_session_id();
    CHECK(rac_auth_handle_session_response(signed_in, answer.c_str(), RAC_TRUE) == RAC_SUCCESS &&
              std::strcmp(rac_auth_get_access_token(), "late-token") == 0,
          "an answer in time is stored");
    CHECK(rac_auth_get_session_id() == signed_in, "and the session goes on");

    end_session();
    const auto stored = g_secure_storage;
    const std::string late_answer = token_response("later-token");
    rac_sdk_event_clear_queue();
    for (const rac_bool_t is_refresh : {RAC_TRUE, RAC_FALSE}) {
        CHECK(rac_auth_handle_session_response(signed_in, late_answer.c_str(), is_refresh) ==
                  RAC_ERROR_CANCELLED,
              "a late one is refused");
    }
    CHECK(rac_auth_handle_session_response(signed_in, "no answer", RAC_TRUE) == RAC_ERROR_CANCELLED,
          "also when it is not usable");
    CHECK(!rac_auth_is_authenticated() && g_secure_storage == stored,
          "and gives no account a token");
    rac_proto_buffer_t event;
    rac_proto_buffer_init(&event);
    CHECK(rac_sdk_event_poll(&event) != RAC_SUCCESS, "the app hears nothing of it");
    rac_proto_buffer_free(&event);

    const uint64_t next = rac_auth_get_session_id();
    CHECK(rac_auth_handle_session_response(next, answer.c_str(), RAC_FALSE) == RAC_SUCCESS,
          "the next session signs in");
    CHECK(rac_auth_clear_session(signed_in) == RAC_ERROR_CANCELLED &&
              rac_auth_is_authenticated() && !g_secure_storage.empty(),
          "and keeps its tokens when the key of the one before it is refused");
    CHECK(rac_auth_clear_session(next) == RAC_SUCCESS && !rac_auth_is_authenticated() &&
              g_secure_storage.empty(),
          "it can drop them itself");
}

/** An app that starts with another key when it hears that the SDK starts. */
void run_switch_inside_a_start() {
    std::fprintf(stdout, "-- another key inside a start --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    static SdkSession* running = nullptr;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    rac_state_shutdown();
    rac_sdk_event_clear_queue();
    running = &session;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (running && event.ParseFromArray(bytes, static_cast<int>(size)) &&
                event.initialization().stage() == ::runanywhere::v1::INITIALIZATION_STAGE_STARTED)
                std::exchange(running, nullptr)
                    ->start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
        },
        nullptr);
    session.start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_sdk_event_unsubscribe(subscription);
    CHECK(running == nullptr, "the app starts again in between");
    CHECK(std::string(rac_state_get_api_key()) == "another-key", "the SDK runs with the new key");
    const rac_sdk_config_t* config = rac_sdk_get_config();
    CHECK(config && std::string(config->api_key) == "another-key", "and so says its configuration");
    const std::vector<int> stages = poll_init_stages();
    CHECK(std::count(stages.begin(), stages.end(),
                     ::runanywhere::v1::INITIALIZATION_STAGE_COMPLETED) == 1,
          "only the new start is reported as completed");
}

/** An app that shuts the SDK down when it hears that it starts. */
void run_shutdown_inside_a_start() {
    std::fprintf(stdout, "-- a shutdown inside a start --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    rac_shutdown();
    rac_sdk_event_clear_queue();
    static bool is_waiting;
    is_waiting = true;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (is_waiting && event.ParseFromArray(bytes, static_cast<int>(size)) &&
                event.initialization().stage() == ::runanywhere::v1::INITIALIZATION_STAGE_STARTED) {
                is_waiting = false;
                rac_shutdown();
            }
        },
        nullptr);
    rac_proto_buffer_t out =
        session.run_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_sdk_event_unsubscribe(subscription);
    SdkInitResult result;
    CHECK(result.ParseFromArray(out.data, static_cast<int>(out.size)), "the start answers");
    rac_proto_buffer_free(&out);
    CHECK(!is_waiting && !rac_state_is_initialized(), "the SDK is shut down in between");
    CHECK(result.error().c_abi_code() == RAC_ERROR_CANCELLED, "and the start says so");
    const std::vector<int> stages = poll_init_stages();
    CHECK(!stages.empty() && stages.back() == ::runanywhere::v1::INITIALIZATION_STAGE_FAILED &&
              std::count(stages.begin(), stages.end(),
                         ::runanywhere::v1::INITIALIZATION_STAGE_COMPLETED) == 0,
          "it is reported as failed");
    session.start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(rac_state_is_initialized(), "the next one works");
}

/** Another start while rac_shutdown() runs, which clears what a start stores. */
void run_start_during_the_whole_shutdown(const char* label, bool is_on_another_thread) {
    std::fprintf(stdout, "-- a start while everything shuts down, %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    static std::function<void()> start_again;
    SdkInitResult result;
    rac_result_t core_result = RAC_SUCCESS;
    const auto start = [&] {
        // On another thread these wait for the shutdown.
        if (!is_on_another_thread) {
            core_result = rac_init(nullptr);
            rac_shutdown();
        }
        rac_proto_buffer_t out =
            session.run_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
        result.ParseFromArray(out.data, static_cast<int>(out.size));
        rac_proto_buffer_free(&out);
    };
    start_again = [&] {
        if (is_on_another_thread) {
            std::thread(start).join();
        } else {
            start();
        }
    };
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (start_again && event.ParseFromArray(bytes, static_cast<int>(size)) &&
                event.initialization().stage() == ::runanywhere::v1::INITIALIZATION_STAGE_SHUTDOWN)
                std::exchange(start_again, nullptr)();
        },
        nullptr);
    rac_shutdown();
    rac_sdk_event_unsubscribe(subscription);
    CHECK(start_again == nullptr, "the app starts again when it hears of the shutdown");
    CHECK(result.error().c_abi_code() == RAC_ERROR_INVALID_STATE, "that start is refused");
    CHECK(is_on_another_thread || core_result == RAC_ERROR_INVALID_STATE, "so is rac_init()");
    CHECK(!rac_state_is_initialized() && !rac_sdk_is_initialized(), "nothing runs afterwards");
    CHECK(rac_state_get_api_key()[0] == '\0', "and no key is left");

    session.start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    CHECK(rac_state_is_initialized() && rac_sdk_is_initialized(), "then the app can start again");
}

/** Threads start with different keys. Whichever is last, the SDK runs with one of them only. */
void run_starts_at_once() {
    std::fprintf(stdout, "-- starts at once --\n");
    constexpr int kRounds = 200;  // without the lock, about 3 of 100 mix them
    constexpr int kThreads = 16;
    const std::string kKeyPrefix = "key-of-start-";
    g_secure_storage.clear();
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    int mixed = 0;
    std::atomic<int> refused{0};
    for (int round = 0; round < kRounds; ++round) {
        std::atomic<int> waiting{kThreads};
        std::vector<std::thread> starts;
        for (int i = 0; i < kThreads; ++i) {
            starts.emplace_back([&, key = kKeyPrefix + std::to_string(i)] {
                --waiting;
                while (waiting > 0) {}
                rac_proto_buffer_t out = session.run_phase_1(
                    ::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, key.c_str());
                SdkInitResult result;
                if (!result.ParseFromArray(out.data, static_cast<int>(out.size)) ||
                    result.has_error())
                    ++refused;
                rac_proto_buffer_free(&out);
            });
        }
        for (std::thread& start : starts)
            start.join();
        const std::string config_key = rac_sdk_get_config()->api_key;
        if (!config_key.starts_with(kKeyPrefix) || config_key != rac_state_get_api_key())
            ++mixed;
    }
    CHECK(refused == 0, "every start succeeds");
    CHECK(mixed == 0, "the state and the configuration always have the same key");
}

/** The same with a manager made after the state is set, as in React Native, Electron and Python. */
void run_restart_before_phase_2_with_a_late_manager() {
    std::fprintf(stdout, "-- a start without a key before phase 2, late manager --\n");
    g_secure_storage.clear();
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    session.replace_manager();
    session.send_telemetry();
    CHECK(g_telemetry.empty(), "the event waits for the sign-in");

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    CHECK(count_telemetry("contract.event") == 0, "and is not sent without the account");
    CHECK(count_telemetry("sdk.init.started") == 1, "the next run sends its own events");
}

/** What a run without a key could not send stays with its backend as well. */
void run_restart_without_a_key(const char* label, const char* next_url, size_t expected) {
    std::fprintf(stdout, "-- a restart without a key, %s --\n", label);
    g_secure_storage.clear();
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    g_telemetry_fails = true;
    session.send_telemetry();
    rac_state_shutdown();
    g_telemetry_fails = false;

    session.set_base_url(next_url);
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    CHECK(count_telemetry("contract.event") == expected, "only its own backend gets the event");
}

/** The same while the shutdown still has batches to send. */
void run_restart_during_the_shutdown(const char* label, const char* key, const char* next_key) {
    std::fprintf(stdout, "-- %s while the last run ends --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, key);
    g_telemetry.clear();
    g_telemetry_fails = true;
    session.track_event("llm");
    session.track_event("system");
    g_on_contract_event = [&] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, next_key, kBaseUrl, "contract-device");
        session.track_event("system", "next.event");
    };
    rac_state_shutdown();
    CHECK(g_on_contract_event == nullptr, "the first batch starts the SDK again");

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, next_key);
    CHECK(count_telemetry("contract.event") == 0, "neither that batch nor the next one stays");
    CHECK(count_telemetry("next.event") == 1 && count_telemetry("sdk.init.completed") == 1,
          "the new run sends its own events");
}

/** A binding that sends inside the callback, and a backend that does not answer. */
void run_shutdown_with_a_slow_backend() {
    std::fprintf(stdout, "-- shutdown while the backend does not answer --\n");
    g_secure_storage.clear();
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    g_telemetry_fails = true;
    for (int i = 0; i < 3; ++i)
        session.track_event();

    constexpr int kQueueSize = 64;
    int sent = 0;
    const std::function<void()> time_out = [&] {
        ++sent;
        g_on_contract_event = time_out;
        for (int i = 0; i < kQueueSize; ++i)
            session.track_event("system", "new.event");  // sent at once, and these fail as well
        std::this_thread::sleep_for(std::chrono::milliseconds(5100));
    };
    g_on_contract_event = time_out;
    rac_state_shutdown();
    g_on_contract_event = nullptr;
    CHECK(sent == 1, "it does not wait for every batch that failed before");

    g_telemetry_fails = false;
    g_telemetry.clear();
    rac::events::flush_telemetry_with_failed_batches();
    CHECK(g_telemetry.size() == kQueueSize, "and keeps no more of them than fit");
    CHECK(count_telemetry("contract.event") == 1, "those that waited longest had to go");
}

/** A platform's timer flushes while events come from another thread. */
void run_flush_on_another_thread() {
    std::fprintf(stdout, "-- a flush on another thread --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    static std::atomic<int> sent{0};
    sent = 0;
    rac_telemetry_manager_t* manager =
        rac_telemetry_manager_create(RAC_ENV_PRODUCTION, "contract-device", "ios", "0.0.0");
    rac_telemetry_manager_set_http_callback(
        manager,
        [](void* self, const char*, const char* json, size_t length, rac_bool_t) {
            const std::string body(json, length);
            for (size_t at = 0; (at = body.find("contract.event", at)) != std::string::npos; ++at)
                ++sent;
            rac_telemetry_manager_http_complete_batch(static_cast<rac_telemetry_manager_t*>(self),
                                                      rac_telemetry_current_batch_id(), RAC_TRUE,
                                                      nullptr);
        },
        manager);

    constexpr int kEvents = 500;
    std::atomic<bool> done{false};
    std::thread timer([&] {
        while (!done)
            rac_telemetry_manager_flush(manager);
    });
    rac_telemetry_payload_t event = rac_telemetry_payload_default();
    event.id = "contract-event";
    event.event_type = "contract.event";
    event.modality = "system";
    for (int i = 0; i < kEvents; ++i)
        rac_telemetry_manager_track(manager, &event);
    done = true;
    timer.join();
    rac_telemetry_manager_flush(manager);
    CHECK(sent == kEvents, "every event is sent once");
    rac_telemetry_manager_destroy(manager);
}

/** The app signs out while a renewal waits for its answer. */
void run_sign_out_during_renewal(const char* label, Answer refresh, const char* during,
                                 size_t expected_sign_ins) {
    std::fprintf(stdout, "-- sign-out during a renewal: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    CHECK(rac_auth_is_authenticated() && !g_secure_storage.empty(), "starts signed in");
    g_http.clear();
    g_refresh_answer = refresh;
    g_authenticate_answer = Answer::kTokens;
    g_sign_out_during = during;

    CHECK(rac_sdk_get_fresh_access_token() == nullptr, "the late answer gives no token");
    CHECK(count_http("/api/v1/auth/sdk/authenticate") == expected_sign_ins,
          "sends nothing after the sign-out");
    CHECK(!rac_auth_is_authenticated(), "the app stays signed out");
    CHECK(g_secure_storage.empty(), "and no token is stored");

    g_sign_out_during = nullptr;
    retry_http();
    CHECK(rac_auth_is_authenticated(), "until it asks to sign in again");
}

using RefreshCall = std::function<void(const uint8_t*, size_t, rac_proto_buffer_t*)>;

/** What a refresh with the remote catalog and the local files answers. Also used on a thread of its
 *  own, so it checks nothing itself. */
::runanywhere::v1::ModelRegistryRefreshResult send_refresh(const RefreshCall& call) {
    ::runanywhere::v1::ModelRegistryRefreshRequest request;
    request.set_include_remote_catalog(true);
    request.set_force_refresh(true);
    request.set_rescan_local(true);
    const std::string bytes = request.SerializeAsString();
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    call(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &out);
    ::runanywhere::v1::ModelRegistryRefreshResult result;
    if (!out.data || !result.ParseFromArray(out.data, static_cast<int>(out.size)))
        result.mutable_error();
    rac_proto_buffer_free(&out);
    return result;
}

::runanywhere::v1::ModelRegistryRefreshResult send_catalog_refresh() {
    return send_refresh([](const uint8_t* bytes, size_t size, rac_proto_buffer_t* out) {
        rac_model_registry_refresh_proto(rac_get_model_registry(), bytes, size, out);
    });
}

bool refresh_catalog() {
    return !send_catalog_refresh().has_error();
}

/** It says that it has no way to look at the files, so it came as far as that. */
bool refreshes_local_models() {
    return send_catalog_refresh().warnings_size() > 0;
}

bool refresh_assignments() {
    return !send_refresh(rac_model_assignment_refresh_proto).has_error();
}

bool fetch_assignments(rac_bool_t force_refresh) {
    rac_model_info_t** models = nullptr;
    size_t count = 0;
    const rac_result_t rc = rac_model_assignment_fetch(force_refresh, &models, &count);
    rac_model_info_array_free(models, count);
    return rc == RAC_SUCCESS;
}

/** The assigned models the core holds now, without a request. */
size_t count_assigned_models() {
    rac_model_info_t** models = nullptr;
    size_t count = 0;
    rac_model_assignment_get_by_category(RAC_MODEL_CATEGORY_LANGUAGE, &models, &count);
    rac_model_info_array_free(models, count);
    return count;
}

void run_catalog_refresh_with_an_expired_token(const char* label, Answer refresh,
                                               const char* expected_header,
                                               const std::function<bool()>& send) {
    std::fprintf(stdout, "-- catalog refresh after the token ran out: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    CHECK(count_http("/api/v1/auth/sdk/refresh") == 0, "the start leaves the old token");
    g_http.clear();
    g_token_lifetime_seconds = 3600;
    g_refresh_answer = refresh;

    CHECK(fetch_assignments(RAC_FALSE) && g_http.empty(), "the stored list needs no token");
    CHECK(send(), "the catalog is refreshed");
    const SentRequest* assignments = find_http("/api/v1/model-assignments/for-sdk");
    CHECK(assignments && assignments->header("Authorization") == expected_header,
          "model assignments sends the new token");
}

void run_assignment_fetch_without_an_output() {
    std::fprintf(stdout, "-- assignment fetch without an output, after the token ran out --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    g_http.clear();
    rac_model_info_t** models = nullptr;
    size_t count = 0;
    CHECK(rac_model_assignment_fetch(RAC_TRUE, nullptr, &count) == RAC_ERROR_NULL_POINTER &&
              rac_model_assignment_fetch(RAC_TRUE, &models, nullptr) == RAC_ERROR_NULL_POINTER,
          "it is refused");
    CHECK(g_http.empty(), "before it sends anything");
}

/** Another request gets the assignments while the first one still renews the token. */
void run_two_fetches_with_an_expired_token() {
    std::fprintf(stdout, "-- two assignment fetches after the token ran out --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    rac_model_assignment_clear_cache();
    g_http.clear();
    static bool has_fetched = false;
    has_fetched = false;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (event.ParseFromArray(bytes, static_cast<int>(size)) &&
                event.auth().kind() == ::runanywhere::v1::AUTH_EVENT_KIND_TOKEN_REFRESHED)
                has_fetched = fetch_assignments(RAC_FALSE);
        },
        nullptr);
    CHECK(fetch_assignments(RAC_FALSE) && has_fetched, "both get them");
    rac_sdk_event_unsubscribe(subscription);
    CHECK(count_http("/api/v1/model-assignments/for-sdk") == 1, "with one request");
}

/** The app starts with another account, or signs out, while a catalog refresh is on its way. */
void run_switch_during_a_catalog_refresh(const char* label, std::function<void()>& during,
                                         const std::function<void()>& change,
                                         size_t expected_fetches) {
    std::fprintf(stdout, "-- catalog refresh: %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = &during == &g_on_refresh ? 1 : 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_http.clear();
    during = change;

    CHECK(!refresh_catalog(), "the refresh says it was stopped");
    CHECK(during == nullptr, "after the change");
    size_t fetches = 0;
    for (const auto& request : g_http) {
        if (request.url.find("/model-assignments/") == std::string::npos)
            continue;
        ++fetches;
        CHECK(request.url.rfind(kBaseUrl, 0) == 0 && request.header("apikey") == kApiKey,
              "the old account's token only goes to its own backend");
    }
    CHECK(fetches == expected_fetches, "and no other fetch is sent");
}

/** Another part of the process starts the SDK with another account just before a call. */
void run_calls_bound_to_a_session() {
    std::fprintf(stdout, "-- calls that are bound to a session --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    const uint64_t first = rac_auth_get_session_id();
    rac_auth_bind_session(first);
    CHECK(refresh_catalog() && rac_sdk_get_fresh_access_token(), "they work while it goes on");
    rac_auth_bind_session(0);

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    CHECK(rac_auth_is_authenticated(), "another account signs in");
    g_http.clear();
    g_device.clear();
    g_secure_storage_calls = 0;
    rac_auth_bind_session(first);
    CHECK(!refresh_catalog() && !refresh_assignments() && !fetch_assignments(RAC_TRUE),
          "a refresh for the first one says it was stopped");
    CHECK(!refreshes_local_models(), "and does not go on with the files");
    CHECK(rac_sdk_get_fresh_access_token() == nullptr, "it gets no token");
    CHECK(rac_device_manager_register_if_needed(RAC_ENV_DEVELOPMENT, nullptr) ==
                  RAC_ERROR_CANCELLED &&
              g_device.empty(),
          "and registers no device");
    CHECK(!retry_http().has_completed_http_setup(), "it is not signed in");
    CHECK(g_http.empty() && g_secure_storage_calls == 0, "nothing is sent, renewed or stored");
    CHECK(std::async(std::launch::async, refresh_catalog).get(), "other threads are not bound");
    rac_auth_bind_session(0);
    CHECK(refreshes_local_models() && refresh_catalog(), "nor is this one after that");

    // Nothing has to be sent for these two, so there is nothing to refuse on the way.
    g_token_lifetime_seconds = 3600;
    for (const char* next_key : {"a-third-key", ""}) {
        session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, next_key);
        rac_auth_bind_session(first);
        CHECK(!retry_http().has_completed_http_setup(), "what the next one has does not count");
        rac_auth_bind_session(0);
        CHECK(retry_http().has_completed_http_setup(), "but it does for that one");
    }
}

/** One isolate of Dart installs its storage late, after another one started and signed in. */
void run_storage_bound_to_a_session() {
    std::fprintf(stdout, "-- a storage that is bound to a session --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    static int late_calls = 0;
    late_calls = 0;
    const rac_secure_storage_t late_storage = {
        [](const char*, const char*, void*) { return ++late_calls, 0; },
        [](const char*, char*, size_t, void*) { return ++late_calls, RAC_ERROR_FILE_NOT_FOUND; },
        [](const char*, void*) { return ++late_calls, 0; }, nullptr};

    rac_auth_bind_session(rac_auth_get_session_id());
    rac_auth_init(&late_storage);
    CHECK(!rac_auth_is_authenticated(), "it takes the place of the one before");
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_FILE_NOT_FOUND && late_calls > 0,
          "and is read");
    CHECK(retry_http().has_completed_http_setup(), "the thread can sign in after that");
    rac_auth_bind_session(0);

    const uint64_t first = rac_auth_get_session_id();
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    CHECK(rac_auth_is_authenticated(), "another account signs in");
    late_calls = 0;
    g_http.clear();
    rac_auth_bind_session(first);
    rac_auth_init(nullptr);
    CHECK(rac_auth_is_authenticated(), "it stays signed in");
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_CANCELLED && late_calls == 0,
          "and no token is loaded for the first one");
    CHECK(!retry_http().has_completed_http_setup() && g_http.empty(), "which does not sign in");
    rac_auth_bind_session(0);
    CHECK(rac_auth_save_tokens() == RAC_SUCCESS && late_calls > 0, "and its storage is kept");
}

/** The same while the refresh waits for another one to end. */
void run_switch_while_a_refresh_waits(const char* label, const std::function<bool()>& send) {
    std::fprintf(stdout, "-- %s waits for another refresh: another key --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_http.clear();
    std::promise<void> requested;
    std::future<bool> waiting;
    g_on_assignments = [&] {
        g_on_log.text = "Model assignments requested";
        g_on_log.hook = [&] { requested.set_value(); };
        waiting = std::async(std::launch::async, send);
        CHECK(requested.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready,
              "the other one is asked for");
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
    };
    CHECK(!refresh_catalog(), "the first one says it was stopped");
    CHECK(waiting.valid() && !waiting.get(), "and so does the one that waited");
    g_on_log.hook = nullptr;
    CHECK(count_http("/api/v1/model-assignments/for-sdk") == 1, "which sends nothing");
}

bool is_registered(const char* model_id) {
    rac_model_info_t* model = nullptr;
    const rac_result_t rc = rac_model_registry_get(rac_get_model_registry(), model_id, &model);
    rac_model_info_free(model);
    return rc == RAC_SUCCESS;
}

/** The same when the models are there, but not all kept or returned yet. */
void run_switch_before_the_models_are_returned(const char* label, const char* log_text,
                                               bool first_is_kept,
                                               const std::function<bool()>& send) {
    std::fprintf(stdout, "-- %s: another key while it logs '%s' --\n", label, log_text);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    for (const char* id : {"assigned-model", "second-model"})
        rac_model_registry_remove(rac_get_model_registry(), id);
    const rac_log_level_t level = rac_logger_get_min_level();
    rac_logger_set_min_level(RAC_LOG_DEBUG);
    g_on_log.text = log_text;
    g_on_log.hook = [] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
    };
    CHECK(!send(), "it says it was stopped");
    CHECK(g_on_log.hook == nullptr, "after the change");
    rac_logger_set_min_level(level);
    CHECK(count_assigned_models() == 0, "the other account does not get them");
    CHECK(is_registered("assigned-model") == first_is_kept && !is_registered("second-model"),
          "the registry only has what was kept before the change");
}

void run_sign_out_while_the_last_model_is_kept(const char* label,
                                               const std::function<bool()>& send) {
    std::fprintf(stdout, "-- %s: a sign-out while the last model is kept --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    rac_model_assignment_clear_cache();  // the start has asked for them too
    const rac_log_level_t level = rac_logger_get_min_level();
    rac_logger_set_min_level(RAC_LOG_DEBUG);
    g_on_log.text = "Model saved";
    g_on_log.hook = [] { g_on_log.hook = [] { rac_auth_clear(); }; };  // at the second of two
    CHECK(!send(), "it says it was stopped");
    CHECK(g_on_log.hook == nullptr, "after the sign-out");
    rac_logger_set_min_level(level);
    CHECK(count_assigned_models() == 0, "nothing is stored");
}

void run_sign_out_before_the_files_are_looked_at() {
    std::fprintf(stdout, "-- a refresh: a sign-out right after the catalog came --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(refreshes_local_models(), "a refresh goes on with the files");
    g_on_log.text = "Remote catalog refreshed";
    g_on_log.hook = [] { rac_auth_clear(); };
    CHECK(!refreshes_local_models() && g_on_log.hook == nullptr, "but not after the sign-out");
}

void run_sign_out_while_the_files_are_looked_at() {
    std::fprintf(stdout, "-- a refresh: a sign-out while it looks at the files --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    const rac_platform_adapter_t* original = rac_get_platform_adapter();
    static rac_platform_adapter_t with_files;
    with_files = *original;
    with_files.file_list_directory = [](const char*, rac_directory_entry_t*, size_t*, void*) {
        return RAC_ERROR_FILE_NOT_FOUND;
    };
    rac_set_platform_adapter(&with_files);
    CHECK(refresh_catalog(), "a refresh looks at the files");
    g_on_log.text = "Refresh rescan";
    g_on_log.hook = [] { rac_auth_clear(); };
    const auto result = send_catalog_refresh();
    CHECK(g_on_log.hook == nullptr && result.error().c_abi_code() == RAC_ERROR_CANCELLED &&
              !result.has_models(),
          "it says it was stopped, and gives no models");
    rac_set_platform_adapter(original);
}

void run_keyless_session() {
    std::fprintf(stdout, "-- keyless development --\n");
    g_secure_storage.clear();
    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");

    CHECK(g_http.empty(), "no authenticate or assignments call");
    CHECK(g_device.empty(), "no device registration");
    CHECK(!g_telemetry.empty() && !g_telemetry.back().requires_auth,
          "telemetry is still sent, and needs no token");
    CHECK(!rac_auth_is_authenticated(), "there is no token to attach");
    CHECK(rac_sdk_get_fresh_access_token() == nullptr && g_http.empty(),
          "and asking for one sends nothing");
    CHECK(!refresh_catalog() && g_http.empty(), "a catalog refresh fails without a request");
}

void run_keyless_session_after_an_account() {
    std::fprintf(stdout, "-- keyless development after a run with an account --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    { const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey); }
    const auto stored = g_secure_storage;
    CHECK(!stored.empty(), "the first run stores its tokens");

    {
        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
        CHECK(!g_telemetry.empty(), "telemetry is still sent");
        CHECK(rac_auth_get_access_token() == nullptr, "without the stored account's token");
        CHECK(rac_auth_get_organization_id() == nullptr, "and without its organization");
        // Other bindings restore after the state is set.
        CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_FILE_NOT_FOUND,
              "a later restore finds nothing");
        CHECK(rac_auth_get_access_token() == nullptr, "and brings no token back");
    }
    CHECK(g_secure_storage == stored, "the stored tokens are kept");

    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
    CHECK(find_http("/api/v1/auth/sdk/refresh") != nullptr, "the next signed-in run reuses them");
}

void run_start_with_another_account(const char* label, const char* api_key, const char* base_url,
                                    bool stored_by_an_older_version = false) {
    std::fprintf(stdout, "-- a start with %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    { const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey); }
    if (stored_by_an_older_version)
        g_secure_storage.erase(RAC_KEY_ACCOUNT);
    const auto stored = g_secure_storage;

    const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, api_key, base_url);
    int sign_ins = 0;
    for (const auto& request : g_http) {
        CHECK(!request.body_has("refresh-token"), "the stored token is not sent");
        if (request.url == std::string(base_url) + "/api/v1/auth/sdk/authenticate")
            ++sign_ins;
    }
    CHECK(sign_ins == 1, "it signs in with its own key");
    CHECK(g_secure_storage != stored, "its own account is stored");

    // Other bindings restore after the state is set.
    g_secure_storage = stored;
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_FILE_NOT_FOUND, "a later restore finds none");
    CHECK(g_secure_storage.empty(), "and removes them");
}

/** Two processes that share the storage can mix what they write. */
void run_start_with_credentials_of_two_accounts() {
    std::fprintf(stdout, "-- a start with stored credentials of two accounts --\n");
    constexpr const char* kForeign = "of-another-account";
    for (const char* key : {RAC_KEY_ACCESS_TOKEN, RAC_KEY_REFRESH_TOKEN, RAC_KEY_DEVICE_ID,
                            RAC_KEY_USER_ID, RAC_KEY_ORGANIZATION_ID, RAC_KEY_ACCOUNT}) {
        g_secure_storage.clear();
        g_token_lifetime_seconds = 3600;
        { const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey); }
        g_secure_storage[key] = kForeign;

        const SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION, kApiKey);
        CHECK(find_http("/api/v1/auth/sdk/refresh") == nullptr, key);
        CHECK(find_http("/api/v1/auth/sdk/authenticate") != nullptr, "it signs in instead");
        CHECK(g_secure_storage.at(RAC_KEY_ACCESS_TOKEN) != kForeign, "and stores its own");
        const auto stored = g_secure_storage.find(key);  // the answer does not have all of them
        CHECK(stored == g_secure_storage.end() || stored->second != kForeign, "in its place");
    }
}

/** The next account of the same process does not get the assigned models of the last one. */
void run_assignments_of_another_account(const char* label, const char* api_key,
                                        const char* base_url) {
    std::fprintf(stdout, "-- assigned models after a start with %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_assigned_models() == 2, "the first account has two");
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_http("/api/v1/model-assignments/for-sdk") == 1, "a new start with it keeps it");

    g_assignments_answer = Answer::kBusy;
    session.set_base_url(base_url);
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, api_key);
    CHECK(count_assigned_models() == 0, "the other one gets none when the backend has no answer");
    CHECK(!refresh_catalog(), "and a refresh says so");

    g_assignments_answer = Answer::kTokens;
    CHECK(refresh_catalog() && count_assigned_models() == 2, "its own come with the next answer");
    CHECK(g_http.back().url.rfind(base_url, 0) == 0 && g_http.back().header("apikey") == api_key,
          "from its backend, with its key");
}

/** The answer to a sign-in comes when the app already starts with another key or backend. */
void run_switch_during_the_sign_in(const char* label, const char* api_key, const char* base_url) {
    std::fprintf(stdout, "-- a switch to %s during the sign-in --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    g_on_authenticate = [&] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, api_key, base_url, "contract-device");
    };
    retry_http();
    CHECK(g_on_authenticate == nullptr, "the first account signs in");
    CHECK(!rac_auth_is_authenticated() && g_secure_storage.empty(), "its late answer is dropped");

    retry_http();
    CHECK(rac_auth_is_authenticated(), "the other one signs in");
    CHECK(g_http.size() == 2, "with a request of its own");
    CHECK(g_http.back().url.rfind(base_url, 0) == 0 && g_http.back().header("apikey") == api_key,
          "to its backend, with its key");
}

/** What a sign-in reports is not sent for the account that started meanwhile. */
void run_switch_before_a_sign_in_reports() {
    std::fprintf(stdout, "-- another key before the sign-in reports --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    const auto start = [&](const char* api_key) {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, api_key, kBaseUrl, "contract-device");
    };
    const auto switch_account = [&] { start("another-key"); };
    // What is sent when the first account signs in, and then the second one.
    const auto count_after = [&](const char* event_type, const std::function<void()>& sign_in) {
        g_telemetry.clear();
        start(kApiKey);
        sign_in();
        retry_http();
        session.flush_telemetry();
        CHECK(rac_auth_is_authenticated(), "the second account signs in");
        return count_telemetry(event_type);
    };
    // The answer to a renewal, so the second sign-in reports something else.
    const auto renew = [&](const std::string& json) {
        return rac::auth::handle_token_response(json.c_str(), true, rac::auth::current_session(),
                                                switch_account);
    };

    CHECK(count_after("auth.failed",
                      [&] {
                          g_authenticate_answer = Answer::kMalformed;
                          g_on_authenticate = switch_account;
                          retry_http();
                          g_authenticate_answer = Answer::kTokens;
                      }) == 0,
          "not a late answer that nobody can read");
    CHECK(count_after("auth.token_refreshed",
                      [&] {
                          CHECK(renew(token_response("access-token")) == RAC_SUCCESS,
                                "the first account gets its token");
                      }) == 0,
          "not the token of the first");
    CHECK(count_after("auth.failed", [&] { (void)renew("no json"); }) == 0, "nor its failure");
}

/** The same during phase 2, which registers the device when it has signed in. */
void run_switch_during_phase_2() {
    std::fprintf(stdout, "-- another key during the sign-in of phase 2 --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    g_on_authenticate = [&] {
        session.start_phase_1(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    };
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(g_on_authenticate == nullptr, "the first start signs in");
    CHECK(g_device.empty(), "and does not register the device for the second one");

    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "another-key");
    CHECK(g_device.size() == 1, "which registers it itself");
}

/** Without a token the backend refuses a registration and the model assignments. */
void run_start_without_a_token(const char* label, Answer authenticate) {
    std::fprintf(stdout, "-- a start that gets no token, %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    g_authenticate_answer = authenticate;
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(count_http("/api/v1/auth/sdk/authenticate") == 1, "it tries to sign in");
    CHECK(g_device.empty(), "does not register the device");
    CHECK(count_http("/api/v1/model-assignments/for-sdk") == 0, "and asks for no assignments");

    g_authenticate_answer = Answer::kTokens;
    session.start(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    CHECK(g_device.size() == 1 && count_http("/api/v1/model-assignments/for-sdk") == 1,
          "the next start does both");
}

/** The answer comes when the app already starts with the first account again. */
void run_switch_and_back_during_the_sign_in(const char* other_key, const char* other_url) {
    std::fprintf(stdout, "-- a switch to key \"%s\" at %s and back during the sign-in --\n",
                 other_key, other_url);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, "");
    rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    g_on_authenticate = [&] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, other_key, other_url, "contract-device");
        rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    };
    retry_http();
    CHECK(g_on_authenticate == nullptr, "the first start signs in");
    CHECK(!rac_auth_is_authenticated() && g_secure_storage.empty(), "its late answer is dropped");

    retry_http();
    CHECK(rac_auth_is_authenticated() && g_http.size() == 2, "the last start signs in itself");
}

/** The app sets another key, or none, and a request asks for a token before phase 1 has run. */
void run_switch_before_phase_1(const char* next_key, int token_lifetime_seconds) {
    std::fprintf(stdout, "-- key \"%s\" before phase 1, token of %d seconds --\n", next_key,
                 token_lifetime_seconds);
    g_secure_storage.clear();
    g_token_lifetime_seconds = token_lifetime_seconds;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_http.clear();
    g_secure_storage_calls = 0;
    rac_state_initialize(RAC_ENV_DEVELOPMENT, next_key, kBaseUrl, "contract-device");
    CHECK(rac_sdk_get_fresh_access_token() == nullptr, "it does not get the old account's");
    CHECK(g_http.empty(), "and the old account is not renewed");
    CHECK(g_secure_storage_calls == 0, "nor is its storage called, which can be another isolate's");

    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_FILE_NOT_FOUND && !rac_auth_is_authenticated(),
          "the stored tokens are not the next account's");
    CHECK(g_secure_storage.empty() == (next_key[0] != '\0'), "only a run without a key keeps them");
}

/** The app sets another key or backend, or no key, and signs in again before phase 1 has run. */
void run_retry_before_phase_1(const char* label, const char* next_key, const char* next_url) {
    std::fprintf(stdout, "-- a retry before phase 1, %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = 3600;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_http.clear();
    rac_state_initialize(RAC_ENV_DEVELOPMENT, next_key, next_url, "contract-device");
    CHECK(rac_auth_get_access_token() == nullptr, "the old account's token is gone at once");

    CHECK(retry_http().has_completed_http_setup(), "the retry succeeds");
    const bool has_key = next_key[0] != '\0';
    CHECK(g_http.size() == (has_key ? 1u : 0u), "only a run with a key signs in");
    CHECK(rac_auth_is_authenticated() == has_key, "and has an account then");
    if (has_key) {
        CHECK(g_http.back().url.rfind(next_url, 0) == 0 &&
                  g_http.back().header("apikey") == next_key,
              "at its backend, with its key");
    }
}

/** The app sets another key, or none, and stops before phase 1. */
void run_shutdown_after_a_switch(const char* next_key, int token_lifetime_seconds) {
    std::fprintf(stdout, "-- shutdown after key \"%s\", token of %d seconds --\n", next_key,
                 token_lifetime_seconds);
    g_secure_storage.clear();
    g_token_lifetime_seconds = token_lifetime_seconds;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_telemetry_fails = true;
    session.track_event();
    g_telemetry_fails = false;
    rac_state_initialize(RAC_ENV_DEVELOPMENT, next_key, kBaseUrl, "contract-device");
    g_http.clear();
    g_telemetry.clear();
    rac_state_shutdown();
    CHECK(count_telemetry("contract.event") == 0, "the last account's batch is not sent");
    if (next_key[0] != '\0') {
        CHECK(g_telemetry.empty(), "no batch is sent for an account that never signed in");
    } else {
        CHECK(g_telemetry.size() == 1 && count_telemetry("sdk.init") == 1 &&
                  !g_telemetry.back().requires_auth,
              "a run without a key reports its shutdown, without an account");
    }
    CHECK(rac_sdk_get_fresh_access_token() == nullptr, "a request after it gets none either");
    CHECK(g_http.empty(), "and the old account is not renewed");
}

/** A request waits for a renewal while the app signs in to another account. */
void run_switch_during_a_renewal() {
    std::fprintf(stdout, "-- a switch to another account during a renewal --\n");
    g_secure_storage.clear();
    g_token_lifetime_seconds = 1;
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, kApiKey);
    g_token_lifetime_seconds = 3600;
    g_on_refresh = [] {
        std::thread([] {
            rac_auth_clear();
            rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
            const std::string answer = token_response("another-token");
            rac_auth_handle_authenticate_response(answer.c_str());
        }).join();
    };
    CHECK(rac_sdk_get_fresh_access_token() == nullptr, "the request gets no token");
    CHECK(g_on_refresh == nullptr, "after its renewal was sent");
    const char* token = rac_sdk_get_fresh_access_token();
    CHECK(token && std::strcmp(token, "another-token") == 0, "the next one gets the new account's");
}

/** An app that signs out when it hears of the sign-in, or of a renewed token. */
void run_sign_out_when_a_sign_in_reports(const char* label, int token_lifetime_seconds) {
    std::fprintf(stdout, "-- a sign-out in the event handler of %s --\n", label);
    g_secure_storage.clear();
    g_token_lifetime_seconds = token_lifetime_seconds;
    static bool signs_out = false;
    const char* first_key = token_lifetime_seconds > 0 ? kApiKey : "";
    SdkSession session(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT, first_key);
    g_token_lifetime_seconds = 3600;
    rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, kBaseUrl, "contract-device");
    signs_out = true;
    const uint64_t subscription = rac_sdk_event_subscribe(
        [](const uint8_t* bytes, size_t size, void*) {
            ::runanywhere::v1::SDKEvent event;
            if (event.ParseFromArray(bytes, static_cast<int>(size)) && event.has_auth() &&
                std::exchange(signs_out, false))
                rac_auth_clear();
        },
        nullptr);
    const SdkInitResult result = retry_http();
    rac_sdk_event_unsubscribe(subscription);
    CHECK(!signs_out, "the app hears of it");
    CHECK(!rac_auth_is_authenticated(), "and signs out");
    CHECK(!result.has_completed_http_setup(), "so it is not reported as signed in");
    CHECK(retry_http().has_completed_http_setup(), "the next one is");
}

void run_sign_in_request() {
    rac_sdk_config_t config = {};
    config.device_id = "a-device";
    CHECK(rac_auth_build_authenticate_request(&config) == nullptr, "no sign-in without a key");
    config.api_key = "";
    CHECK(rac_auth_build_authenticate_request(&config) == nullptr, "nor with an empty one");
    config.api_key = "a-key";
    char* request = rac_auth_build_authenticate_request(&config);
    CHECK(request && std::string(request) == R"({"api_key":"a-key","device_id":"a-device"})",
          "a sign-in with a key is valid JSON");
    std::free(request);
    config.api_key = "a\x01\n\x1f\xc3\xa9";
    request = rac_auth_build_authenticate_request(&config);
    CHECK(request && std::string(request) ==
                         "{\"api_key\":\"a\\u0001\\n\\u001f\xc3\xa9\",\"device_id\":\"a-device\"}",
          "also with control characters in it");
    std::free(request);

    // A platform that signs in by itself builds the request from the stored configuration.
    config.environment = RAC_ENV_DEVELOPMENT;
    config.base_url = kBaseUrl;
    for (const size_t length : {1100, 5000}) {
        const std::string letters(length, 'k');
        const std::string long_key = letters + "\"\\";
        config.api_key = long_key.c_str();
        CHECK(rac_sdk_init(&config) == RAC_VALIDATION_OK, "a long key is stored");
        request = rac_auth_build_authenticate_request(rac_sdk_get_config());
        CHECK(request && std::string(request) == R"({"api_key":")" + letters +
                                                     R"(\"\\","device_id":"a-device",)" +
                                                     R"("platform":"","sdk_version":""})",
              "and sent whole");
        std::free(request);
    }
    rac_sdk_reset();
}

void run_refresh_request_with_a_long_token() {
    const std::string token(5000, 't');
    const std::string answer = R"({"access_token":"a-token","device_id":"a-device",)"
                               R"("expires_in":3600,"refresh_token":")" +
                               token + "\"}";
    CHECK(rac_auth_handle_authenticate_response(answer.c_str()) == RAC_SUCCESS,
          "a long refresh token is kept");
    char* request = rac_auth_build_refresh_request();
    CHECK(request && std::string(request) ==
                         R"({"device_id":"a-device","refresh_token":")" + token + "\"}",
          "and sent whole");
    std::free(request);
    rac_auth_reset();
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

int main() {
    std::fprintf(stdout, "test_backend_contract\n");
#if !defined(RAC_HAVE_PROTOBUF)
    std::fprintf(stdout, "  skip: two-phase init requires the protobuf runtime\n");
    return 0;
#else
    run_sign_in_request();
    run_refresh_request_with_a_long_token();
    run_authenticated_session();
    run_shutdown();
    run_token_refresh(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION);
    run_token_refresh(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT);
    run_token_renewal("refreshed", Answer::kTokens, Answer::kTokens, "refreshed-token", 0);
    run_token_renewal("refresh refused", Answer::kRefused, Answer::kTokens, "access-token", 1);
    run_token_renewal("no usable answer", Answer::kMalformed, Answer::kRefused, "", 1);
    run_token_renewal("an empty token", Answer::kEmptyToken, Answer::kTokens, "access-token", 1);
    run_token_renewal("offline", Answer::kUnreachable, Answer::kTokens, "access-token", 0);
    run_token_renewal("backend busy", Answer::kBusy, Answer::kTokens, "access-token", 0);
    run_renewal_while_the_backend_is_down("503 on the refresh", Answer::kBusy, Answer::kTokens);
    run_renewal_while_the_backend_is_down("503 on the sign-in", Answer::kRefused, Answer::kBusy);
    run_renewal_while_the_backend_is_down("404 on both", Answer::kMissing, Answer::kMissing);
    run_renewal_while_the_backend_is_down("no usable answer", Answer::kMalformed,
                                          Answer::kMalformed);
    run_renewal_while_the_backend_is_down("offline for the sign-in", Answer::kRefused,
                                          Answer::kUnreachable);
    run_renewal_inside_a_registration();
    run_renewal_on_another_thread_for_a_registration();
    run_two_renewals_at_once();
    run_registration_while_the_device_is_read();
    run_switch_during_a_registration("the device is read", g_on_device_info, 0);
    run_switch_during_a_registration("the device is registered", g_on_device_post, 1);
    run_registration_knows_its_session();
    run_refused_key_with_a_locked_storage();
    run_start_of_development_with_a_key();
    run_failed_batches_of_a_short_run();
    run_renewal_sends_no_batch("the refresh succeeds", Answer::kTokens, "auth.token_refreshed");
    run_renewal_sends_no_batch("the answers are malformed", Answer::kMalformed, "auth.failed");
    run_renewal_with_a_registration_sends_no_batch("it fails", true, "device.registration.failed");
    run_renewal_with_a_registration_sends_no_batch("it succeeds", false, "device.registered");
    run_unsent_events_after_shutdown();
    run_restart_with_the_same_manager();
    run_restart_in_another_environment_with_the_same_manager();
    run_restart_with_a_detached_manager();
    run_switch_while_a_detached_manager_sends();
    run_unsent_event_of_a_detached_manager();
    run_new_manager_after_shutdown();
    run_new_manager_during_shutdown();
    run_restart_inside_a_shutdown();
    run_switch_at_the_beginning_of_a_shutdown();
    run_restart_before_phase_2("a start without a key", "", kBaseUrl, 0);
    run_restart_before_phase_2("a start with another key", "another-key", kBaseUrl, 0);
    run_restart_before_phase_2("a start with another backend", kApiKey,
                               "https://other.contract.test", 0);
    run_restart_before_phase_2("a start with the same account", kApiKey, kBaseUrl, 1);
    run_restart_before_phase_2_with_a_late_manager();
    run_switch_while_the_app_is_told_of_an_event();
    run_switch_while_tokens_are_stored();
    run_new_manager_during_a_start();
    run_new_manager_during_a_start_and_a_shutdown();
    run_refused_start();
    run_switch_inside_a_start();
    run_shutdown_inside_a_start();
    run_start_during_the_whole_shutdown("in the event handler", false);
    run_start_during_the_whole_shutdown("on another thread", true);
    run_starts_at_once();
    run_count_of_accounts();
    run_switch_during_a_delivery();
    run_late_token_answer("a sign-out", [] { rac_auth_clear(); });
    run_late_token_answer("another key", [] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
    });
    run_restart_without_a_key("the same backend", kBaseUrl, 1);
    run_restart_without_a_key("another backend", "https://other.contract.test", 0);
    run_restart_during_the_shutdown("a start without a key", kApiKey, "");
    run_restart_during_the_shutdown("a start with a key", "", kApiKey);
    run_shutdown_with_a_slow_backend();
    run_flush_on_another_thread();
    run_sign_out_during_renewal("the refresh succeeds", Answer::kTokens, "/auth/sdk/refresh", 0);
    run_sign_out_during_renewal("the refresh is refused", Answer::kRefused, "/auth/sdk/refresh", 0);
    run_sign_out_during_renewal("while signing in with the key", Answer::kRefused,
                                "/auth/sdk/authenticate", 1);
    const std::pair<const char*, std::function<bool()>> refreshes[] = {
        {"a catalog refresh", refresh_catalog},
        {"a refresh of the assignments", refresh_assignments},
        {"a fetch of the assignments", [] { return fetch_assignments(RAC_TRUE); }},
    };
    for (const auto& [label, send] : refreshes) {
        std::fprintf(stdout, "== %s ==\n", label);
        run_catalog_refresh_with_an_expired_token("the refresh succeeds", Answer::kTokens,
                                                  "Bearer refreshed-token", send);
        run_catalog_refresh_with_an_expired_token("the refresh is refused", Answer::kRefused,
                                                  "Bearer access-token", send);
    }
    run_assignment_fetch_without_an_output();
    run_two_fetches_with_an_expired_token();
    const auto use_another_backend = [] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, kApiKey, "https://other.contract.test",
                             "contract-device");
    };
    const auto use_another_key = [] {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, "another-key", kBaseUrl, "contract-device");
    };
    run_switch_during_a_catalog_refresh("another backend during the renewal", g_on_refresh,
                                        use_another_backend, 0);
    run_switch_during_a_catalog_refresh("another key during the renewal", g_on_refresh,
                                        use_another_key, 0);
    run_switch_during_a_catalog_refresh(
        "a sign-out during the renewal", g_on_refresh, [] { rac_auth_clear(); }, 0);
    run_switch_during_a_catalog_refresh("another key during the fetch", g_on_assignments,
                                        use_another_key, 1);
    run_switch_during_a_catalog_refresh("another backend during the fetch", g_on_assignments,
                                        use_another_backend, 1);
    run_calls_bound_to_a_session();
    run_storage_bound_to_a_session();
    run_keyless_session();
    run_keyless_session_after_an_account();
    run_start_with_another_account("another key", "another-api-key", kBaseUrl);
    run_start_with_another_account("another backend", kApiKey, "https://other.contract.test");
    run_start_with_another_account("tokens of an older version", kApiKey, kBaseUrl, true);
    run_start_with_credentials_of_two_accounts();
    run_assignments_of_another_account("another key", "another-api-key", kBaseUrl);
    run_assignments_of_another_account("another backend", kApiKey, "https://other.contract.test");
    run_switch_during_the_sign_in("another key", "another-api-key", kBaseUrl);
    run_switch_during_the_sign_in("another backend", kApiKey, "https://other.contract.test");
    run_switch_before_a_sign_in_reports();
    run_switch_during_phase_2();
    run_start_without_a_token("offline", Answer::kUnreachable);
    run_start_without_a_token("a refused key", Answer::kRefused);
    run_switch_and_back_during_the_sign_in("another-key", kBaseUrl);
    run_switch_and_back_during_the_sign_in(kApiKey, "https://other.contract.test");
    run_switch_and_back_during_the_sign_in("", kBaseUrl);
    for (const char* next_key : {"another-key", ""}) {
        run_switch_before_phase_1(next_key, 3600);
        run_switch_before_phase_1(next_key, 1);
        run_shutdown_after_a_switch(next_key, 3600);
        run_shutdown_after_a_switch(next_key, 1);
    }
    run_retry_before_phase_1("another key", "another-key", kBaseUrl);
    run_retry_before_phase_1("another backend", kApiKey, "https://other.contract.test");
    run_retry_before_phase_1("no key", "", kBaseUrl);
    run_switch_during_a_renewal();
    run_sign_out_when_a_sign_in_reports("a sign-in", 0);
    run_sign_out_when_a_sign_in_reports("a renewal", 1);
    // These change the process for all that follow.
    run_switch_while_an_event_is_tracked();
    use_platform_storage();
    run_registration_for_another_account();
    run_registration_with_a_failing_storage();
    run_switch_while_the_registration_is_stored("the account", g_on_platform_store, false);
    run_switch_while_the_registration_is_stored("the flag", g_on_set_registered, true);
    run_switch_while_the_registration_is_read();
    run_switch_while_the_flag_is_read();
    run_switch_while_an_older_registration_is_stored();
    run_switch_while_the_full_queue_is_logged();
    const auto force_fetch = [] { return fetch_assignments(RAC_TRUE); };
    run_switch_before_the_models_are_returned("a fetch", "Parsed", false, force_fetch);
    run_switch_before_the_models_are_returned("a fetch", "Model saved", true, force_fetch);
    run_switch_before_the_models_are_returned("a refresh", "Model saved", true,
                                              refresh_assignments);
    run_sign_out_while_the_last_model_is_kept("a fetch", force_fetch);
    run_sign_out_while_the_last_model_is_kept("a refresh", refresh_assignments);
    run_sign_out_before_the_files_are_looked_at();
    run_sign_out_while_the_files_are_looked_at();
    for (const auto& [label, send] : refreshes)
        run_switch_while_a_refresh_waits(label, send);
    for (const char* next_key : {"another-key", ""}) {
        run_switch_during_a_download(next_key, true);
        run_switch_during_a_download(next_key, false);
    }
    std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
    return fail_count == 0 ? 0 : 1;
#endif
}

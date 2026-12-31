/**
 * @file sdk_init.cpp
 * @brief Canonical two-phase SDK initialization C ABI.
 *
 * Implementation of rac_sdk_init.h. The bodies are deliberately thin: they
 * delegate to existing internal subsystems (rac_state, rac_auth_*,
 * rac_device_manager_*, rac_model_assignment_*). The platform SDK still owns
 * its concurrency primitive (Task.detached / Mutex / Future) and any
 * MainActor-isolated platform-plugin registration; this file owns the
 * deterministic, linear C call sequence that today is duplicated in five SDK
 * languages.
 *
 * Still platform-owned:
 *   - Platform-plugin (MainActor / Android Context / JS runtime) registration.
 *     Commons cannot call UIKit/AppKit, Android framework APIs, Nitro, Dart
 *     plugin channels, or browser OPFS directly; SDKs register those adapters
 *     before Phase 2.
 *   - Native transport implementations. Phase 2 sends HTTP through the
 *     registered rac_http_transport_t adapter; the underlying URLSession,
 *     OkHttp, dart:io/foundation URLSession, RN, or browser fetch code remains
 *     in the owning SDK.
 */

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "core/internal/sdk_state_internal.h"
#include "infrastructure/device/device_registration_internal.h"
#include "infrastructure/events/sdk_event_publish.h"
#include "infrastructure/model_management/model_assignment_internal.h"
#include "infrastructure/network/auth_session_internal.h"
#include "infrastructure/network/base_url.h"
#include "infrastructure/telemetry/telemetry_manager_internal.h"
#include "rac/core/rac_benchmark.h"  // rac_monotonic_now_ms
#include "rac/core/rac_core.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/device/rac_device_manager.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/http/rac_http_client.h"
#include "rac/infrastructure/http/rac_http_transport.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/infrastructure/network/rac_auth_manager.h"
#include "rac/infrastructure/network/rac_dev_config.h"
#include "rac/infrastructure/network/rac_endpoints.h"
#include "rac/infrastructure/network/rac_environment.h"
#include "rac/lifecycle/rac_sdk_init.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "errors.pb.h"
#include "model_types.pb.h"
#include "sdk_init.pb.h"
#endif

namespace {

#if defined(RAC_HAVE_PROTOBUF)

using ::runanywhere::v1::SDKEnvironment;
using ::runanywhere::v1::SdkInitPhase1Request;
using ::runanywhere::v1::SdkInitPhase2Request;
using ::runanywhere::v1::SdkInitResult;

// -- helpers ----------------------------------------------------------------

rac_environment_t to_rac_environment(SDKEnvironment env) {
    // model_types.proto's SDKEnvironment is now the single environment
    // vocabulary (SdkInitEnvironment was deleted). Its zero is UNSPECIFIED,
    // not DEVELOPMENT — commons fails closed on an unset/unrecognized value
    // by treating it as DEVELOPMENT rather than silently promoting to
    // PRODUCTION.
    if (env == ::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION) {
        return RAC_ENV_PRODUCTION;
    }
    return RAC_ENV_DEVELOPMENT;
}

rac_result_t serialize_result(const SdkInitResult& result, rac_proto_buffer_t* out) {
    const size_t size = result.ByteSizeLong();
    std::vector<uint8_t> bytes(size);
    if (size > 0 && !result.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
        rac_proto_buffer_set_error(out, RAC_ERROR_EVENT_PUBLISH_FAILED,
                                   "Failed to serialize SdkInitResult");
        return RAC_ERROR_EVENT_PUBLISH_FAILED;
    }
    return rac_proto_buffer_copy(bytes.data(), size, out);
}

// Populate result.error with the canonical SDKError shape so SDK error
// converters can round-trip the failure cleanly. Mirrors what every SDK does
// today by hand in its Phase 1 catch block.
void set_error_from_code(SdkInitResult* result, rac_result_t code, const char* fallback_message) {
    auto* err = result->mutable_error();
    const int32_t signed_code = static_cast<int32_t>(code);
    const int32_t abs_code = signed_code < 0 ? -signed_code : signed_code;
    err->set_code(static_cast<::runanywhere::v1::ErrorCode>(abs_code));
    if (signed_code != 0) {
        err->set_c_abi_code(signed_code);
    }
    const char* msg = rac_error_message(code);
    err->set_message((msg && *msg != '\0') ? msg : (fallback_message ? fallback_message : ""));
    err->set_severity(::runanywhere::v1::ERROR_SEVERITY_ERROR);
    err->set_category(::runanywhere::v1::ERROR_CATEGORY_CONFIGURATION);
    err->set_timestamp_ms(rac_monotonic_now_ms());
}

bool environment_requires_external_config(rac_environment_t env) {
    return rac_env_requires_auth(env);
}

bool http_setup_applicable_for_state() {
    const rac_environment_t env = rac_state_get_environment();
    const char* api_key = rac_state_get_api_key();
    const char* base_url = rac_state_get_base_url();
    // Every environment reaches the backend through a usable base URL — there is
    // no direct-to-datastore path anymore.
    if (!rac_dev_config_is_usable_http_url(base_url)) {
        return false;
    }
    // Keyless development is a valid HTTP setup: unauthenticated PUBLIC-org
    // ingestion. Auth-required environments need a usable API key.
    return rac_dev_config_is_usable_credential(api_key) || !rac_env_auth_expected(env, api_key);
}

std::string warning_from_code(const char* prefix, rac_result_t code) {
    const char* message = rac_error_message(code);
    std::string warning = prefix != nullptr ? prefix : "operation failed";
    warning += ": ";
    warning += (message != nullptr && message[0] != '\0') ? message : "unknown error";
    return warning;
}

void append_warning(SdkInitResult* result, const std::string& warning) {
    if (result == nullptr || warning.empty()) {
        return;
    }
    if (result->warning().empty()) {
        result->set_warning(warning);
        return;
    }
    result->set_warning(result->warning() + "; " + warning);
}

bool has_nonempty_string(const char* value) {
    return value != nullptr && value[0] != '\0';
}

rac_sdk_config_t current_sdk_config_or_state(rac_environment_t env) {
    const rac_sdk_config_t* stored = rac_sdk_get_config();
    rac_sdk_config_t config = {};
    config.environment = env;
    config.api_key = rac_state_get_api_key();
    config.base_url = rac_state_get_base_url();
    config.device_id = rac_state_get_device_id();
    config.platform =
        (stored != nullptr && has_nonempty_string(stored->platform)) ? stored->platform : "unknown";
    config.sdk_version = (stored != nullptr && has_nonempty_string(stored->sdk_version))
                             ? stored->sdk_version
                             : rac_sdk_get_version();
    return config;
}

std::vector<rac_http_header_kv_t> control_plane_headers(const rac_sdk_config_t& config) {
    const rac_http_header_kv_t* defaults = nullptr;
    size_t default_count = 0;
    std::vector<rac_http_header_kv_t> headers;
    if (rac_http_default_headers(&defaults, &default_count) == RAC_SUCCESS && defaults != nullptr) {
        headers.reserve(default_count + 2);
        for (size_t i = 0; i < default_count; ++i) {
            headers.push_back(defaults[i]);
        }
    }
    if (has_nonempty_string(config.platform)) {
        headers.push_back({"X-Platform", config.platform});
    }
    if (has_nonempty_string(config.api_key)) {
        headers.push_back({"apikey", config.api_key});
    }
    return headers;
}

/** What a failed answer to a token request means. Only 401 and 403 are about the credentials. */
rac_result_t token_request_error(int32_t status) {
    if (status == 401 || status == 403) {
        return RAC_ERROR_UNAUTHORIZED;
    }
    const bool temporary = status == 408 || status == 429 || status >= 500;
    return temporary ? RAC_ERROR_SERVER_ERROR : RAC_ERROR_HTTP_ERROR;
}

/**
 * Posts to the refresh or the authenticate endpoint and applies the answer for `session`.
 * For `before_callbacks` see rac::auth::handle_token_response().
 *
 * @return RAC_ERROR_UNAUTHORIZED when the backend refuses the credentials,
 *         RAC_ERROR_SERVER_ERROR when it cannot answer now, and
 *         RAC_ERROR_HTTP_ERROR for any other failed answer.
 */
rac_result_t request_tokens(rac_environment_t env, const char* request_json, bool refresh,
                            const rac::auth::Session& session,
                            const std::function<void()>& before_callbacks) {
    if (!has_nonempty_string(request_json)) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    const char* endpoint = refresh ? RAC_ENDPOINT_REFRESH : RAC_ENDPOINT_AUTHENTICATE;
    const char* base_url = rac_state_get_base_url();
    if (!has_nonempty_string(base_url)) {
        return RAC_ERROR_INVALID_CONFIGURATION;
    }

    if (rac_http_transport_is_registered() != RAC_TRUE) {
        return RAC_ERROR_FEATURE_NOT_AVAILABLE;
    }

    char url[2048] = {};
    if (rac_build_url(base_url, endpoint, url, sizeof(url)) < 0) {
        return RAC_ERROR_INVALID_CONFIGURATION;
    }

    rac_sdk_config_t config = current_sdk_config_or_state(env);
    std::vector<rac_http_header_kv_t> headers = control_plane_headers(config);

    rac_http_client_t* client = nullptr;
    rac_result_t rc = rac_http_client_create(&client);
    if (rc != RAC_SUCCESS) {
        return rc;
    }

    rac_http_response_t response = {};
    const size_t request_len = std::strlen(request_json);
    rac_http_request_t request = {};
    request.method = "POST";
    request.url = url;
    request.headers = headers.empty() ? nullptr : headers.data();
    request.header_count = headers.size();
    request.body_bytes = reinterpret_cast<const uint8_t*>(request_json);
    request.body_len = request_len;
    request.timeout_ms = rac_env_default_http_timeout_ms(env);
    // Auth/refresh requests carry API credentials and may carry refresh
    // tokens in the JSON body. Never replay either across a redirect.
    request.follow_redirects = RAC_FALSE;

    // Last, so the key or token of one account never goes to the backend of another.
    rc = session == rac::auth::current_session()
             ? rac_http_request_send(client, &request, &response)
             : RAC_ERROR_CANCELLED;
    rac_http_client_destroy(client);

    if (rc != RAC_SUCCESS) {
        rac_http_response_free(&response);
        return rc;
    }

    if (response.status < 200 || response.status >= 300) {
        const rac_result_t error = token_request_error(response.status);
        rac_http_response_free(&response);
        return error;
    }

    if (response.body_bytes == nullptr || response.body_len == 0) {
        rac_http_response_free(&response);
        return RAC_ERROR_INVALID_RESPONSE;
    }

    std::string body(reinterpret_cast<const char*>(response.body_bytes), response.body_len);
    rac_http_response_free(&response);

    const rac_result_t result =
        rac::auth::handle_token_response(body.c_str(), refresh, session, before_callbacks);
    if (result == RAC_SUCCESS || result == RAC_ERROR_SECURE_STORAGE_FAILED ||
        result == RAC_ERROR_CANCELLED) {
        return result;
    }
    return RAC_ERROR_INVALID_RESPONSE;
}

rac_result_t perform_token_refresh(SdkInitResult* result, const rac::auth::Session& session,
                                   const std::function<void()>& before_callbacks);

// Whether this thread signs in or renews. That publishes auth events, and those
// can send telemetry on this thread, which asks for a token again.
thread_local bool t_authenticating = false;

struct AuthenticationScope {
    AuthenticationScope() { t_authenticating = true; }
    ~AuthenticationScope() { t_authenticating = false; }
};

/**
 * Signs in, or renews the token of the account that is signed in. A sign-out
 * after `session` was taken wins over both. One thread does it at a time; the
 * others wait and then find a fresh token.
 */
rac_result_t perform_authentication(SdkInitResult* result, const rac::auth::Session& session) {
    if (result == nullptr) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (t_authenticating) {
        return RAC_ERROR_SERVICE_BUSY;
    }
    static std::mutex mutex;
    std::unique_lock<std::mutex> turn(mutex);
    // Called before events and a registration reach the platform, see
    // rac::auth::handle_token_response().
    const auto end_turn = [&turn] {
        if (turn.owns_lock()) {
            turn.unlock();
        }
    };
    const AuthenticationScope scope;

    // There is a token, or none is needed. It does not count when it belongs to another
    // account: whoever hears of a sign-in can sign out or start with another key.
    const auto is_done = [&] {
        const bool is_ours = session == rac::auth::current_session();
        result->set_has_completed_http_setup(is_ours);
        return is_ours ? RAC_SUCCESS : RAC_ERROR_CANCELLED;
    };

    // Single gate, shared with phase-2 step 2 (register/assignments): a JWT is
    // fetched and renewed exactly when this env+key combination expects one. A
    // split predicate previously let "skip auth" (env says development) coexist
    // with "register with a bearer token" (key present), wedging every JWT-gated
    // request behind an API-key bearer.
    const rac_environment_t env = rac_state_get_environment();
    if (!rac_env_auth_expected(env, rac_state_get_api_key())) {
        // Keyless development: requests go out unauthenticated (PUBLIC org),
        // there is no token to fetch.
        return is_done();
    }

    const auto has_fresh_token = [] {
        return rac_auth_is_authenticated() && !rac_auth_needs_refresh();
    };
    if (has_fresh_token()) {
        return is_done();
    }
    const bool renewing = rac_auth_is_authenticated();
    if (renewing) {
        const rac_result_t refresh_rc = perform_token_refresh(result, session, end_turn);
        if (refresh_rc == RAC_SUCCESS) {
            return is_done();
        }
        if (refresh_rc != RAC_ERROR_UNAUTHORIZED && refresh_rc != RAC_ERROR_HTTP_ERROR &&
            refresh_rc != RAC_ERROR_INVALID_RESPONSE &&
            refresh_rc != RAC_ERROR_INVALID_CONFIGURATION) {
            // Offline, timeout or a backend that cannot answer now — keep the
            // persisted tokens so a later retry can still refresh.
            return refresh_rc;
        }
        // The backend rejected the refresh token (expired/rotated) or the
        // persisted state is unusable: sign in with the API key instead.
        RAC_LOG_WARNING("SDKInit", "Token refresh rejected (rc=%d), re-authenticating", refresh_rc);
        if (!turn.owns_lock()) {
            turn.lock();
            if (has_fresh_token()) {  // from another thread meanwhile
                return is_done();
            }
        }
    }

    const char* base_url = rac_state_get_base_url();
    if (!has_nonempty_string(base_url)) {
        result->set_has_completed_http_setup(false);
        return RAC_ERROR_INVALID_CONFIGURATION;
    }
    if (!has_nonempty_string(rac_state_get_api_key())) {
        result->set_has_completed_http_setup(false);
        return RAC_ERROR_INVALID_CONFIGURATION;
    }

    rac_sdk_config_t config = current_sdk_config_or_state(env);
    char* request_json = rac_auth_build_authenticate_request(&config);
    if (request_json == nullptr) {
        result->set_has_completed_http_setup(false);
        return RAC_ERROR_INVALID_CONFIGURATION;
    }

    const rac_result_t rc =
        request_tokens(env, request_json, /*refresh=*/false, session, end_turn);
    std::free(request_json);
    if (rc != RAC_SUCCESS) {
        // Only a refused key ends the account. After any other failure the old
        // tokens stay, so the next request tries to renew them again.
        const rac_result_t dropped = renewing && rc == RAC_ERROR_UNAUTHORIZED
                                         ? rac::auth::drop_tokens(session)
                                         : RAC_SUCCESS;
        result->set_has_completed_http_setup(false);
        return dropped != RAC_SUCCESS ? dropped : rc;
    }

    return is_done();
}

rac_result_t perform_token_refresh(SdkInitResult* result, const rac::auth::Session& session,
                                   const std::function<void()>& before_callbacks) {
    if (result == nullptr) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    char* request_json = rac_auth_build_refresh_request();
    if (request_json == nullptr) {
        result->set_has_completed_http_setup(false);
        return RAC_ERROR_INVALID_CONFIGURATION;
    }

    const rac_result_t rc =
        request_tokens(rac_state_get_environment(), request_json, /*refresh=*/true, session,
                       before_callbacks);
    std::free(request_json);
    if (rc != RAC_SUCCESS) {
        result->set_has_completed_http_setup(false);
    }
    return rc;
}

uint32_t clamp_count_to_u32(int count) {
    return static_cast<uint32_t>(std::max(0, count));
}

rac_result_t refresh_model_registry(SdkInitResult* result, bool force_refresh, bool rescan_local) {
    if (result == nullptr) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    rac_model_registry_handle_t registry = rac_get_model_registry();
    if (registry == nullptr) {
        return RAC_ERROR_NOT_INITIALIZED;
    }

    ::runanywhere::v1::ModelRegistryRefreshRequest request;
    request.set_include_remote_catalog(false);
    request.set_include_downloaded_state(true);
    request.set_force_refresh(force_refresh);
    request.set_rescan_local(rescan_local);

    const size_t size = request.ByteSizeLong();
    std::vector<uint8_t> bytes(size);
    if (size > 0 && !request.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
        return RAC_ERROR_EVENT_PUBLISH_FAILED;
    }

    rac_proto_buffer_t out = {};
    const rac_result_t rc =
        rac_model_registry_refresh_proto(registry, bytes.data(), bytes.size(), &out);
    if (rc != RAC_SUCCESS) {
        rac_proto_buffer_free(&out);
        return rc;
    }

    ::runanywhere::v1::ModelRegistryRefreshResult refresh_result;
    if (out.size > 0 && !refresh_result.ParseFromArray(out.data, static_cast<int>(out.size))) {
        rac_proto_buffer_free(&out);
        return RAC_ERROR_INVALID_RESPONSE;
    }
    rac_proto_buffer_free(&out);

    // discovered_count (a pure count-over-models derivation) was deleted;
    // models.models_size() is the same information.
    result->set_linked_models_count(clamp_count_to_u32(refresh_result.models().models_size()));
    return RAC_SUCCESS;
}

rac_result_t discover_downloaded_models(SdkInitResult* result) {
    if (result == nullptr) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    rac_model_registry_handle_t registry = rac_get_model_registry();
    if (registry == nullptr) {
        return RAC_ERROR_NOT_INITIALIZED;
    }

    ::runanywhere::v1::ModelDiscoveryRequest request;
    request.set_recursive(true);
    request.set_link_downloaded(true);
    request.set_include_built_in(false);
    request.set_include_user_imports(true);

    const size_t size = request.ByteSizeLong();
    std::vector<uint8_t> bytes(size);
    if (size > 0 && !request.SerializeToArray(bytes.data(), static_cast<int>(bytes.size()))) {
        return RAC_ERROR_EVENT_PUBLISH_FAILED;
    }

    rac_proto_buffer_t out = {};
    const rac_result_t rc =
        rac_model_registry_discover_proto(registry, bytes.data(), bytes.size(), &out);
    if (rc != RAC_SUCCESS) {
        rac_proto_buffer_free(&out);
        return rc;
    }

    ::runanywhere::v1::ModelDiscoveryResult discovery_result;
    if (out.size > 0 && !discovery_result.ParseFromArray(out.data, static_cast<int>(out.size))) {
        rac_proto_buffer_free(&out);
        return RAC_ERROR_INVALID_RESPONSE;
    }
    rac_proto_buffer_free(&out);

    // linked_count (a pure count-over-discovered_models derivation) was
    // deleted; count entries that matched an existing registry row directly.
    // discovered_orphans was deleted from SdkInitResult entirely -- delete
    // rather than try to preserve its meaning via another field.
    int32_t linked = 0;
    for (const auto& discovered : discovery_result.discovered_models()) {
        if (discovered.matched_registry()) {
            ++linked;
        }
    }
    result->set_linked_models_count(clamp_count_to_u32(linked));
    return RAC_SUCCESS;
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

extern "C" {

#if defined(RAC_HAVE_PROTOBUF)
namespace {

/**
 * Serialize the failed SdkInitResult. SdkInitResult was cut to 5 fields
 * (idl/sdk_init.proto): `phase` and `duration_ms` are gone, along with the
 * SdkInitPhase enum, so this no longer stamps either.
 */
rac_result_t phase1_failure(rac_result_t code, const char* message,
                            rac_proto_buffer_t* out_result) {
    SdkInitResult result;
    set_error_from_code(&result, code, message);
    return serialize_result(result, out_result);
}

struct StoredStart {
    rac_result_t state_result;
    rac_validation_result_t config_result;
    uint32_t run;  // see rac::telemetry::current_run()
};

/** Stores the state and the configuration of a start. */
StoredStart store_start(const rac_sdk_config_t& config) {
    StoredStart start = {};
    const auto store_config = [&] {
        start.config_result = rac_sdk_init(&config);
        start.run = rac::telemetry::current_run();
    };
    start.state_result = rac::state::initialize(config.environment, config.api_key, config.base_url,
                                                config.device_id, store_config);
    return start;
}

}  // namespace
#endif  // RAC_HAVE_PROTOBUF

rac_result_t rac_sdk_init_phase1_proto(const uint8_t* in_request_bytes, size_t in_size,
                                       rac_proto_buffer_t* out_RASdkInitResult) {
    if (!out_RASdkInitResult) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

#if !defined(RAC_HAVE_PROTOBUF)
    rac_proto_buffer_set_error(out_RASdkInitResult, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                               "rac_sdk_init_phase1_proto requires RAC_HAVE_PROTOBUF");
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    const int64_t start_ms = rac_monotonic_now_ms();

    // Single source of SDK lifecycle events (platform SDKs no longer hand-emit
    // duplicates): STARTED, then FAILED on every failure path or COMPLETED +
    // duration_ms on success. STARTED waits until the account of this run is
    // set, because telemetry sends it for that account, and until everything
    // else is stored, because an app can start again when it hears of it.
    const auto refuse = [out_RASdkInitResult](rac_result_t code, const char* message) {
        rac::events::publish_initialization_refused(code, message);
        return phase1_failure(code, message, out_RASdkInitResult);
    };

    const rac_result_t validate = rac_proto_bytes_validate(in_request_bytes, in_size);
    if (validate != RAC_SUCCESS) {
        return refuse(validate, "Invalid SdkInitPhase1Request bytes");
    }

    SdkInitPhase1Request request;
    if (in_size > 0) {
        const void* data = rac_proto_bytes_data_or_empty(in_request_bytes, in_size);
        if (!request.ParseFromArray(data, static_cast<int>(in_size))) {
            return refuse(RAC_ERROR_INVALID_ARGUMENT, "Failed to parse SdkInitPhase1Request");
        }
    }

    const rac_environment_t env = to_rac_environment(request.environment());
    const std::string api_key = request.api_key();
    const std::string base_url = rac::network::resolve_base_url(env, request.base_url().c_str());
    const std::string device_id = request.device_id();
    const std::string platform = request.platform();
    const std::string sdk_version =
        request.sdk_version().empty() ? std::string(rac_sdk_get_version()) : request.sdk_version();

    // Step 1: Validate inputs. Staging/production require API key + URL.
    // Development validates optionally (baked URL / keyless).
    if (environment_requires_external_config(env) || env == RAC_ENV_DEVELOPMENT) {
        const rac_validation_result_t key_check =
            rac_validate_api_key(api_key.empty() ? nullptr : api_key.c_str(), env);
        if (key_check != RAC_VALIDATION_OK) {
            return refuse(RAC_ERROR_INVALID_ARGUMENT, rac_validation_error_message(key_check));
        }
        const rac_validation_result_t url_check =
            rac_validate_base_url(base_url.empty() ? nullptr : base_url.c_str(), env);
        if (url_check != RAC_VALIDATION_OK) {
            return refuse(RAC_ERROR_INVALID_ARGUMENT, rac_validation_error_message(url_check));
        }
    }

    // Step 2: Initialize SDK state (environment + cached api_key + base_url +
    // device_id). After this returns, rac_state_is_initialized() == true and
    // every other commons subsystem can read these values without a vtable
    // round-trip. Mirrors RunAnywhere.swift Phase 1 step 3 + 4.5. Persistence
    // of api_key/base_url to Keychain/Keystore stays on the platform side
    // (Swift's KeychainManager.storeSDKParams) because OS storage policies
    // (kSecAttrAccessible* on Apple, Android Keystore-backed storage on Android)
    // are platform-specific.
    rac_sdk_config_t sdk_config = {};
    sdk_config.environment = env;
    sdk_config.api_key = api_key.c_str();
    sdk_config.base_url = base_url.c_str();
    sdk_config.device_id = device_id.c_str();
    sdk_config.platform = platform.empty() ? "unknown" : platform.c_str();
    sdk_config.sdk_version = sdk_version.c_str();

    const StoredStart start = store_start(sdk_config);
    if (start.state_result != RAC_SUCCESS) {
        return refuse(start.state_result, "The SDK is shutting down. Start it again after that.");
    }
    rac::events::publish_initialization_started(start.run);
    const auto fail = [out_RASdkInitResult, &start](rac_result_t code, const char* message) {
        rac::events::publish_initialization_failed(start.run, code, message);
        return phase1_failure(code, message, out_RASdkInitResult);
    };
    if (start.config_result != RAC_VALIDATION_OK) {
        return fail(RAC_ERROR_INVALID_CONFIGURATION,
                    rac_validation_error_message(start.config_result));
    }
    if (!rac_state_is_initialized()) {  // an app can shut it down in the event above
        return fail(RAC_ERROR_CANCELLED, "The SDK was shut down while it started.");
    }

    // Phase 1 complete. The INITIALIZATION_COMPLETED event still carries its
    // own duration_ms property (rac::events::publish_initialization_completed
    // takes it as a properties-map entry, independent of SdkInitResult).
    // A start with another account meanwhile has reported its own.
    if (start.run == rac::telemetry::current_run()) {
        rac::events::publish_initialization_completed(start.run, rac_monotonic_now_ms() - start_ms);
    }
    SdkInitResult result;
    return serialize_result(result, out_RASdkInitResult);
#endif  // RAC_HAVE_PROTOBUF
}

rac_result_t rac_sdk_init_phase2_proto(const uint8_t* in_request_bytes, size_t in_size,
                                       rac_proto_buffer_t* out_RASdkInitResult) {
    if (!out_RASdkInitResult) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

#if !defined(RAC_HAVE_PROTOBUF)
    rac_proto_buffer_set_error(out_RASdkInitResult, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                               "rac_sdk_init_phase2_proto requires RAC_HAVE_PROTOBUF");
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    const rac_result_t validate = rac_proto_bytes_validate(in_request_bytes, in_size);
    if (validate != RAC_SUCCESS) {
        SdkInitResult result;
        set_error_from_code(&result, validate, "Invalid SdkInitPhase2Request bytes");
        return serialize_result(result, out_RASdkInitResult);
    }

    SdkInitPhase2Request request;
    if (in_size > 0) {
        const void* data = rac_proto_bytes_data_or_empty(in_request_bytes, in_size);
        if (!request.ParseFromArray(data, static_cast<int>(in_size))) {
            SdkInitResult result;
            set_error_from_code(&result, RAC_ERROR_INVALID_ARGUMENT,
                                "Failed to parse SdkInitPhase2Request");
            return serialize_result(result, out_RASdkInitResult);
        }
    }

    if (!rac_state_is_initialized()) {
        SdkInitResult result;
        set_error_from_code(&result, RAC_ERROR_NOT_INITIALIZED,
                            "Phase 1 must complete before Phase 2");
        return serialize_result(result, out_RASdkInitResult);
    }

    SdkInitResult result;
    const bool http_applicable = http_setup_applicable_for_state();
    result.set_http_applicable(http_applicable);

    // Step 1: Authenticate through the registered platform HTTP transport.
    // Development mode does not require auth; staging/production require
    // api_key/base_url from Phase 1. Failures stay non-fatal so cached/local
    // models remain available while offline.
    if (http_applicable) {
        const rac::auth::Session session = rac::auth::start_session();
        const rac_result_t auth_rc = perform_authentication(&result, session);
        if (auth_rc != RAC_SUCCESS) {
            append_warning(&result, warning_from_code("auth setup deferred", auth_rc));
        }

        // Step 2: Register device + fetch assignments only on the JWT path.
        // Keyless development posts PUBLIC-org telemetry without register/for-sdk.
        const rac_environment_t env = rac_state_get_environment();
        const char* api_key = rac_state_get_api_key();
        if (rac_env_auth_expected(env, api_key)) {
            // The backend refuses a registration without a token, so it waits for one.
            if (rac::auth::access_token(session) != nullptr) {
                const char* build_token =
                    request.build_token().empty() ? nullptr : request.build_token().c_str();
                const rac_result_t dev_rc =
                    rac::device::register_if_needed(session, env, build_token);
                if (dev_rc != RAC_SUCCESS && dev_rc != RAC_ERROR_FEATURE_NOT_AVAILABLE &&
                    dev_rc != RAC_ERROR_NOT_INITIALIZED) {
                    // Surface as a warning rather than aborting — matches Swift's
                    // "Device registration failed (non-critical)" branch.
                    append_warning(&result,
                                   warning_from_code("device registration deferred", dev_rc));
                }
            }

            // Step 3: Fetch model assignments (cached). force_refresh_assignments
            // was deleted from SdkInitPhase2Request; commons no longer takes a
            // per-call force hint here. The token is as fresh as step 1 could make it.
            rac_model_info_t** assigned_models = nullptr;
            size_t assigned_count = 0;
            const rac_result_t fetch_rc =
                rac::infra::model_assignment::fetch(session, &assigned_models, &assigned_count);
            if (fetch_rc == RAC_SUCCESS && assigned_models != nullptr) {
                result.set_linked_models_count(static_cast<uint32_t>(assigned_count));
                rac_model_info_array_free(assigned_models, assigned_count);
            } else if (fetch_rc != RAC_ERROR_FEATURE_NOT_AVAILABLE && fetch_rc != RAC_SUCCESS) {
                append_warning(&result,
                               warning_from_code("model assignment fetch deferred", fetch_rc));
            }
        }
    }

    // Step 4: Flush telemetry via the sink registered by the SDK.
    // flush_telemetry was deleted from SdkInitPhase2Request: commons always
    // flushes now, unconditionally, rather than gating on a per-call flag.
    const rac_result_t flush_rc = rac::events::flush_telemetry_with_failed_batches();
    if (flush_rc != RAC_SUCCESS && flush_rc != RAC_ERROR_FEATURE_NOT_AVAILABLE) {
        append_warning(&result, warning_from_code("telemetry flush deferred", flush_rc));
    }

    // Step 5: Reconcile registry rows with downloaded/local files.
    // discover_downloaded_models and rescan_local_models were deleted from
    // SdkInitPhase2Request: commons always reconciles now, unconditionally.
    const rac_result_t refresh_rc = refresh_model_registry(&result, /*force_refresh=*/false,
                                                            /*rescan_local=*/true);
    if (refresh_rc != RAC_SUCCESS && refresh_rc != RAC_ERROR_FEATURE_NOT_AVAILABLE) {
        append_warning(&result, warning_from_code("model registry refresh deferred", refresh_rc));
    }
    const rac_result_t discover_rc = discover_downloaded_models(&result);
    if (discover_rc != RAC_SUCCESS && discover_rc != RAC_ERROR_FEATURE_NOT_AVAILABLE) {
        append_warning(&result,
                       warning_from_code("downloaded model discovery deferred", discover_rc));
    }

    // Phase 2 succeeds in offline mode too — Swift mirrors this policy.
    return serialize_result(result, out_RASdkInitResult);
#endif  // RAC_HAVE_PROTOBUF
}

rac_result_t rac_sdk_retry_http_proto(rac_proto_buffer_t* out_RASdkInitResult) {
    if (!out_RASdkInitResult) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

#if !defined(RAC_HAVE_PROTOBUF)
    rac_proto_buffer_set_error(out_RASdkInitResult, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                               "rac_sdk_retry_http_proto requires RAC_HAVE_PROTOBUF");
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#else
    SdkInitResult result;

    if (!rac_state_is_initialized()) {
        set_error_from_code(&result, RAC_ERROR_NOT_INITIALIZED,
                            "Phase 1 must complete before retry");
        return serialize_result(result, out_RASdkInitResult);
    }
    result.set_http_applicable(http_setup_applicable_for_state());
    const rac::auth::Session session = rac::auth::start_session();

    // Idempotent fast path: authenticated and token is still valid.
    if (rac_auth_is_authenticated() && !rac_auth_needs_refresh() &&
        session == rac::auth::current_session()) {
        result.set_has_completed_http_setup(true);
        result.set_warning("already authenticated");
        return serialize_result(result, out_RASdkInitResult);
    }

    // perform_authentication() handles the refreshed/stale/unauthenticated
    // cases itself, including the rejected-refresh → clear + full re-auth
    // fallback — so the retry path must not short-circuit into a bare refresh.
    const rac_result_t auth_rc = perform_authentication(&result, session);
    if (auth_rc != RAC_SUCCESS) {
        append_warning(&result, warning_from_code("auth retry deferred", auth_rc));
    } else if (!result.has_completed_http_setup() && result.warning().empty()) {
        append_warning(&result, "no usable external config");
    }
    return serialize_result(result, out_RASdkInitResult);
#endif  // RAC_HAVE_PROTOBUF
}

const char* rac_sdk_get_fresh_access_token(void) {
    return rac::auth::fresh_access_token(rac::auth::start_session());
}

}  // extern "C"

const char* rac::auth::fresh_access_token(const Session& session) {
    // Not in the browser: HTTP suspends the module there, and the callers do not
    // expect that. The Web SDK renews the token itself.
#if defined(RAC_HAVE_PROTOBUF) && !defined(__EMSCRIPTEN__)
    if (!has_nonempty_string(rac_state_get_api_key())) {
        return nullptr;  // a run without a key is anonymous
    }
    if (!t_authenticating && rac_auth_is_authenticated() && rac_auth_needs_refresh()) {
        SdkInitResult result;
        const rac_result_t rc = perform_authentication(&result, session);
        if (rc != RAC_SUCCESS) {
            RAC_LOG_WARNING("SDKInit", "Access token not renewed (rc=%d)", rc);
        }
    }
#endif
    // The caller's request belongs to the account it asked for, not to the next one.
    return access_token(session);
}

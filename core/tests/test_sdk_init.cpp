/**
 * @file test_sdk_init.cpp
 * @brief Parity coverage for the canonical two-phase SDK init ABI.
 *
 * Drives rac_sdk_init_phase1_proto + rac_sdk_init_phase2_proto +
 * rac_sdk_retry_http_proto with hand-built request bytes and verifies the
 * SdkInitResult envelope. Adapter callbacks are NOT mocked here — the test
 * runs in offline mode (no platform adapter, no auth manager storage, no
 * device registration callbacks), which exercises the offline-tolerant
 * branches that match Swift's setupHTTP fallback.
 */

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/network/rac_auth_manager.h"
#include "rac/infrastructure/network/rac_dev_config.h"
#include "rac/infrastructure/network/rac_environment.h"
#include "rac/lifecycle/rac_sdk_init.h"
#include "rac/rac_defaults_generated.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "errors.pb.h"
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

using ::runanywhere::v1::SdkInitPhase1Request;
using ::runanywhere::v1::SdkInitPhase2Request;
using ::runanywhere::v1::SdkInitResult;

bool serialize_phase1(SdkInitPhase1Request& request, std::vector<uint8_t>& out) {
    const size_t size = request.ByteSizeLong();
    out.assign(size, 0u);
    if (size == 0)
        return true;
    return request.SerializeToArray(out.data(), static_cast<int>(out.size()));
}

bool parse_result(const rac_proto_buffer_t& buffer, SdkInitResult* result) {
    if (buffer.status != RAC_SUCCESS || buffer.data == nullptr)
        return false;
    return result->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

void run_phase1_development() {
    std::fprintf(stdout, "-- phase1 development env (no api key required) --\n");
    SdkInitPhase1Request request;
    request.set_environment(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT);
    request.set_device_id("dev-device-uuid");

    std::vector<uint8_t> bytes;
    CHECK(serialize_phase1(request, bytes), "phase1 dev request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_init_phase1_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "phase1 dev returns RAC_SUCCESS");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "phase1 dev result parses");
    // SdkInitResult.phase / SDK_INIT_PHASE_ONE were deleted (SdkInitResult was
    // cut to error/linked_models_count/warning/has_completed_http_setup/
    // http_applicable) -- success is now just has_error() == false.
    CHECK(result.has_error() == false, "phase1 dev succeeds");
    CHECK(rac_state_is_initialized(), "rac_state_is_initialized() after phase1");
    CHECK(rac_state_get_environment() == RAC_ENV_DEVELOPMENT,
          "rac_state_get_environment() == DEVELOPMENT");

    rac_proto_buffer_free(&out);
}

// Development phase 1 with `requested` as the base URL; returns the URL every
// later request will use.
std::string development_base_url_for(const char* requested) {
    rac_state_shutdown();
    rac_auth_reset();

    SdkInitPhase1Request request;
    request.set_environment(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT);
    request.set_base_url(requested);
    request.set_device_id("dev-device-uuid");
    std::vector<uint8_t> bytes;
    CHECK(serialize_phase1(request, bytes), "phase1 dev base-url request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_sdk_init_phase1_proto(bytes.data(), bytes.size(), &out);
    SdkInitResult result;
    CHECK(parse_result(out, &result) && !result.has_error(), "phase1 dev base-url succeeds");
    rac_proto_buffer_free(&out);

    const std::string from_state = rac_state_get_base_url();
    const rac_sdk_config_t* config = rac_sdk_get_config();
    CHECK(config && from_state == config->base_url, "state and config agree on the base URL");
    return from_state;
}

void run_development_base_url() {
    std::fprintf(stdout, "-- development base URL: explicit wins, placeholder means unset --\n");
    const char* baked = rac_dev_config_get_staging_base_url();
    const std::string expected = rac_dev_config_is_usable_http_url(baked) ? baked : "";

    CHECK(development_base_url_for("") == expected, "no URL resolves to the baked URL");
    CHECK(development_base_url_for(RAC_DEFAULT_ENVIRONMENT_DEVELOPMENT_PLACEHOLDER_URL) == expected,
          "the placeholder host resolves to the baked URL");
    CHECK(development_base_url_for("http://localhost:8000") == "http://localhost:8000",
          "an explicit development URL is kept");

    // Leave the state the phase 2 case below expects: no key and no URL given.
    development_base_url_for("");
}

void run_phase2_without_external_config() {
    std::fprintf(stdout, "-- phase2 skips control-plane setup without external config --\n");
    CHECK(rac_state_is_initialized(), "phase2 no-config prereq: development state initialized");

    SdkInitPhase2Request request;
    std::vector<uint8_t> bytes;
    bytes.assign(request.ByteSizeLong(), 0u);

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_init_phase2_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "phase2 no-config returns RAC_SUCCESS");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "phase2 no-config result parses");
    CHECK(result.has_error() == false, "phase2 no-config succeeds");
    const char* base_url = rac_state_get_base_url();
    const bool has_url = base_url && base_url[0] != '\0';
    CHECK(result.http_applicable() == has_url,
          "phase2 no-config is http_applicable only when a URL was baked in");
    // device_registered was deleted from SdkInitResult (idl/sdk_init.proto cut
    // it to 5 fields); device registration success has no dedicated flag now,
    // only a warning on failure, checked below.
    CHECK(result.warning().find("auth setup deferred") == std::string::npos,
          "phase2 no-config does not report deferred auth");
    CHECK(result.warning().find("device registration deferred") == std::string::npos,
          "phase2 no-config does not report deferred device registration");

    rac_proto_buffer_free(&out);
}

void run_phase1_production_validation_failure() {
    std::fprintf(stdout, "-- phase1 production env requires api key --\n");
    rac_state_shutdown();
    rac_auth_reset();

    SdkInitPhase1Request request;
    request.set_environment(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION);
    // Intentionally omit api_key/base_url so validation rejects the input.

    std::vector<uint8_t> bytes;
    CHECK(serialize_phase1(request, bytes), "phase1 prod-missing-key serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_init_phase1_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "phase1 still returns RAC_SUCCESS for typed failure");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "phase1 prod-missing-key result parses");
    CHECK(!result.has_error() == false, "phase1 prod-missing-key reports success=false");
    CHECK(result.has_error(), "phase1 prod-missing-key carries SDKError");
    CHECK(result.error().c_abi_code() == RAC_ERROR_INVALID_ARGUMENT,
          "phase1 prod-missing-key carries RAC_ERROR_INVALID_ARGUMENT");

    rac_proto_buffer_free(&out);
}

void run_phase1_production_success() {
    std::fprintf(stdout, "-- phase1 production env with valid creds --\n");
    rac_state_shutdown();
    rac_auth_reset();

    SdkInitPhase1Request request;
    request.set_environment(::runanywhere::v1::SDK_ENVIRONMENT_PRODUCTION);
    request.set_api_key("prod_api_key_xxxxxxxxxxxxxxxx");
    request.set_base_url("https://api.runanywhere.ai");
    request.set_device_id("prod-device-uuid");

    std::vector<uint8_t> bytes;
    CHECK(serialize_phase1(request, bytes), "phase1 prod-valid serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_init_phase1_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "phase1 prod-valid returns RAC_SUCCESS");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "phase1 prod-valid result parses");
    CHECK(result.has_error() == false, "phase1 prod-valid succeeds");
    CHECK(rac_state_get_environment() == RAC_ENV_PRODUCTION,
          "rac_state_get_environment() == PRODUCTION");

    rac_proto_buffer_free(&out);
}

void run_phase2_offline_mode() {
    std::fprintf(stdout, "-- phase2 succeeds in offline mode --\n");
    // Phase 1 must have run; assume the previous test left state initialized.
    CHECK(rac_state_is_initialized(), "phase2 prereq: state already initialized");

    SdkInitPhase2Request request;
    std::vector<uint8_t> bytes;
    bytes.assign(request.ByteSizeLong(), 0u);
    if (!bytes.empty()) {
        CHECK(request.SerializeToArray(bytes.data(), static_cast<int>(bytes.size())),
              "phase2 request serializes");
    }

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_init_phase2_proto(bytes.data(), bytes.size(), &out);
    CHECK(rc == RAC_SUCCESS, "phase2 offline returns RAC_SUCCESS");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "phase2 result parses");
    CHECK(result.has_error() == false, "phase2 offline succeeds (offline tolerance)");
    // http_configured/SDK_INIT_PHASE_TWO were deleted; has_completed_http_setup
    // is the surviving cross-phase latched bit. No auth callbacks registered →
    // it stays false in offline mode.
    CHECK(!result.has_completed_http_setup(),
          "phase2 reports has_completed_http_setup=false offline");

    rac_proto_buffer_free(&out);
}

void run_phase2_without_phase1() {
    std::fprintf(stdout, "-- phase2 fails when phase1 has not run --\n");
    rac_state_shutdown();
    rac_auth_reset();
    CHECK(!rac_state_is_initialized(), "state cleared between tests");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_init_phase2_proto(nullptr, 0, &out);
    CHECK(rc == RAC_SUCCESS, "phase2 still returns RAC_SUCCESS for typed failure");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "phase2 missing-phase1 result parses");
    CHECK(!result.has_error() == false, "phase2 missing-phase1 reports success=false");
    CHECK(result.error().c_abi_code() == RAC_ERROR_NOT_INITIALIZED,
          "phase2 missing-phase1 reports RAC_ERROR_NOT_INITIALIZED");

    rac_proto_buffer_free(&out);
}

void run_retry_http_no_external_config() {
    std::fprintf(stdout, "-- retryHTTP no-op when no usable external config --\n");
    // Re-init in development env so retry is a no-op.
    SdkInitPhase1Request request;
    request.set_environment(::runanywhere::v1::SDK_ENVIRONMENT_DEVELOPMENT);
    request.set_device_id("dev-device");
    std::vector<uint8_t> phase1_bytes;
    serialize_phase1(request, phase1_bytes);

    rac_proto_buffer_t phase1_out;
    rac_proto_buffer_init(&phase1_out);
    rac_sdk_init_phase1_proto(phase1_bytes.data(), phase1_bytes.size(), &phase1_out);
    rac_proto_buffer_free(&phase1_out);

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc = rac_sdk_retry_http_proto(&out);
    CHECK(rc == RAC_SUCCESS, "retryHTTP returns RAC_SUCCESS");

    SdkInitResult result;
    CHECK(parse_result(out, &result), "retryHTTP result parses");
    // phase / SDK_INIT_PHASE_RETRY_HTTP / http_configured were deleted; the
    // surviving cross-phase bit is has_completed_http_setup. Unlike the old
    // http_configured (conditional on transport registration), commons has
    // always set has_completed_http_setup unconditionally true on this
    // keyless-development no-op branch (see perform_authentication's
    // !rac_env_auth_expected early return) -- that did not change with the
    // proto edit, so this is not a "false" case.
    CHECK(result.has_error() == false, "retryHTTP no-op reports success=true");
    CHECK(result.has_completed_http_setup(),
          "retryHTTP without external config still reports has_completed_http_setup=true");
    CHECK(result.warning().empty(), "retryHTTP no-op branch sets no warning");

    rac_proto_buffer_free(&out);
}

void run_invalid_arguments() {
    std::fprintf(stdout, "-- invalid argument handling --\n");
    const rac_result_t rc1 = rac_sdk_init_phase1_proto(nullptr, 0, nullptr);
    CHECK(rc1 == RAC_ERROR_INVALID_ARGUMENT, "phase1 NULL out_buffer rejected");
    const rac_result_t rc2 = rac_sdk_init_phase2_proto(nullptr, 0, nullptr);
    CHECK(rc2 == RAC_ERROR_INVALID_ARGUMENT, "phase2 NULL out_buffer rejected");
    const rac_result_t rc3 = rac_sdk_retry_http_proto(nullptr);
    CHECK(rc3 == RAC_ERROR_INVALID_ARGUMENT, "retryHTTP NULL out_buffer rejected");
}

void run_sdk_config_reset() {
    std::fprintf(stdout, "-- sdk config reset wipes copied credentials --\n");
    CHECK(rac_sdk_is_initialized(), "sdk config initialized before reset");
    CHECK(rac_sdk_get_config() != nullptr, "sdk config snapshot available before reset");

    rac_sdk_reset();

    CHECK(!rac_sdk_is_initialized(), "sdk config reports uninitialized after reset");
    CHECK(rac_sdk_get_config() == nullptr, "sdk config snapshot unavailable after reset");
    CHECK(rac_sdk_get_environment() == RAC_ENV_DEVELOPMENT,
          "sdk environment returns non-sensitive default after reset");
}

#endif  // RAC_HAVE_PROTOBUF

}  // namespace

int main() {
    std::fprintf(stdout, "test_sdk_init\n");

#if !defined(RAC_HAVE_PROTOBUF)
    std::fprintf(stdout, "  skip: rac_sdk_init_*_proto requires protobuf runtime\n");
    return 0;
#else
    run_invalid_arguments();
    run_phase1_development();
    run_development_base_url();
    run_phase2_without_external_config();
    run_phase1_production_validation_failure();
    run_phase1_production_success();
    run_phase2_offline_mode();
    run_phase2_without_phase1();
    run_retry_http_no_external_config();
    run_sdk_config_reset();

    rac_state_shutdown();
    rac_auth_reset();

    std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
    return fail_count == 0 ? 0 : 1;
#endif
}

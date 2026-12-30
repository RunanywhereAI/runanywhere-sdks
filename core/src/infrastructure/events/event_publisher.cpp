/**
 * @file event_publisher.cpp
 * @brief RunAnywhere Commons - Event Publisher Implementation
 *
 * C++ port of Swift's EventPublisher.swift
 * Provides category-based event subscription matching Swift's pattern.
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "infrastructure/events/sdk_event_publish.h"
#include "infrastructure/telemetry/telemetry_manager_internal.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_types.h"
#include "rac/foundation/rac_proto_adapters.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "hardware_profile.pb.h"
#include "sdk_events.pb.h"
#endif

// =============================================================================
// INTERNAL STORAGE
// =============================================================================

namespace {

struct SDKEventSubscription {
    uint64_t id;
    rac_sdk_event_callback_fn callback;
    void* user_data;
    std::shared_ptr<std::atomic<bool>> alive;
};

std::atomic<uint64_t> g_next_sdk_event_subscription_id{1};

std::mutex g_sdk_event_mutex;
std::vector<SDKEventSubscription> g_sdk_event_subscriptions;

// In-flight guard for the synchronous SDK-event callback
// dispatch. rac_sdk_event_publish_proto snapshots the subscription list
// under g_sdk_event_mutex, releases the lock, then invokes each
// sub.callback. An SDK's unsubscribe sets sub.alive=false AND immediately
// releases the host box (Swift Unmanaged.release, Kotlin DeleteGlobalRef),
// so the alive-check-then-call window is a use-after-free. The guard is
// held across the whole dispatch loop so rac_sdk_event_quiesce() can
// spin-wait until every in-flight callback has returned before the host
// frees user_data. Mirrors rac_vad_proto_quiesce.
std::atomic<int> g_sdk_event_in_flight{0};
thread_local int g_sdk_event_dispatch_depth = 0;

struct SDKEventInFlightGuard {
    SDKEventInFlightGuard() {
        ++g_sdk_event_dispatch_depth;
        g_sdk_event_in_flight.fetch_add(1, std::memory_order_acq_rel);
    }
    ~SDKEventInFlightGuard() {
        g_sdk_event_in_flight.fetch_sub(1, std::memory_order_acq_rel);
        --g_sdk_event_dispatch_depth;
    }
    SDKEventInFlightGuard(const SDKEventInFlightGuard&) = delete;
    SDKEventInFlightGuard& operator=(const SDKEventInFlightGuard&) = delete;
};

// Each publish allocates an owned byte
// buffer wrapped in a shared_ptr. The same shared_ptr is enqueued for
// `rac_sdk_event_poll` consumers AND captured into the snapshot used to
// deliver synchronous callbacks. The buffer stays alive until both the
// queue entry is drained (or evicted) and the last callback consumer
// drops its reference, eliminating the prior race where a concurrent
// publish overwrote a stack-shared 64-slot ring before subscribers had
// read the pointer.
using SDKEventBytes = std::shared_ptr<std::vector<uint8_t>>;
std::deque<SDKEventBytes> g_sdk_event_queue;

// Cap the poll-side queue. When no consumer
// polls, prior behavior grew g_sdk_event_queue without bound. We
// retain the most recent kSdkEventQueueMaxSize entries (drop-oldest);
// the cap is comfortably above the 256-event burst that
// `sdk_event_stream_tests` exercises so existing FIFO-drain semantics
// hold for any well-behaved consumer.
constexpr size_t kSdkEventQueueMaxSize = 1024;
std::atomic<uint64_t> g_sdk_event_queue_dropped{0};

uint64_t current_time_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

// Generate a simple UUID-like ID
std::string generate_event_id() {
    static std::atomic<uint64_t> counter{0};
    auto now = current_time_ms();
    auto count = counter.fetch_add(1);
    char buffer[64];
    snprintf(buffer, sizeof(buffer), "%llu-%llu", static_cast<unsigned long long>(now),
             static_cast<unsigned long long>(count));
    return buffer;
}

std::string lowercase(const char* value) {
    std::string out = value ? value : "";
    std::ranges::transform(out, out.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

#if defined(RAC_HAVE_PROTOBUF)

runanywhere::v1::SDKComponent component_from_string(const char* component) {
    const std::string c = lowercase(component);
    if (c == "stt" || c == "asr")
        return runanywhere::v1::SDK_COMPONENT_STT;
    if (c == "tts")
        return runanywhere::v1::SDK_COMPONENT_TTS;
    if (c == "vad")
        return runanywhere::v1::SDK_COMPONENT_VAD;
    if (c == "llm")
        return runanywhere::v1::SDK_COMPONENT_LLM;
    if (c == "vlm")
        return runanywhere::v1::SDK_COMPONENT_VLM;
    if (c == "diffusion")
        return runanywhere::v1::SDK_COMPONENT_DIFFUSION;
    if (c == "rag" || c == "rerank")
        return runanywhere::v1::SDK_COMPONENT_RAG;
    if (c == "embeddings" || c == "embedding")
        return runanywhere::v1::SDK_COMPONENT_EMBEDDINGS;
    if (c == "voice_agent" || c == "voice-agent")
        return runanywhere::v1::SDK_COMPONENT_VOICE_AGENT;
    if (c == "wakeword" || c == "wake_word")
        return runanywhere::v1::SDK_COMPONENT_WAKEWORD;
    return runanywhere::v1::SDK_COMPONENT_UNSPECIFIED;
}

void populate_envelope(
    runanywhere::v1::SDKEvent* event, runanywhere::v1::EventCategory category,
    runanywhere::v1::ErrorSeverity severity,
    runanywhere::v1::SDKComponent component = runanywhere::v1::SDK_COMPONENT_UNSPECIFIED) {
    event->set_timestamp_ms(static_cast<int64_t>(current_time_ms()));
    event->set_id(generate_event_id());
    event->set_category(category);
    event->set_severity(severity);
    event->set_component(component);
    event->set_destination(runanywhere::v1::EVENT_DESTINATION_ALL);
    event->set_source("cpp");
}

void populate_error(runanywhere::v1::SDKError* error, rac_result_t code, const char* message,
                    runanywhere::v1::SDKComponent component,
                    runanywhere::v1::ErrorSeverity severity = runanywhere::v1::ERROR_SEVERITY_ERROR,
                    bool retryable = false) {
    const int32_t c_code = static_cast<int32_t>(code);
    // Widen to int64_t before negating: negating INT32_MIN as int32_t is
    // undefined. Match populate_sdk_error (core/src/core/rac_error_proto.cpp):
    // a magnitude with no positive int32 counterpart (only INT32_MIN) reports
    // ERROR_CODE_UNKNOWN while c_abi_code below keeps the raw code.
    const int64_t abs_code = c_code < 0 ? -static_cast<int64_t>(c_code) : c_code;
    // proto enum range is validated by the protobuf reflection layer; abs_code is
    // normalized from rac_result_t and may legitimately exceed declared enum values
    // for forward compat.
    if (abs_code > std::numeric_limits<int32_t>::max()) {
        error->set_code(runanywhere::v1::ERROR_CODE_UNKNOWN);
    } else {
        // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
        error->set_code(static_cast<runanywhere::v1::ErrorCode>(abs_code));
    }
    error->set_category(rac::foundation::rac_result_to_proto_category(code));
    error->set_message(message != nullptr && message[0] != '\0' ? message
                                                                : rac_error_message(code));
    error->set_c_abi_code(c_code);
    error->set_timestamp_ms(static_cast<int64_t>(current_time_ms()));
    error->set_severity(severity);
    error->set_component(runanywhere::v1::SDKComponent_Name(component));
    error->set_retryable(retryable);
}

runanywhere::v1::SDKEvent initialization_started_event() {
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_INITIALIZATION,
                      runanywhere::v1::ERROR_SEVERITY_INFO);
    event.mutable_initialization()->set_stage(runanywhere::v1::INITIALIZATION_STAGE_STARTED);
    return event;
}

runanywhere::v1::SDKEvent initialization_failed_event(rac_result_t error_code,
                                                      const char* message) {
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_INITIALIZATION,
                      runanywhere::v1::ERROR_SEVERITY_ERROR);
    auto* init = event.mutable_initialization();
    init->set_stage(runanywhere::v1::INITIALIZATION_STAGE_FAILED);
    if (message)
        init->set_error(message);
    populate_error(event.mutable_error(), error_code, message,
                   runanywhere::v1::SDK_COMPONENT_UNSPECIFIED);
    return event;
}

#endif

}  // namespace

// =============================================================================
// CANONICAL SDK EVENT PROTO-BYTE STREAM API
// =============================================================================

extern "C" {

uint64_t rac_sdk_event_subscribe(rac_sdk_event_callback_fn callback, void* user_data) {
    if (callback == nullptr) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(g_sdk_event_mutex);

    SDKEventSubscription sub;
    sub.id = g_next_sdk_event_subscription_id.fetch_add(1);
    sub.callback = callback;
    sub.user_data = user_data;
    sub.alive = std::make_shared<std::atomic<bool>>(true);
    g_sdk_event_subscriptions.push_back(sub);
    return sub.id;
}

void rac_sdk_event_unsubscribe(uint64_t subscription_id) {
    if (subscription_id == 0) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_sdk_event_mutex);
    auto removed = std::ranges::remove_if(g_sdk_event_subscriptions,
                                          [subscription_id](SDKEventSubscription& sub) {
                                              if (sub.id == subscription_id) {
                                                  sub.alive->store(false);
                                                  return true;
                                              }
                                              return false;
                                          });
    g_sdk_event_subscriptions.erase(removed.begin(), g_sdk_event_subscriptions.end());
}

rac_result_t rac_sdk_event_publish_proto(const uint8_t* proto_bytes, size_t proto_size) {
    if (!proto_bytes && proto_size != 0) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    // Per-publish ownership. The serialized bytes
    // live in a heap buffer owned by a shared_ptr, copied into the poll
    // queue AND captured by the synchronous-callback snapshot. The buffer
    // outlives every subscriber callback regardless of how many subsequent
    // publishes interleave on other threads — fixing the prior race where
    // a fixed 64-slot ring was rotated by the next publisher before slow
    // async bindings (Flutter `NativeCallable.listener`, RN NitroModules)
    // dereferenced their pointer.
    //
    // The queue itself is capped at
    // kSdkEventQueueMaxSize entries with drop-oldest eviction so an
    // SDK that publishes without a corresponding poll consumer cannot
    // pin unbounded memory.
    auto buffer = std::make_shared<std::vector<uint8_t>>();
    if (proto_size > 0 && proto_bytes != nullptr) {
        buffer->assign(proto_bytes, proto_bytes + proto_size);
    }

    std::vector<SDKEventSubscription> subscriptions;
    {
        std::lock_guard<std::mutex> lock(g_sdk_event_mutex);
        g_sdk_event_queue.push_back(buffer);
        while (g_sdk_event_queue.size() > kSdkEventQueueMaxSize) {
            g_sdk_event_queue.pop_front();
            g_sdk_event_queue_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        subscriptions = g_sdk_event_subscriptions;
    }

    // Callbacks fire synchronously on the publishing thread (the snapshot is
    // taken under lock, then dispatched outside it so a callback may re-enter
    // subscribe/unsubscribe/publish). This is the cross-SDK threading contract
    // documented on rac_sdk_event_publish_proto: subscribers MUST NOT block.
    const uint8_t* callback_data = buffer->empty() ? nullptr : buffer->data();
    const size_t callback_size = buffer->size();
    // Hold the in-flight guard across the whole dispatch loop so
    // rac_sdk_event_quiesce() can spin-wait on the counter before a concurrent
    // rac_sdk_event_unsubscribe lets its caller free the box backing user_data.
    SDKEventInFlightGuard in_flight_guard;
    for (const auto& sub : subscriptions) {
        if (sub.alive->load()) {
            sub.callback(callback_data, callback_size, sub.user_data);
        }
    }

    return RAC_SUCCESS;
}

void rac_sdk_event_quiesce(void) {
    const int current_thread_depth = g_sdk_event_dispatch_depth;
    while (g_sdk_event_in_flight.load(std::memory_order_acquire) > current_thread_depth) {
        std::this_thread::yield();
    }
}

rac_result_t rac_sdk_event_poll(rac_proto_buffer_t* out_event) {
    if (!out_event) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }

    SDKEventBytes front;
    {
        std::lock_guard<std::mutex> lock(g_sdk_event_mutex);
        if (g_sdk_event_queue.empty()) {
            return RAC_ERROR_NOT_FOUND;
        }
        front = g_sdk_event_queue.front();
        g_sdk_event_queue.pop_front();
    }

    const auto* bytes_ptr = (front && !front->empty()) ? front->data() : nullptr;
    const size_t bytes_len = front ? front->size() : 0;
    return rac_proto_buffer_copy(bytes_ptr, bytes_len, out_event);
}

rac_result_t rac_sdk_event_publish_failure(rac_result_t error_code, const char* message,
                                           const char* component, const char* operation,
                                           rac_bool_t recoverable) {
#if defined(RAC_HAVE_PROTOBUF)
    const auto sdk_component = component_from_string(component);
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_FAILURE,
                      runanywhere::v1::ERROR_SEVERITY_ERROR, sdk_component);
    if (operation != nullptr && operation[0] != '\0') {
        event.set_operation_id(operation);
    }
    const bool is_recoverable = recoverable == RAC_TRUE;
    populate_error(event.mutable_error(), error_code, message, sdk_component,
                   runanywhere::v1::ERROR_SEVERITY_ERROR, is_recoverable);

    // FailureEvent was deleted: a failure is any event with SDKEvent.error
    // set. component/operation/error/retryable already live on the envelope
    // (component above, operation_id above, error above, error.retryable);
    // there is no separate payload to populate.
    return rac::events::publish_prebuilt(event);
#else
    (void)error_code;
    (void)message;
    (void)component;
    (void)operation;
    (void)recoverable;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

void rac_sdk_event_clear_queue(void) {
    std::lock_guard<std::mutex> lock(g_sdk_event_mutex);
    g_sdk_event_queue.clear();
}

}  // extern "C"

namespace rac::events {

rac_result_t publish_initialization_started() {
#if defined(RAC_HAVE_PROTOBUF)
    return publish_initialization_started(rac::telemetry::current_run());
#else
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_initialization_completed(int64_t duration_ms) {
#if defined(RAC_HAVE_PROTOBUF)
    return publish_initialization_completed(rac::telemetry::current_run(), duration_ms);
#else
    (void)duration_ms;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_initialization_failed(rac_result_t error_code, const char* message) {
#if defined(RAC_HAVE_PROTOBUF)
    return rac::events::publish_prebuilt(initialization_failed_event(error_code, message));
#else
    (void)error_code;
    (void)message;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

#if defined(RAC_HAVE_PROTOBUF)
rac_result_t publish_initialization_started(uint32_t run) {
    return rac::events::publish_prebuilt(initialization_started_event(), run);
}

rac_result_t publish_initialization_completed(uint32_t run, int64_t duration_ms) {
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_INITIALIZATION,
                      runanywhere::v1::ERROR_SEVERITY_INFO);
    event.mutable_initialization()->set_stage(runanywhere::v1::INITIALIZATION_STAGE_COMPLETED);
    if (duration_ms >= 0) {
        (*event.mutable_properties())["duration_ms"] = std::to_string(duration_ms);
    }
    return rac::events::publish_prebuilt(event, run);
}

rac_result_t publish_initialization_failed(uint32_t run, rac_result_t error_code,
                                           const char* message) {
    return rac::events::publish_prebuilt(initialization_failed_event(error_code, message), run);
}

rac_result_t publish_initialization_refused(rac_result_t error_code, const char* message) {
    runanywhere::v1::SDKEvent started = initialization_started_event();
    started.set_destination(runanywhere::v1::EVENT_DESTINATION_PUBLIC);
    (void)rac::events::publish_prebuilt(started);
    runanywhere::v1::SDKEvent failed = initialization_failed_event(error_code, message);
    failed.set_destination(runanywhere::v1::EVENT_DESTINATION_PUBLIC);
    return rac::events::publish_prebuilt(failed);
}
#endif

rac_result_t publish_shutdown() {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_SHUTDOWN,
                      runanywhere::v1::ERROR_SEVERITY_INFO);
    event.mutable_initialization()->set_stage(runanywhere::v1::INITIALIZATION_STAGE_SHUTDOWN);
    return rac::events::publish_prebuilt(event);
#else
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_device_registered(const char* device_id) {
    return publish_device_registered(rac::telemetry::current_run(), device_id);
}

rac_result_t publish_device_registered(uint32_t run, const char* device_id) {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_DEVICE,
                      runanywhere::v1::ERROR_SEVERITY_UNSPECIFIED);
    auto* device = event.mutable_device();
    device->set_kind(runanywhere::v1::DEVICE_EVENT_KIND_DEVICE_REGISTERED);
    if (device_id)
        device->set_device_id(device_id);
    return rac::events::publish_prebuilt(event, run);
#else
    (void)run;
    (void)device_id;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_device_registration_failed(rac_result_t error_code, const char* message) {
    return publish_device_registration_failed(rac::telemetry::current_run(), error_code, message);
}

rac_result_t publish_device_registration_failed(uint32_t run, rac_result_t error_code,
                                                const char* message) {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_DEVICE,
                      runanywhere::v1::ERROR_SEVERITY_ERROR);
    auto* device = event.mutable_device();
    device->set_kind(runanywhere::v1::DEVICE_EVENT_KIND_DEVICE_REGISTRATION_FAILED);
    if (message)
        device->set_error(message);
    populate_error(event.mutable_error(), error_code, message,
                   runanywhere::v1::SDK_COMPONENT_UNSPECIFIED);
    return rac::events::publish_prebuilt(event, run);
#else
    (void)run;
    (void)error_code;
    (void)message;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_device_registration_state_changed(bool registered) {
    return publish_device_registration_state_changed(rac::telemetry::current_run(), registered);
}

rac_result_t publish_device_registration_state_changed(uint32_t run, bool registered) {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_DEVICE,
                      runanywhere::v1::ERROR_SEVERITY_INFO);
    auto* device = event.mutable_device();
    device->set_kind(registered ? runanywhere::v1::DEVICE_EVENT_KIND_DEVICE_REGISTERED
                                : runanywhere::v1::DEVICE_EVENT_KIND_DEVICE_STATE_CHANGED);
    device->set_property("registered");
    device->set_new_value(registered ? "true" : "false");
    return rac::events::publish_prebuilt(event, run);
#else
    (void)run;
    (void)registered;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_auth_succeeded(const char* subject_id, const char* provider, const char* scope,
                                    const char* operation, const char* device_id) {
    return publish_auth_succeeded(rac::telemetry::current_run(), subject_id, provider, scope,
                                  operation, device_id);
}

rac_result_t publish_auth_succeeded(uint32_t run, const char* subject_id, const char* provider,
                                    const char* scope, const char* operation,
                                    const char* device_id) {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_AUTH,
                      runanywhere::v1::ERROR_SEVERITY_INFO);
    if (operation != nullptr && operation[0] != '\0') {
        event.set_operation_id(operation);
    }
    auto* auth = event.mutable_auth();
    auth->set_kind(runanywhere::v1::AUTH_EVENT_KIND_SUCCEEDED);
    if (provider)
        auth->set_provider(provider);
    if (subject_id)
        auth->set_subject_id(subject_id);
    if (scope)
        auth->set_scope(scope);
    if (device_id != nullptr && device_id[0] != '\0') {
        (*event.mutable_properties())["device_id"] = device_id;
    }
    return rac::events::publish_prebuilt(event, run);
#else
    (void)run;
    (void)subject_id;
    (void)provider;
    (void)scope;
    (void)operation;
    (void)device_id;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_auth_token_refreshed(const char* subject_id, const char* provider,
                                          const char* scope, const char* operation,
                                          const char* device_id) {
    return publish_auth_token_refreshed(rac::telemetry::current_run(), subject_id, provider, scope,
                                        operation, device_id);
}

rac_result_t publish_auth_token_refreshed(uint32_t run, const char* subject_id,
                                          const char* provider, const char* scope,
                                          const char* operation, const char* device_id) {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_AUTH,
                      runanywhere::v1::ERROR_SEVERITY_INFO);
    if (operation != nullptr && operation[0] != '\0') {
        event.set_operation_id(operation);
    }
    auto* auth = event.mutable_auth();
    auth->set_kind(runanywhere::v1::AUTH_EVENT_KIND_TOKEN_REFRESHED);
    if (provider)
        auth->set_provider(provider);
    if (subject_id)
        auth->set_subject_id(subject_id);
    if (scope)
        auth->set_scope(scope);
    if (device_id != nullptr && device_id[0] != '\0') {
        (*event.mutable_properties())["device_id"] = device_id;
    }
    return rac::events::publish_prebuilt(event, run);
#else
    (void)run;
    (void)subject_id;
    (void)provider;
    (void)scope;
    (void)operation;
    (void)device_id;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

rac_result_t publish_auth_failed(rac_result_t error_code, const char* message, const char* provider,
                                 const char* scope, const char* operation) {
    return publish_auth_failed(rac::telemetry::current_run(), error_code, message, provider, scope,
                               operation);
}

rac_result_t publish_auth_failed(uint32_t run, rac_result_t error_code, const char* message,
                                 const char* provider, const char* scope, const char* operation) {
#if defined(RAC_HAVE_PROTOBUF)
    runanywhere::v1::SDKEvent event;
    populate_envelope(&event, runanywhere::v1::EVENT_CATEGORY_AUTH,
                      runanywhere::v1::ERROR_SEVERITY_ERROR);
    if (operation != nullptr && operation[0] != '\0') {
        event.set_operation_id(operation);
    }
    auto* auth = event.mutable_auth();
    auth->set_kind(runanywhere::v1::AUTH_EVENT_KIND_FAILED);
    if (provider)
        auth->set_provider(provider);
    if (scope)
        auth->set_scope(scope);
    if (message)
        auth->set_error(message);
    populate_error(event.mutable_error(), error_code, message,
                   runanywhere::v1::SDK_COMPONENT_UNSPECIFIED);
    return rac::events::publish_prebuilt(event, run);
#else
    (void)run;
    (void)error_code;
    (void)message;
    (void)provider;
    (void)scope;
    (void)operation;
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
#endif
}

}  // namespace rac::events

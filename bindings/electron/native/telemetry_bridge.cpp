#include "telemetry_bridge.h"

#ifdef RAC_ELECTRON_HAVE_DESKTOP

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "rac/core/rac_sdk_state.h"
#include "rac/desktop/rac_desktop.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/http/rac_http_client.h"
#include "rac/infrastructure/http/rac_http_transport.h"
#include "rac/infrastructure/network/rac_auth_manager.h"
#include "rac/infrastructure/network/rac_client_info.h"
#include "rac/infrastructure/network/rac_endpoints.h"
#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"
#include "rac/lifecycle/rac_sdk_init.h"

namespace rac_electron {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// Commons checks its own five-second timeout only when the next event arrives,
// so a queue that goes quiet needs a clock.
constexpr std::chrono::seconds kFlushInterval{30};
// For one request, and for everything that is left at shutdown.
constexpr milliseconds kSendTimeout{5'000};

// A batch as rac_telemetry_manager_poll_http_request() frames it:
// [u8 requires_auth][u32 LE endpoint length][endpoint][json].
struct Batch {
    uint32_t id = 0;
    bool requires_auth = false;
    std::string endpoint;
    std::string json;
};

// The backend and key that the SDK runs with.
struct Account {
    std::string base_url;
    std::string api_key;

    bool operator==(const Account&) const = default;
};

std::string text(const char* value) {
    return value ? value : "";
}

class TelemetrySender {
   public:
    void start(rac_environment_t env, const char* device_id, const char* platform,
               const char* sdk_version) {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (manager_)
            return;
        manager_ = rac_telemetry_manager_create(env, device_id, platform, sdk_version);
        if (!manager_)
            return;
        rac_telemetry_manager_set_device_info(manager_, rac_desktop_device_model(),
                                              rac_desktop_os_version());
        rac_telemetry_manager_set_http_wakeup(
            manager_, [](void* self) { static_cast<TelemetrySender*>(self)->request_send(); },
            this);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = false;
            running_ = true;
            held_ = {};
            held_token_.clear();
        }
        thread_ = std::thread([this] { run(); });
        rac_events_set_telemetry_sink(manager_);
    }

    void flush() {
        rac_events_flush_telemetry_sink();
        const uint64_t round = request_send();
        std::unique_lock<std::mutex> lock(mutex_);
        sent_changed_.wait(lock, [&] { return sent_ >= round || !running_; });
    }

    void hold_account() {
        Account account = current_account();
        std::string token = text(rac_auth_get_access_token());
        std::lock_guard<std::mutex> lock(mutex_);
        held_ = std::move(account);
        held_token_ = std::move(token);
    }

    void stop() {
        std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (!manager_)
            return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            deadline_ = Clock::now() + kSendTimeout;
        }
        work_.notify_one();
        thread_.join();
        rac_events_set_telemetry_sink(nullptr);
        rac_telemetry_manager_destroy(manager_);
        manager_ = nullptr;
    }

   private:
    uint64_t request_send() {
        std::lock_guard<std::mutex> lock(mutex_);
        work_.notify_one();
        return ++wanted_;
    }

    void run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stopping_ || sent_ < wanted_) {
            const bool has_work = work_.wait_for(
                lock, kFlushInterval, [this] { return stopping_ || sent_ < wanted_; });
            const uint64_t round = wanted_;
            lock.unlock();
            if (has_work) {
                send_queue();
            } else {
                rac_events_flush_telemetry_sink();  // asks for a send when it has events
            }
            lock.lock();
            sent_ = round;
            sent_changed_.notify_all();
        }
        running_ = false;
        sent_changed_.notify_all();
    }

    // After a shutdown the last account.
    Account current_account() {
        std::string api_key = text(rac_state_get_api_key());
        // Second: a shutdown clears both at once, so a URL that is left has its key.
        std::string base_url = text(rac_state_get_base_url());
        if (!base_url.empty())
            return {std::move(base_url), std::move(api_key)};
        std::lock_guard<std::mutex> lock(mutex_);
        return held_;
    }

    void send_queue() {
        Batch batch;
        // Read before the batch: when the account changes in between, the batch is
        // from the new one, fails here and is sent again.
        for (Account from = current_account(); next_batch(batch); from = current_account()) {
            const char* error = send(batch, from);
            rac_telemetry_manager_http_complete_batch(manager_, batch.id,
                                                      error ? RAC_FALSE : RAC_TRUE, error);
        }
    }

    bool next_batch(Batch& batch) {
        rac_proto_buffer_t framed;
        rac_proto_buffer_init(&framed);
        const rac_result_t rc = rac_telemetry_manager_poll_http_request(manager_, &framed);
        if (rc == RAC_SUCCESS) {
            const uint8_t* bytes = framed.data;
            const size_t endpoint_size = bytes[1] | (bytes[2] << 8) | (bytes[3] << 16) |
                                         (static_cast<size_t>(bytes[4]) << 24);
            const char* endpoint = reinterpret_cast<const char*>(bytes + 5);
            batch.id = rac_telemetry_current_batch_id();
            batch.requires_auth = bytes[0] != 0;
            batch.endpoint.assign(endpoint, endpoint_size);
            batch.json.assign(endpoint + endpoint_size, framed.size - 5 - endpoint_size);
        }
        rac_proto_buffer_free(&framed);
        return rc == RAC_SUCCESS;
    }

    // Posts one batch. Returns why it was not accepted, or nullptr.
    const char* send(const Batch& batch, const Account& from) {
        std::string token = batch.requires_auth ? text(rac_sdk_get_fresh_access_token()) : "";
        const milliseconds timeout = time_left();  // after a renewal, which can take a while
        if (timeout <= milliseconds::zero())
            return "the SDK shut down first";
        // After the token was read, so that the token is from the same account too.
        if (current_account() != from)
            return "the account changed";
        if (batch.requires_auth && token.empty()) {
            std::lock_guard<std::mutex> lock(mutex_);
            token = held_token_;
        }
        if (batch.requires_auth && token.empty())
            return "not signed in";
        char url[2048] = {};
        if (from.base_url.empty() ||
            rac_build_url(from.base_url.c_str(), batch.endpoint.c_str(), url, sizeof(url)) < 0)
            return "no usable backend URL";
        if (rac_http_transport_is_registered() != RAC_TRUE)
            return "no HTTP transport";

        std::vector<rac_http_header_kv_t> headers;
        const rac_http_header_kv_t* defaults = nullptr;
        size_t default_count = 0;
        if (rac_http_default_headers(&defaults, &default_count) == RAC_SUCCESS && defaults)
            headers.assign(defaults, defaults + default_count);
        const std::string authorization = "Bearer " + token;
        if (batch.requires_auth)
            headers.push_back({"Authorization", authorization.c_str()});

        rac_http_client_t* client = nullptr;
        if (rac_http_client_create(&client) != RAC_SUCCESS)
            return "no HTTP client";
        rac_http_request_t request = {};
        request.method = "POST";
        request.url = url;
        request.headers = headers.data();
        request.header_count = headers.size();
        request.body_bytes = reinterpret_cast<const uint8_t*>(batch.json.data());
        request.body_len = batch.json.size();
        request.timeout_ms = static_cast<int32_t>(timeout.count());
        request.follow_redirects = RAC_FALSE;

        rac_http_response_t response = {};
        const rac_result_t rc = rac_http_request_send(client, &request, &response);
        const bool accepted =
            rc == RAC_SUCCESS && response.status >= 200 && response.status < 300;
        rac_http_response_free(&response);
        rac_http_client_destroy(client);
        return accepted ? nullptr : "the backend did not accept the batch";
    }

    // How long the next request may take.
    milliseconds time_left() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopping_)
            return kSendTimeout;
        return std::chrono::duration_cast<milliseconds>(deadline_ - Clock::now());
    }

    std::mutex lifecycle_mutex_;  // one start or stop at a time
    rac_telemetry_manager_t* manager_ = nullptr;  // changes only while the thread does not run
    std::thread thread_;

    std::mutex mutex_;  // guards everything below
    std::condition_variable work_;
    std::condition_variable sent_changed_;
    uint64_t wanted_ = 0;  // how often a send was asked for
    uint64_t sent_ = 0;    // the last of them that is done
    bool running_ = false;
    bool stopping_ = false;
    Clock::time_point deadline_;
    Account held_;
    std::string held_token_;
};

// Never destroyed: an app may exit without shutdown(), and the destructor of a
// running std::thread would abort the process then.
TelemetrySender& sender() {
    static auto& instance = *new TelemetrySender();
    return instance;
}

}  // namespace

void StartTelemetry(rac_environment_t env, const char* device_id, const char* platform,
                    const char* sdk_version) {
    sender().start(env, device_id, platform, sdk_version);
}

void FlushTelemetry() {
    sender().flush();
}

void HoldTelemetryAccount() {
    sender().hold_account();
}

void StopTelemetry() {
    sender().stop();
}

}  // namespace rac_electron

#endif  // RAC_ELECTRON_HAVE_DESKTOP

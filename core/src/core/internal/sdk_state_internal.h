/**
 * @file sdk_state_internal.h
 * @brief What the core asks of the SDK state beyond the public C ABI.
 */

#ifndef RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H
#define RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H

#include <cstdint>
#include <string>

namespace rac::state {

/** Whether the backend expects an account for what is sent. */
enum class AccountNeed {
    kNoRun,     // sent without the SDK
    kStarting,  // not known before the key is stored
    kNo,
    kYes,
};

uint32_t shutdown_count();

/**
 * That of this run, and after a shutdown that of the last one, for what could not be sent
 * before. kNoRun when the SDK does not run and has not since shutdown_count() was `since`.
 */
AccountNeed account_need(uint32_t since);

struct Backend {
    std::string base_url;
    std::string api_key;
};

/** The URL together with its key, also while the SDK starts with others. */
Backend backend();

/** rac_state_set_device_registered(true), only while the SDK still talks to `backend`, which is
 *  rac::auth::current_backend() from before the platform was asked. */
void mark_device_registered(const std::string& backend);

}  // namespace rac::state

#endif  // RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H

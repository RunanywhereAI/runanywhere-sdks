/**
 * @file sdk_state_internal.h
 * @brief What the core asks of the SDK state beyond the public C ABI.
 */

#ifndef RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H
#define RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H

#include <cstdint>

namespace rac::state {

/** Whether the backend expects an account for what is sent. */
enum class AccountNeed {
    kNoRun,     // sent without the SDK
    kStarting,  // not known before the key is stored
    kNo,
    kYes,
};

/** A start begins. Its first events are published before its key is stored. */
void expect_start();

/** Counts the starts and the shutdowns. */
uint32_t change_count();

/**
 * That of this run, and after a shutdown that of the last one, for what could not be sent
 * before. kNoRun when the SDK does not run and has not since change_count() was `since`.
 */
AccountNeed account_need(uint32_t since);

}  // namespace rac::state

#endif  // RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H

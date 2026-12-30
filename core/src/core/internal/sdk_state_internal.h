/**
 * @file sdk_state_internal.h
 * @brief What the core asks of the SDK state beyond the public C ABI.
 */

#ifndef RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H
#define RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H

#include <optional>

namespace rac::state {

/**
 * Whether the backend expects an account for what this run sends. Nothing while the SDK does
 * not run, except in a shutdown that still has the key for the last batch. Read in one step,
 * so a restart in between never makes a run with a key look like one without.
 */
std::optional<bool> needs_account();

}  // namespace rac::state

#endif  // RAC_CORE_INTERNAL_SDK_STATE_INTERNAL_H

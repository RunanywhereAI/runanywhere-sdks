/**
 * @file device_registration_internal.h
 * @brief Device registrations that belong to one session.
 *
 * Not part of the public C ABI.
 */

#ifndef RAC_INFRASTRUCTURE_DEVICE_DEVICE_REGISTRATION_INTERNAL_H
#define RAC_INFRASTRUCTURE_DEVICE_DEVICE_REGISTRATION_INTERNAL_H

#include "infrastructure/network/auth_session_internal.h"
#include "rac/core/rac_error.h"
#include "rac/infrastructure/network/rac_environment.h"

namespace rac::device {

/**
 * rac_device_manager_register_if_needed() for the account of `session`. RAC_ERROR_CANCELLED when
 * it ended; nothing is registered for the next account then.
 */
rac_result_t register_if_needed(const rac::auth::Session& session, rac_environment_t env,
                                const char* build_token);

/**
 * The same, but returns RAC_ERROR_SERVICE_BUSY instead of waiting for a registration that is
 * already running. For the answer to a token request: the platform's registration callback can
 * ask for a token, so waiting here could wait for itself.
 */
rac_result_t register_unless_busy(const rac::auth::Session& session, rac_environment_t env);

/**
 * The session of the registration that runs on this thread. A callback of the core that sends it
 * uses this one, because another account can start before the callback runs. With no registration
 * on this thread it is a session that has no token.
 */
const rac::auth::Session& registration_session();

}  // namespace rac::device

#endif  // RAC_INFRASTRUCTURE_DEVICE_DEVICE_REGISTRATION_INTERNAL_H

/**
 * @file auth_session_internal.h
 * @brief Keeps a token request from bringing back an account that signed out meanwhile.
 *
 * Not part of the public C ABI. A sign-in or renewal takes the current session
 * before it sends, and applies the answer only when that session still stands.
 */

#ifndef RAC_AUTH_SESSION_INTERNAL_H
#define RAC_AUTH_SESSION_INTERNAL_H

#include <cstdint>
#include <functional>

#include "rac/core/rac_error.h"

namespace rac::auth {

/** Changes whenever the auth state is cleared or reset. */
uint64_t current_session();

/**
 * Applies the answer to a refresh or authenticate request.
 *
 * `before_callbacks` runs before events and a device registration call into the
 * platform: after the tokens are stored, or before the failure event when the
 * answer cannot be read or saved. A callback may wait for a token on another
 * thread, so a lock that thread needs has to be released there.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then.
 */
rac_result_t handle_token_response(const char* json, bool refresh, uint64_t session,
                                   const std::function<void()>& before_callbacks);

/**
 * Forgets tokens the backend no longer accepts.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then.
 */
rac_result_t drop_tokens(uint64_t session);

}  // namespace rac::auth

#endif  // RAC_AUTH_SESSION_INTERNAL_H

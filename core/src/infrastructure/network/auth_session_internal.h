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

#include "rac/core/rac_error.h"

namespace rac::auth {

/** Changes whenever the auth state is cleared or reset. */
uint64_t current_session();

/**
 * Applies the answer to a refresh or authenticate request.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then.
 */
rac_result_t handle_token_response(const char* json, bool refresh, uint64_t session);

/**
 * Forgets tokens the backend no longer accepts. `session` becomes the one that follows.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then.
 */
rac_result_t drop_tokens(uint64_t& session);

}  // namespace rac::auth

#endif  // RAC_AUTH_SESSION_INTERNAL_H

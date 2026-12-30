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
#include <string>

#include "rac/core/rac_error.h"

namespace rac::auth {

/**
 * What a token request belongs to. It ends when the auth state is cleared, or when the
 * SDK starts with another backend or API key.
 */
struct Session {
    uint64_t id = 0;
    std::string account;  // the backend and API key, as a hash

    bool operator==(const Session&) const = default;
};

Session current_session();

/**
 * The session for a request that begins now. Forgets tokens of another account first: the
 * app may have set a new key or URL and not reached phase 1 yet.
 */
Session start_session();

/**
 * The access token of the account that is signed in, or NULL when `session` ended.
 * Valid until the next call on this thread.
 */
const char* access_token(const Session& session);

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
rac_result_t handle_token_response(const char* json, bool refresh, const Session& session,
                                   const std::function<void()>& before_callbacks);

/**
 * Forgets tokens the backend no longer accepts.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then.
 */
rac_result_t drop_tokens(const Session& session);

/**
 * Forgets tokens that belong to another backend or API key than the SDK runs with now.
 *
 * Some platforms restore the stored tokens before phase 1, when neither is known. Tokens
 * stored by a version that did not note their account count as another one.
 */
void drop_tokens_of_another_account();

}  // namespace rac::auth

#endif  // RAC_AUTH_SESSION_INTERNAL_H

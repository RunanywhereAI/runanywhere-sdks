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
    std::string backend;  // its URL and the API key, if any, as a hash
    uint32_t run = 0;     // what it reports belongs to this one, see rac::telemetry::current_run()

    bool operator==(const Session&) const = default;
};

/**
 * The backend and API key a run talks to, as a hash, so that it can be stored and kept after
 * the key is gone.
 */
std::string account_id(const std::string& base_url, const std::string& api_key);

/** The id of what this run talks to, with a key or without one. Does not wait for the session. */
std::string current_backend();

Session current_session();

/**
 * Ends the session of any other account and forgets its tokens, then runs `set_state`, which
 * gives the SDK this URL and key. No token is read or loaded in between, so an old one is
 * never seen together with the new URL and key. `set_state` must not use the auth state.
 */
void change_account(const std::string& base_url, const std::string& api_key,
                    const std::function<void()>& set_state);

/**
 * The session for a request or a start that begins now. Forgets tokens of another account
 * first, so they are neither returned nor sent. Some platforms restore the stored tokens
 * before the key and URL are known.
 *
 * Tokens stored by a version that did not note their account count as another one. A run
 * without a key has no account. What is stored stays: see rac_auth_load_stored_tokens().
 *
 * On a thread that is bound to a session it has the id of that one. When that one has ended it is
 * no current session, so nothing is sent or stored for it. See rac_auth_bind_session().
 */
Session start_session();

/**
 * The access token of the account that is signed in, or NULL when `session` ended.
 * Valid until the next call on this thread.
 */
const char* access_token(const Session& session);

/** The same, after it renewed a token that is about to run out. See
 *  rac_sdk_get_fresh_access_token(). */
const char* fresh_access_token(const Session& session);

/**
 * Applies the answer to a refresh or authenticate request.
 *
 * `before_callbacks` runs before events and a device registration call into the
 * platform: after the tokens are stored, or before the failure event when the
 * answer cannot be read or saved. A callback may wait for a token on another
 * thread, so a lock that thread needs has to be released there.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then, and
 *         nothing is reported.
 */
rac_result_t handle_token_response(const char* json, bool refresh, const Session& session,
                                   const std::function<void()>& before_callbacks);

/**
 * Forgets tokens the backend no longer accepts.
 *
 * @return RAC_ERROR_CANCELLED when `session` ended meanwhile; nothing changes then.
 */
rac_result_t drop_tokens(const Session& session);

}  // namespace rac::auth

#endif  // RAC_AUTH_SESSION_INTERNAL_H

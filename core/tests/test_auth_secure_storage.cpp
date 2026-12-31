/**
 * @file test_auth_secure_storage.cpp
 * @brief Fail-closed auth persistence and secure-storage status coverage.
 */

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#include "rac/core/rac_error.h"
#include "rac/core/rac_sdk_state.h"
#include "rac/infrastructure/network/rac_auth_manager.h"

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                                       \
    do {                                                                                         \
        ++test_count;                                                                            \
        if (!(cond)) {                                                                           \
            ++fail_count;                                                                        \
            std::fprintf(stderr, "  FAIL: %s (%s:%d) - %s\n", label, __FILE__, __LINE__, #cond); \
        } else {                                                                                 \
            std::fprintf(stdout, "  ok:   %s\n", label);                                         \
        }                                                                                        \
    } while (0)

struct FakeSecureStorage {
    std::unordered_map<std::string, std::string> values;
    std::string failing_store_key;
    std::string failing_retrieve_key;
    std::string failing_delete_key;
    int delete_calls = 0;
};

int store_value(const char* key, const char* value, void* context) {
    auto* storage = static_cast<FakeSecureStorage*>(context);
    if (key == nullptr || value == nullptr || storage == nullptr) {
        return -1;
    }
    if (storage->failing_store_key == key) {
        return -1;
    }
    storage->values[key] = value;
    return 0;
}

int retrieve_value(const char* key, char* out_value, size_t buffer_size, void* context) {
    auto* storage = static_cast<FakeSecureStorage*>(context);
    if (key == nullptr || out_value == nullptr || buffer_size == 0 || storage == nullptr) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (storage->failing_retrieve_key == key) {
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }
    const auto found = storage->values.find(key);
    if (found == storage->values.end()) {
        return RAC_ERROR_FILE_NOT_FOUND;
    }
    if (found->second.size() + 1 > buffer_size) {
        return RAC_ERROR_BUFFER_TOO_SMALL;
    }
    std::memcpy(out_value, found->second.c_str(), found->second.size() + 1);
    return static_cast<int>(found->second.size());
}

int delete_value(const char* key, void* context) {
    auto* storage = static_cast<FakeSecureStorage*>(context);
    if (key == nullptr || storage == nullptr) {
        return -1;
    }
    ++storage->delete_calls;
    if (storage->failing_delete_key == key) {
        return -1;
    }
    storage->values.erase(key);
    return 0;
}

rac_secure_storage_t make_storage(FakeSecureStorage* context) {
    rac_secure_storage_t storage = {};
    storage.store = store_value;
    storage.retrieve = retrieve_value;
    storage.delete_key = delete_value;
    storage.context = context;
    return storage;
}

constexpr const char* kAuthResponse =
    R"({"access_token":"access-1","refresh_token":"refresh-1","device_id":"device-1","user_id":"user-1","organization_id":"org-1","token_type":"bearer","expires_in":3600})";
constexpr const char* kAuthResponseWithoutOptionalIdentity =
    R"({"access_token":"access-2","refresh_token":"refresh-2","token_type":"bearer","expires_in":3600})";

/** While the app starts with one key after another, a thread reads the key and then the token. */
void run_reads_during_a_switch() {
    constexpr int kAccounts = 3000;
    std::atomic<bool> done{false};
    std::atomic<int> old_tokens{0};
    std::thread reader([&] {
        while (!done) {
            const int key = std::atoi(rac_state_get_api_key());
            const char* token = rac_auth_get_access_token();
            if (token != nullptr && std::atoi(token) < key) {
                ++old_tokens;
            }
        }
    });
    for (int account = 1; account <= kAccounts; ++account) {
        const std::string name = std::to_string(account);
        rac_state_initialize(RAC_ENV_DEVELOPMENT, name.c_str(), "https://api.example.test",
                             "device");
        (void)rac_auth_handle_authenticate_response(
            (R"({"access_token":")" + name + R"(","refresh_token":"refresh","expires_in":3600})")
                .c_str());
    }
    done = true;
    reader.join();
    CHECK(rac_auth_is_authenticated(), "the last account is signed in");
    CHECK(old_tokens == 0, "a token of the last account is never read with the new key");
    rac_state_shutdown();
    rac_auth_reset();
}

/** A thread loads the stored tokens while the app starts with a key and without one in turn. */
void run_loads_during_a_switch(const FakeSecureStorage& stored) {
    constexpr int kStarts = 3000;
    const auto start = [](const char* api_key) {
        rac_state_initialize(RAC_ENV_DEVELOPMENT, api_key, "https://api.example.test", "device");
    };
    start("key");
    CHECK(rac_auth_handle_authenticate_response(kAuthResponse) == RAC_SUCCESS, "signed in");
    std::atomic<bool> done{false};
    std::thread loader([&] {
        while (!done) {
            (void)rac_auth_load_stored_tokens();
        }
    });
    int tokens_without_a_key = 0;
    for (int i = 0; i < kStarts; ++i) {
        start("");
        tokens_without_a_key += rac_auth_get_access_token() != nullptr ? 1 : 0;
        start("key");
    }
    done = true;
    loader.join();
    CHECK(tokens_without_a_key == 0, "a start without a key has no token");
    CHECK(stored.values.count(RAC_KEY_ACCESS_TOKEN) == 1, "the stored account is kept for the key");
    rac_state_shutdown();
    rac_auth_reset();
}

void run_restore_of_long_tokens() {
    const std::string access_token(5000, 'a');
    const std::string refresh_token(5000, 'r');
    const std::string answer = R"({"access_token":")" + access_token + R"(","refresh_token":")" +
                               refresh_token + R"(","device_id":"d","expires_in":3600})";
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "key", "https://api.example.test", "device");
    CHECK(rac_auth_handle_authenticate_response(answer.c_str()) == RAC_SUCCESS, "signed in");
    rac_state_shutdown();
    rac_auth_reset();
    CHECK(rac_auth_load_stored_tokens() == RAC_SUCCESS, "long tokens are restored");
    const char* restored = rac_auth_get_access_token();
    CHECK(restored && access_token == restored, "the access token whole");
    char* request = rac_auth_build_refresh_request();
    CHECK(request && std::string(request).find(refresh_token) != std::string::npos,
          "the refresh token too");
    std::free(request);
    rac_auth_reset();
}

/** Some platforms restore before the start says which account it is. */
void run_restore_before_a_start(FakeSecureStorage& stored) {
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "key", "https://api.example.test", "device");
    CHECK(rac_auth_handle_authenticate_response(kAuthResponse) == RAC_SUCCESS, "signed in");
    rac_state_shutdown();
    rac_auth_reset();
    CHECK(rac_auth_load_stored_tokens() == RAC_SUCCESS, "what was stored together is restored");
    rac_state_initialize(RAC_ENV_DEVELOPMENT, "key", "https://api.example.test", "device");
    CHECK(rac_auth_is_authenticated(), "and a start with the same account keeps it");
    rac_state_shutdown();
    rac_auth_reset();

    const std::string refresh_token =
        std::exchange(stored.values[RAC_KEY_REFRESH_TOKEN], "of-another-account");
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_FILE_NOT_FOUND, "a mix is not");
    CHECK(!rac_auth_is_authenticated(), "and signs nobody in");
    stored.values[RAC_KEY_REFRESH_TOKEN] = refresh_token;
    CHECK(rac_auth_load_stored_tokens() == RAC_SUCCESS, "until the other process has stored all");
}

}  // namespace

int main() {
    std::fprintf(stdout, "test_auth_secure_storage\n");

    FakeSecureStorage fake;
    rac_secure_storage_t storage = make_storage(&fake);

    rac_auth_init(&storage);
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_FILE_NOT_FOUND,
          "clean access-token miss stays distinct");

    fake.failing_retrieve_key = RAC_KEY_ACCESS_TOKEN;
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_SECURE_STORAGE_FAILED,
          "authenticated access-token read failure propagates");
    fake.failing_retrieve_key.clear();

    fake.values[RAC_KEY_ACCESS_TOKEN] = "";
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_SECURE_STORAGE_FAILED,
          "present empty access token is storage corruption, not a clean miss");

    fake.values[RAC_KEY_ACCESS_TOKEN] = "stored-access";
    fake.values[RAC_KEY_REFRESH_TOKEN] = "";
    CHECK(rac_auth_load_stored_tokens() == RAC_ERROR_SECURE_STORAGE_FAILED,
          "present empty optional token is storage corruption, not omission");
    fake.values.erase(RAC_KEY_REFRESH_TOKEN);
    CHECK(rac_auth_load_stored_tokens() == RAC_SUCCESS,
          "optional clean misses do not block token restore");
    CHECK(rac_auth_is_authenticated(), "successful restore authenticates state");
    CHECK(std::strcmp(rac_auth_get_access_token(), "stored-access") == 0,
          "successful restore retains exact access token");

    rac_auth_init(&storage);
    fake.values.clear();
    fake.failing_store_key = RAC_KEY_REFRESH_TOKEN;
    fake.delete_calls = 0;
    CHECK(rac_auth_handle_authenticate_response(kAuthResponse) == RAC_ERROR_SECURE_STORAGE_FAILED,
          "authentication reports durable persistence failure");
    CHECK(!rac_auth_is_authenticated(), "persistence failure clears in-memory auth state");
    // Without an API key there is no account to store, so saving deletes that one too.
    CHECK(fake.delete_calls == 1 + 6, "persistence rollback attempts every auth-key deletion");
    CHECK(fake.values.empty(), "persistence rollback removes partial durable state");

    fake.failing_store_key.clear();
    fake.failing_delete_key.clear();
    fake.delete_calls = 0;
    CHECK(rac_auth_handle_authenticate_response(kAuthResponse) == RAC_SUCCESS,
          "authentication succeeds when every secure write commits");
    fake.delete_calls = 0;
    CHECK(rac_auth_handle_refresh_response(kAuthResponseWithoutOptionalIdentity) == RAC_SUCCESS,
          "refresh succeeds when optional identity is omitted");
    CHECK(fake.delete_calls == 4,
          "refresh deletes every omitted optional identity value, and the account without a key");
    CHECK(fake.values.size() == 2 && fake.values.count(RAC_KEY_ACCESS_TOKEN) == 1 &&
              fake.values.count(RAC_KEY_REFRESH_TOKEN) == 1,
          "durable auth snapshot contains no stale optional identity");

    fake.failing_delete_key = RAC_KEY_REFRESH_TOKEN;
    fake.delete_calls = 0;
    CHECK(rac_auth_clear() == RAC_ERROR_SECURE_STORAGE_FAILED,
          "logout reports a durable deletion failure");
    CHECK(fake.delete_calls == 6, "logout attempts every deletion after one fails");
    CHECK(!rac_auth_is_authenticated(), "logout always clears process-local auth state");
    CHECK(fake.values.size() == 1 && fake.values.count(RAC_KEY_REFRESH_TOKEN) == 1,
          "only the injected failed deletion remains persisted");

    fake.failing_delete_key.clear();
    CHECK(rac_auth_clear() == RAC_SUCCESS, "logout succeeds after durable storage recovers");
    CHECK(fake.values.empty(), "successful logout removes all persisted auth state");

    // -------------------------------------------------------------------
    // PR #605 review issue #6: access-only storage cannot report
    // authenticated forever. rac_auth_load_stored_tokens() always sets
    // token_expires_at = 0 (expiry unknown after a restore) — the fix lives
    // in the runtime staleness check (rac_auth_needs_refresh() /
    // rac_auth_get_valid_token()), not at load time, so the pre-existing
    // "optional clean misses do not block token restore" contract above
    // must keep passing unchanged (it does: access-only restore still
    // succeeds and authenticates).
    // -------------------------------------------------------------------

    // Access-only restore (57856ce / 22946cb regression path): no refresh
    // token was ever persisted (legacy storage). is_authenticated() is
    // true, but the token must be reported stale so callers do not trust it
    // forever — get_valid_token must signal "needs refresh" rather than
    // handing back the possibly-expired access token.
    rac_auth_init(&storage);
    fake.values.clear();
    fake.values[RAC_KEY_ACCESS_TOKEN] = "legacy-access-only";
    CHECK(rac_auth_load_stored_tokens() == RAC_SUCCESS,
          "access-only restore still succeeds (no load-time regression)");
    CHECK(rac_auth_is_authenticated(), "access-only restore authenticates state");
    CHECK(rac_auth_needs_refresh(),
          "access-only restore must report stale, not authenticated forever");
    {
        const char* token = nullptr;
        bool needs_refresh = false;
        CHECK(rac_auth_get_valid_token(&token, &needs_refresh) == 1,
              "access-only restore signals refresh needed, not a valid token");
        CHECK(needs_refresh, "access-only restore sets out_needs_refresh");
        CHECK(token == nullptr, "access-only restore does not hand back the stale token");
    }

    // Valid refresh-pair restore: both tokens were persisted. Expiry is
    // still unknown immediately after a restore (by design — the in-memory
    // expiry timestamp is never persisted), so this also reports "needs
    // refresh" once — but unlike the access-only case, a real refresh_token
    // exists so the caller's refresh actually can succeed instead of
    // failing closed into a full re-authenticate.
    rac_auth_init(&storage);
    fake.values.clear();
    fake.values[RAC_KEY_ACCESS_TOKEN] = "restored-access";
    fake.values[RAC_KEY_REFRESH_TOKEN] = "restored-refresh";
    CHECK(rac_auth_load_stored_tokens() == RAC_SUCCESS, "valid refresh-pair restore succeeds");
    CHECK(rac_auth_is_authenticated(), "valid refresh-pair restore authenticates state");
    CHECK(rac_auth_needs_refresh(),
          "valid refresh-pair restore also revalidates once (unknown expiry)");
    {
        const char* token = nullptr;
        bool needs_refresh = false;
        CHECK(rac_auth_get_valid_token(&token, &needs_refresh) == 1,
              "valid refresh-pair restore signals refresh needed for the same reason");
        CHECK(needs_refresh, "valid refresh-pair restore sets out_needs_refresh");
    }
    CHECK(std::strcmp(rac_auth_get_refresh_token(), "restored-refresh") == 0,
          "valid refresh-pair restore retains the refresh token a real refresh needs");

    // Previously regressed model-assignment/auth path (22946cb): a freshly
    // *authenticated* (not restored) session has a known, far-future expiry
    // and must NOT be treated as needing refresh — this is the fast path
    // perform_authentication()/rac_sdk_retry_http_proto() share with phase-2
    // model-assignment/registration, and the fix here must not make a
    // healthy session look stale.
    rac_auth_init(&storage);
    fake.values.clear();
    fake.failing_store_key.clear();
    CHECK(rac_auth_handle_authenticate_response(kAuthResponse) == RAC_SUCCESS,
          "fresh authenticate succeeds");
    CHECK(!rac_auth_needs_refresh(),
          "a freshly authenticated session with a healthy expiry is not stale");
    {
        const char* token = nullptr;
        bool needs_refresh = false;
        CHECK(rac_auth_get_valid_token(&token, &needs_refresh) == 0,
              "a freshly authenticated session returns its valid token immediately");
        CHECK(!needs_refresh, "a freshly authenticated session does not request a refresh");
        CHECK(token != nullptr && std::strcmp(token, "access-1") == 0,
              "a freshly authenticated session's valid token is the one just issued");
    }

    rac_auth_clear();
    run_reads_during_a_switch();
    run_loads_during_a_switch(fake);
    run_restore_of_long_tokens();
    run_restore_before_a_start(fake);

    std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
    return fail_count == 0 ? 0 : 1;
}

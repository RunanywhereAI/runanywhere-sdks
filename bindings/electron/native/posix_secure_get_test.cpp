// Hermetic checks for how posix_secure_get and posix_secure_delete report a missing
// key and a key that exists but cannot be opened or removed. Standalone: links the
// adapter and rac_alloc only.

#include "posix_platform_adapter.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>

#include <sys/resource.h>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_types.h"

namespace fs = std::filesystem;

// posix_list_dir references the logger. These tests never call it.
extern "C" rac_log_level_t rac_logger_get_min_level(void) { return RAC_LOG_ERROR; }

extern "C" void rac_logger_logf(rac_log_level_t, const char*, const rac_log_metadata_t*,
                                const char*, ...) {}

namespace {

int g_failed = 0;
int g_passed = 0;

void check(bool ok, const char* name, const std::string& detail) {
    if (ok) {
        ++g_passed;
        std::cout << "PASS " << name << "\n";
        return;
    }
    ++g_failed;
    std::cout << "FAIL " << name << " " << detail << "\n";
}

std::string rc_text(rac_result_t rc) { return "rc=" + std::to_string(rc); }

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& tag) {
        const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / (tag + "-" + std::to_string(unique));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void test_missing(rac_platform_adapter_t* adapter, const char* name) {
    char* value = nullptr;
    const rac_result_t rc = adapter->secure_get("no-such-key", &value, nullptr);
    check(rc == RAC_ERROR_FILE_NOT_FOUND && value == nullptr, name, rc_text(rc));
    rac_free(value);
}

void test_round_trip(rac_platform_adapter_t* adapter, const char* name, const char* expected) {
    const rac_result_t set_rc = adapter->secure_set("round-trip-key", expected, nullptr);
    char* value = nullptr;
    const rac_result_t get_rc = adapter->secure_get("round-trip-key", &value, nullptr);
    const bool same = value != nullptr && std::strcmp(value, expected) == 0;
    check(set_rc == RAC_SUCCESS && get_rc == RAC_SUCCESS && same, name,
          "set " + rc_text(set_rc) + " get " + rc_text(get_rc));
    rac_free(value);
}

// With no descriptors left, fopen fails on a key that exists. Unlike a chmod 000
// file, this also fails when the test runs as root.
void test_unopenable(rac_platform_adapter_t* adapter) {
    const rac_result_t set_rc = adapter->secure_set("locked-key", "value", nullptr);
    struct rlimit saved{};
    if (set_rc != RAC_SUCCESS || ::getrlimit(RLIMIT_NOFILE, &saved) != 0) {
        check(false, "unopenable", "setup failed, set " + rc_text(set_rc));
        return;
    }
    struct rlimit none = saved;
    none.rlim_cur = 0;
    if (::setrlimit(RLIMIT_NOFILE, &none) != 0) {
        check(false, "unopenable", "setup failed, could not lower RLIMIT_NOFILE");
        return;
    }
    char* value = nullptr;
    const rac_result_t rc = adapter->secure_get("locked-key", &value, nullptr);
    ::setrlimit(RLIMIT_NOFILE, &saved);
    check(rc == RAC_ERROR_SECURE_STORAGE_FAILED && value == nullptr, "unopenable", rc_text(rc));
    rac_free(value);
}

void test_delete_missing(rac_platform_adapter_t* adapter) {
    const rac_result_t rc = adapter->secure_delete("no-such-key", nullptr);
    check(rc == RAC_SUCCESS, "delete-missing", rc_text(rc));
}

void test_delete_round_trip(rac_platform_adapter_t* adapter) {
    const rac_result_t set_rc = adapter->secure_set("delete-key", "value", nullptr);
    const rac_result_t del_rc = adapter->secure_delete("delete-key", nullptr);
    char* value = nullptr;
    const rac_result_t get_rc = adapter->secure_get("delete-key", &value, nullptr);
    check(set_rc == RAC_SUCCESS && del_rc == RAC_SUCCESS && get_rc == RAC_ERROR_FILE_NOT_FOUND,
          "delete", "set " + rc_text(set_rc) + " delete " + rc_text(del_rc) + " get " +
                        rc_text(get_rc));
    rac_free(value);
}

// A non-empty directory at the key's path cannot be removed, even by root.
void test_delete_unremovable(rac_platform_adapter_t* adapter, const fs::path& store) {
    std::error_code ec;
    fs::create_directories(store / "stuck-key" / "child", ec);
    if (ec) {
        check(false, "delete-unremovable", "setup failed: " + ec.message());
        return;
    }
    const rac_result_t rc = adapter->secure_delete("stuck-key", nullptr);
    check(rc == RAC_ERROR_SECURE_STORAGE_FAILED, "delete-unremovable", rc_text(rc));
}

}  // namespace

int main() {
    TempDir tmp("rac-posix-secure-get");
    rac_platform_adapter_t adapter{};
    rac_electron_fill_posix_adapter(&adapter, (tmp.path / "secure").c_str());
    if (!adapter.secure_get || !adapter.secure_set || !adapter.secure_delete) {
        std::cerr << "adapter slots missing\n";
        return 2;
    }

    // The store directory is created by the first secure_set.
    test_missing(&adapter, "missing-before-first-set");
    test_round_trip(&adapter, "round-trip", "value");
    test_round_trip(&adapter, "round-trip-empty", "");
    test_missing(&adapter, "missing");
    test_unopenable(&adapter);
    test_delete_missing(&adapter);
    test_delete_round_trip(&adapter);
    test_delete_unremovable(&adapter, tmp.path / "secure");

    std::cout << "passed=" << g_passed << " failed=" << g_failed << "\n";
    return g_failed == 0 ? 0 : 1;
}

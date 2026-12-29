// win32_platform_adapter.cpp — see header. M0 Win32 platform adapter.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincrypt.h>  // DPAPI: CryptProtectData / CryptUnprotectData (crypt32)

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>

#include "win32_platform_adapter.h"

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_types.h"

namespace fs = std::filesystem;

namespace {

// Set once by rac_electron_fill_win32_adapter before rac_init(); read-only after,
// so the "callbacks may run on any thread" contract holds without locking.
std::string g_secure_dir;

// Distinguish a confirmed missing/non-directory path from a permission or I/O
// failure. The boolean std::filesystem probes collapse both into false, which
// lets orphan pruning mistake an unreadable download folder for a vanished one.
bool is_confirmed_missing(const std::error_code& ec) {
    return ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory;
}

// Confirm that `directory` exists and is a directory. Only an affirmative
// missing/non-directory result maps to FILE_NOT_FOUND; denied or unknown
// probes stay inconclusive for callers that preserve registry state.
rac_result_t classify_directory_probe(const fs::path& directory) {
    std::error_code ec;
    const fs::file_status status = fs::status(directory, ec);
    if (is_confirmed_missing(ec)) {
        return RAC_ERROR_FILE_NOT_FOUND;
    }
    if (ec) {
        return RAC_ERROR_FILE_READ_FAILED;
    }
    switch (status.type()) {
        case fs::file_type::not_found:
            return RAC_ERROR_FILE_NOT_FOUND;
        case fs::file_type::none:
        case fs::file_type::unknown:
            return RAC_ERROR_FILE_READ_FAILED;
        default:
            return fs::is_directory(status) ? RAC_SUCCESS : RAC_ERROR_FILE_NOT_FOUND;
    }
}

const char* level_name(rac_log_level_t lvl) {
    switch (lvl) {
        case RAC_LOG_TRACE: return "TRACE";
        case RAC_LOG_DEBUG: return "DEBUG";
        case RAC_LOG_INFO: return "INFO";
        case RAC_LOG_WARNING: return "WARN";
        case RAC_LOG_ERROR: return "ERROR";
        case RAC_LOG_FATAL: return "FATAL";
        default: return "?";
    }
}

// The platform-adapter contract states paths are UTF-8. On MSVC, narrow fopen() and
// fs::path(const char*) interpret bytes in the process ANSI code page, so a non-ASCII path
// (common on localized Windows profiles, e.g. C:\Users\<accented>\...) fails to open. Convert
// UTF-8 -> UTF-16 explicitly and build fs::path from the wide string / open with _wfopen.
std::wstring utf8_to_wide(const char* utf8) {
    if (!utf8 || !*utf8) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(n - 1), L'\0');  // n counts the NUL terminator
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), n);
    return w;
}

std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

fs::path utf8_path(const char* p) { return fs::path(utf8_to_wide(p)); }

FILE* wfopen_utf8(const fs::path& p, const wchar_t* mode) { return _wfopen(p.c_str(), mode); }

// The secure store is a flat key -> file namespace. Reject a key that could escape the store
// directory (path separators, '..', absolute/drive path, ADS `:`), Windows reserved device
// names (NUL/CON/…), or trailing dots/spaces (Win32 strips them). Defense in depth: the JS
// facade validates too. Keys are used as filenames one-to-one after this gate.
bool secure_key_ok(const char* key) {
    if (!key || !*key) return false;
    std::string k(key);
    if (k == "." || k == "..") return false;
    if (k.find('/') != std::string::npos || k.find('\\') != std::string::npos) return false;
    if (k.find(':') != std::string::npos) return false;  // ADS / drive separator
    if (k.back() == '.' || k.back() == ' ') return false;
    // Drive-absolute (C:...) or rooted paths (also caught by ':' above for drive).
    if (utf8_path(key).is_absolute()) return false;
    // Reserved device names (case-insensitive), optionally with an extension.
    std::string stem = k;
    const auto dot = stem.find('.');
    if (dot != std::string::npos) stem = stem.substr(0, dot);
    for (char& c : stem) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    static const char* kReserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    };
    for (const char* r : kReserved) {
        if (stem == r) return false;
    }
    return true;
}

rac_bool_t win_file_exists(const char* path, void*) {
    if (!path) return RAC_FALSE;
    std::error_code ec;
    return (fs::exists(utf8_path(path), ec) && !ec) ? RAC_TRUE : RAC_FALSE;
}

rac_result_t win_file_read(const char* path, void** out_data, size_t* out_size, void*) {
    if (!path || !out_data || !out_size) return RAC_ERROR_INVALID_ARGUMENT;
    *out_data = nullptr;
    *out_size = 0;
    FILE* f = wfopen_utf8(utf8_path(path), L"rb");
    if (!f) return RAC_ERROR_FILE_NOT_FOUND;
    // Use 64-bit seek/tell — plain ftell/long truncates files >2GB on Win32. Both
    // seek results are checked, and the measured position is validated as a
    // nonnegative value representable in size_t, before any allocation or read.
    if (_fseeki64(f, 0, SEEK_END) != 0) {
        fclose(f);
        return RAC_ERROR_FILE_READ_FAILED;
    }
    __int64 n = _ftelli64(f);
    if (n < 0 || static_cast<unsigned long long>(n) >
                     static_cast<unsigned long long>(std::numeric_limits<size_t>::max())) {
        fclose(f);
        return RAC_ERROR_FILE_READ_FAILED;
    }
    if (_fseeki64(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return RAC_ERROR_FILE_READ_FAILED;
    }
    const size_t size = static_cast<size_t>(n);
    // rac_alloc(0) returns null: allocate one owned byte for an empty file so a
    // valid zero-byte read reports success (logical size stays 0), not OOM.
    void* buf = rac_alloc(size > 0 ? size : 1);
    if (!buf) {
        fclose(f);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    size_t got = fread(buf, 1, size, f);
    fclose(f);
    if (got != size) {
        rac_free(buf);
        return RAC_ERROR_FILE_READ_FAILED;
    }
    *out_data = buf;
    *out_size = size;
    return RAC_SUCCESS;
}

rac_result_t win_file_write(const char* path, const void* data, size_t size, void*) {
    if (!path || (!data && size)) return RAC_ERROR_INVALID_ARGUMENT;
    FILE* f = wfopen_utf8(utf8_path(path), L"wb");
    if (!f) return RAC_ERROR_FILE_WRITE_FAILED;
    size_t put = size ? fwrite(data, 1, size, f) : 0;
    int close_rc = fclose(f);
    return (put == size && close_rc == 0) ? RAC_SUCCESS : RAC_ERROR_FILE_WRITE_FAILED;
}

rac_result_t win_file_delete(const char* path, void*) {
    if (!path) return RAC_ERROR_INVALID_ARGUMENT;
    std::error_code ec;
    fs::remove(utf8_path(path), ec);
    return ec ? RAC_ERROR_INTERNAL : RAC_SUCCESS;
}

fs::path secure_path(const char* key) {
    return fs::path(utf8_to_wide(g_secure_dir.c_str())) / fs::path(utf8_to_wide(key));
}

// Secure store backed by Windows DPAPI: values are encrypted with the current
// user's credentials (CryptProtectData, no UI) before hitting disk and decrypted
// on read, so a plaintext-file read cannot recover secrets. The description
// string is bound into the blob; the CRYPTPROTECT_UI_FORBIDDEN flag keeps it
// headless. Data is only decryptable by the same Windows user on this machine.
rac_result_t win_secure_get(const char* key, char** out_value, void*) {
    if (!key || !out_value) return RAC_ERROR_INVALID_ARGUMENT;
    if (!secure_key_ok(key)) return RAC_ERROR_INVALID_ARGUMENT;
    *out_value = nullptr;
    fs::path p = secure_path(key);
    FILE* f = wfopen_utf8(p, L"rb");
    // Only an absent key is a clean miss: callers replace a missing device id, so a
    // key that exists but cannot be opened must report a storage failure.
    if (!f) return errno == ENOENT ? RAC_ERROR_FILE_NOT_FOUND : RAC_ERROR_SECURE_STORAGE_FAILED;
    if (_fseeki64(f, 0, SEEK_END) != 0) {
        fclose(f);
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }
    const __int64 sz = _ftelli64(f);
    if (sz < 0 ||
        static_cast<uint64_t>(sz) > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) ||
        static_cast<uint64_t>(sz) > static_cast<uint64_t>(std::numeric_limits<DWORD>::max())) {
        fclose(f);
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }
    if (_fseeki64(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }
    const size_t enc_size = static_cast<size_t>(sz);
    // rac_alloc(0) returns null: allocate one owned byte for an empty blob so a
    // valid zero-byte read reports success, not OOM. rac_alloc does not throw,
    // so a failed allocation can fclose(f) and return RAC_ERROR_OUT_OF_MEMORY.
    BYTE* enc = static_cast<BYTE*>(rac_alloc(enc_size > 0 ? enc_size : 1));
    if (!enc) {
        fclose(f);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    size_t got = enc_size ? fread(enc, 1, enc_size, f) : 0;
    fclose(f);
    if (got != enc_size) {
        rac_free(enc);
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }

    DATA_BLOB in{static_cast<DWORD>(enc_size), enc};
    DATA_BLOB out{0, nullptr};
    const BOOL decrypted = CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr,
                                              CRYPTPROTECT_UI_FORBIDDEN, &out);
    const DWORD err = decrypted ? ERROR_SUCCESS : GetLastError();
    rac_free(enc);
    if (!decrypted) {
        // Published Windows adapters have always written DPAPI blobs, so a
        // decrypt failure is a storage error rather than a missing key.
        const std::string path_utf8 = wide_to_utf8(p.wstring());
        RAC_LOG_WARNING("PlatformAdapter",
                        "DPAPI decrypt failed for secure key '%s' at '%s' (winerr=%lu); "
                        "delete that file to mint a new value",
                        key, path_utf8.c_str(), static_cast<unsigned long>(err));
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }
    char* buf = static_cast<char*>(rac_alloc(static_cast<size_t>(out.cbData) + 1));
    if (!buf) {
        LocalFree(out.pbData);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    std::memcpy(buf, out.pbData, out.cbData);
    buf[out.cbData] = '\0';
    LocalFree(out.pbData);
    *out_value = buf;
    return RAC_SUCCESS;
}

// Write a file through a temporary one in the same directory, so a failed or
// interrupted write leaves the previous file as it was.
bool replace_file(const fs::path& path, const void* data, DWORD size) {
    static std::atomic<unsigned> next_id{0};
    fs::path temp;
    HANDLE file = INVALID_HANDLE_VALUE;
    // CREATE_NEW: a file left behind by a crashed process may have the same name.
    for (int attempt = 0; attempt < 100 && file == INVALID_HANDLE_VALUE; ++attempt) {
        temp = path.parent_path() / (L".rac-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                     std::to_wstring(next_id++) + L".tmp");
        file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS) {
            return false;
        }
    }
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    bool ok =
        WriteFile(file, data, size, &written, nullptr) && written == size && FlushFileBuffers(file);
    ok = CloseHandle(file) && ok;
    if (ok) {
        // Windows refuses to replace a file while a reader has it open, so retry briefly.
        for (int attempt = 0;; ++attempt) {
            ok = MoveFileExW(temp.c_str(), path.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
            const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
            if (ok || attempt == 20 ||
                (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)) {
                break;
            }
            Sleep(10);
        }
    }
    if (!ok) {
        DeleteFileW(temp.c_str());
    }
    return ok;
}

rac_result_t win_secure_set(const char* key, const char* value, void*) {
    if (!key || !value) return RAC_ERROR_INVALID_ARGUMENT;
    if (!secure_key_ok(key)) return RAC_ERROR_INVALID_ARGUMENT;
    std::error_code ec;
    fs::create_directories(fs::path(utf8_to_wide(g_secure_dir.c_str())), ec);

    DATA_BLOB in{static_cast<DWORD>(std::strlen(value)),
                 reinterpret_cast<BYTE*>(const_cast<char*>(value))};
    DATA_BLOB out{0, nullptr};
    if (!CryptProtectData(&in, L"runanywhere-electron", nullptr, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return RAC_ERROR_SECURE_STORAGE_FAILED;
    }
    const bool ok = replace_file(secure_path(key), out.pbData, out.cbData);
    LocalFree(out.pbData);
    return ok ? RAC_SUCCESS : RAC_ERROR_SECURE_STORAGE_FAILED;
}

rac_result_t win_secure_delete(const char* key, void*) {
    if (!key) return RAC_ERROR_INVALID_ARGUMENT;
    if (!secure_key_ok(key)) return RAC_ERROR_INVALID_ARGUMENT;
    std::error_code ec;
    fs::remove(secure_path(key), ec);
    return RAC_SUCCESS;  // a clean miss is success
}

void win_log(rac_log_level_t level, const char* category, const char* message, void*) {
    fprintf(stderr, "[%s] %s: %s\n", level_name(level), category ? category : "",
            message ? message : "");
}

int64_t win_now_ms(void*) {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

rac_result_t win_get_memory_info(rac_memory_info_t* out, void*) {
    if (!out) return RAC_ERROR_INVALID_ARGUMENT;
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return RAC_ERROR_INTERNAL;
    out->total_bytes = ms.ullTotalPhys;
    out->available_bytes = ms.ullAvailPhys;
    out->used_bytes = ms.ullTotalPhys - ms.ullAvailPhys;
    return RAC_SUCCESS;
}

rac_result_t win_list_dir(const char* dir_path, rac_directory_entry_t* out_entries,
                          size_t* in_out_count, void*) {
    if (!dir_path || !in_out_count) return RAC_ERROR_INVALID_ARGUMENT;
    std::error_code ec;
    fs::path dir = utf8_path(dir_path);
    const rac_result_t probe_rc = classify_directory_probe(dir);
    if (probe_rc != RAC_SUCCESS) return probe_rc;
    const size_t cap = out_entries ? *in_out_count : 0;
    size_t written = 0, total = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        ++total;
        if (!out_entries || written >= cap) continue;
        std::string name = wide_to_utf8(it->path().filename().wstring());  // UTF-8 contract
        if (name.size() + 1 > RAC_DIRECTORY_ENTRY_NAME_MAX) {
            // A skipped name makes this a partial listing; callers must not
            // mistake it for a complete directory.
            RAC_LOG_WARNING("PlatformAdapter", "oversized entry in %s", dir_path);
            return RAC_ERROR_FILE_READ_FAILED;
        }
        // The type probe decides whether the walk recurses. A failed probe
        // must stay inconclusive instead of reporting a regular file.
        std::error_code type_ec;
        fs::file_status child_status = fs::status(it->path(), type_ec);
        if (is_confirmed_missing(type_ec)) {
            // A dangling symlink has a missing target but is still a
            // non-directory entry; a vanished entry stays inconclusive.
            type_ec.clear();
            child_status = fs::symlink_status(it->path(), type_ec);
        }
        if (type_ec || child_status.type() == fs::file_type::none ||
            child_status.type() == fs::file_type::unknown ||
            child_status.type() == fs::file_type::not_found) {
            return RAC_ERROR_FILE_READ_FAILED;
        }
        const bool is_dir = fs::is_directory(child_status);
        std::strncpy(out_entries[written].name, name.c_str(), RAC_DIRECTORY_ENTRY_NAME_MAX - 1);
        out_entries[written].name[RAC_DIRECTORY_ENTRY_NAME_MAX - 1] = '\0';
        out_entries[written].is_dir = is_dir ? RAC_TRUE : RAC_FALSE;
        if (is_dir) {
            out_entries[written].size_bytes = 0;
        } else {
            std::error_code size_ec;
            const auto size = fs::file_size(it->path(), size_ec);
            out_entries[written].size_bytes = size_ec ? 0 : static_cast<int64_t>(size);
        }
        ++written;
    }
    // A failed open/advance is an I/O error, not an empty or shorter listing.
    if (ec) return RAC_ERROR_FILE_READ_FAILED;
    if (out_entries && total > cap) {
        // The caller's buffer was too small: a partial fill is not a listing.
        return RAC_ERROR_FILE_READ_FAILED;
    }
    *in_out_count = out_entries ? written : total;
    return RAC_SUCCESS;
}

rac_bool_t win_is_non_empty_dir(const char* path, void*) {
    if (!path) return RAC_FALSE;
    std::error_code ec;
    fs::path p = utf8_path(path);
    if (!fs::is_directory(p, ec) || ec) return RAC_FALSE;
    fs::directory_iterator it(p, ec), end;
    return (!ec && it != end) ? RAC_TRUE : RAC_FALSE;
}

}  // namespace

void rac_electron_fill_win32_adapter(rac_platform_adapter_t* out, const char* secure_dir) {
    if (!out) return;
    g_secure_dir = secure_dir ? secure_dir : ".";
    std::memset(out, 0, sizeof(*out));
    out->abi_version = RAC_PLATFORM_ADAPTER_ABI_VERSION;
    out->struct_size = static_cast<uint32_t>(sizeof(rac_platform_adapter_t));
    out->file_exists = win_file_exists;
    out->file_read = win_file_read;
    out->file_write = win_file_write;
    out->file_delete = win_file_delete;
    out->secure_get = win_secure_get;
    out->secure_set = win_secure_set;
    out->secure_delete = win_secure_delete;
    out->log = win_log;
    out->now_ms = win_now_ms;
    out->get_memory_info = win_get_memory_info;
    out->file_list_directory = win_list_dir;
    out->is_non_empty_directory = win_is_non_empty_dir;
    // http_download / http_download_cancel: NULL by design (D4). Downloads go
    // through rac_desktop_http_transport_register() in addon.cpp — do not fill
    // these slots. extract_archive / get_vendor_id: also NULL.
    out->user_data = nullptr;
}

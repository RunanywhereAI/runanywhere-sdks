/**
 * @file plugin_loader.cpp
 * @brief Dynamic plugin loader implementation.
 *
 * Two compile paths:
 *   - RAC_PLUGIN_MODE_STATIC (iOS / WASM / forced) — `rac_registry_load_plugin`
 *     returns RAC_ERROR_FEATURE_NOT_AVAILABLE so calling it never half-loads
 *     a plugin. Static plugins enter the registry via
 *     `RAC_STATIC_PLUGIN_REGISTER(<name>)` from `rac_plugin_entry.h`.
 *   - RAC_PLUGIN_MODE_SHARED (Android / Linux / macOS / Windows default) — uses
 *     `dlopen(RTLD_NOW | RTLD_LOCAL)` on POSIX and `LoadLibraryA` on Win32.
 *
 * Symbol-resolution convention (from path → entry-symbol name):
 *   `/path/to/librunanywhere_<name>.so`        → `rac_plugin_entry_<name>`
 *   `/path/to/librunanywhere_<name>.dylib`     → `rac_plugin_entry_<name>`
 *   `c:\path\to\runanywhere_<name>.dll`        → `rac_plugin_entry_<name>`
 *   Plugins not following the `runanywhere_` infix may name their file
 *   anything ending in their plugin metadata.name (the loader strips the
 *   `lib` prefix and the file extension and looks for the longest
 *   `rac_plugin_entry_*` symbol that matches the suffix).
 */

#include "plugin_registry_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/plugin/rac_engine_manifest.h"
#include "rac/plugin/rac_plugin_entry.h"
#include "rac/plugin/rac_plugin_loader.h"
#include "rac/plugin/rac_plugin_registration.h"

#if !defined(RAC_PLUGIN_MODE_STATIC) || !RAC_PLUGIN_MODE_STATIC
#if defined(_WIN32)
#include <windows.h>
using rac_lib_handle_t = HMODULE;
/* A plugin's siblings (`rac_backend_<id>.dll`, `rac_commons.dll`, the
 * onnxruntime / sherpa sidecars) are staged in the SAME directory as the
 * plugin. Plain `LoadLibraryA` does NOT search that directory: the standard
 * search order starts at the directory of the *executable* (electron.exe,
 * node.exe), so every dependency beside the plugin is invisible and the load
 * fails with ERROR_MOD_NOT_FOUND (126) — reported here only as the useless
 * "LoadLibrary failed".
 *
 * `LOAD_WITH_ALTERED_SEARCH_PATH` replaces that first entry with the directory
 * of the DLL being loaded, which is exactly the sidecar contract the Electron
 * packaging already relies on (and what QHexRT's own platform::DynLib does).
 * The flag is only meaningful for an absolute path, so fall back to the plain
 * call otherwise rather than silently changing relative-path semantics. */
static bool rac_path_is_absolute(const char* p) {
    if (p == nullptr || p[0] == '\0')
        return false;
    if (p[0] == '\\' || p[0] == '/')
        return true;
    return p[1] == ':' && (p[2] == '\\' || p[2] == '/');
}
static rac_lib_handle_t rac_dl_open(const char* p) {
    if (rac_path_is_absolute(p))
        return LoadLibraryExA(p, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    return LoadLibraryA(p);
}
static void* rac_dl_sym(rac_lib_handle_t h, const char* s) {
    return reinterpret_cast<void*>(GetProcAddress(h, s));
}
static void rac_dl_close(rac_lib_handle_t h) {
    FreeLibrary(h);
}
/* Carry the Win32 error code: "module could not be found" (a missing sidecar)
 * and "is not a valid Win32 application" (an arch mismatch) are different bugs
 * and used to be indistinguishable in the log. */
static const char* rac_dl_error() {
    static thread_local char buffer[256];
    const DWORD code = GetLastError();
    char* text = nullptr;
    const DWORD len = FormatMessageA(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<LPSTR>(&text), 0, nullptr);
    if (len == 0 || text == nullptr) {
        std::snprintf(buffer, sizeof(buffer), "LoadLibrary failed (error %lu)",
                      static_cast<unsigned long>(code));
    } else {
        size_t trimmed = len;
        while (trimmed > 0 && (text[trimmed - 1] == '\n' || text[trimmed - 1] == '\r'))
            text[--trimmed] = '\0';
        std::snprintf(buffer, sizeof(buffer), "LoadLibrary failed (error %lu: %s)",
                      static_cast<unsigned long>(code), text);
    }
    if (text != nullptr)
        LocalFree(text);
    return buffer;
}
#else
#include <dlfcn.h>
using rac_lib_handle_t = void*;
static rac_lib_handle_t rac_dl_open(const char* p) {
    return dlopen(p, RTLD_NOW | RTLD_LOCAL);
}
static void* rac_dl_sym(rac_lib_handle_t h, const char* s) {
    return dlsym(h, s);
}
static void rac_dl_close(rac_lib_handle_t h) {
    dlclose(h);
}
static const char* rac_dl_error() {
    return dlerror();
}
#endif
#endif

namespace {

constexpr const char* LOG_CAT = "PluginLoader";

#if !defined(RAC_PLUGIN_MODE_STATIC) || !RAC_PLUGIN_MODE_STATIC
/* RAII guard for a dlopen handle. Auto-closes on scope exit unless `release()`
 * is called on the final success branch. Replaces the prior manual
 * `rac_dl_close(handle)` on every error path: a future maintainer who adds a
 * new validation step between the dlopen and the final
 * `rac_plugin_registry_register_dynamic` no longer needs to remember to balance
 * the open — the destructor handles it. Linux `dlopen` refcounts the mapping,
 * so any leaked handle would persist for the whole process lifetime. */
struct DlGuard {
    rac_lib_handle_t h{nullptr};
    DlGuard() = default;
    explicit DlGuard(rac_lib_handle_t handle) : h(handle) {}
    ~DlGuard() {
        if (h != nullptr)
            rac_dl_close(h);
    }
    DlGuard(const DlGuard&) = delete;
    DlGuard& operator=(const DlGuard&) = delete;
    DlGuard(DlGuard&& other) noexcept : h(other.h) { other.h = nullptr; }
    DlGuard& operator=(DlGuard&& other) noexcept {
        if (this != &other) {
            if (h != nullptr)
                rac_dl_close(h);
            h = other.h;
            other.h = nullptr;
        }
        return *this;
    }
    rac_lib_handle_t release() noexcept {
        auto r = h;
        h = nullptr;
        return r;
    }
};

/* Tracks one in-flight loader call so a failed load cannot discard the pending
 * manifest of a concurrent load of the same library. The registry only
 * discards unpublished manifests when the last in-flight call for this mapping
 * finishes, including when an entry throws before returning its vtable. */
struct PendingLoadGuard {
    rac_plugin_load_context_t& context;
    const rac_engine_vtable_t* vtable = nullptr;
    bool active = true;

    // Construct only after begin_load succeeds, and after the library guard.
    explicit PendingLoadGuard(rac_plugin_load_context_t& load_context) noexcept
        : context(load_context) {}
    ~PendingLoadGuard() {
        if (active) {
            (void)rac_plugin_registry_finish_load(&context, vtable);
        }
    }
    PendingLoadGuard(const PendingLoadGuard&) = delete;
    PendingLoadGuard& operator=(const PendingLoadGuard&) = delete;

    rac_bool_t finish() noexcept {
        active = false;
        return rac_plugin_registry_finish_load(&context, vtable);
    }
    rac_bool_t finish_failed() noexcept {
        active = false;
        return rac_plugin_registry_finish_failed_load(&context, vtable);
    }
};

void run_failed_load_on_unload(const rac_engine_vtable_t* vtable) noexcept {
    if (vtable == nullptr) {
        return;
    }
    /* Never read or call lifecycle callbacks through a vtable whose ABI layout
     * does not match this host. */
    if (vtable->metadata.abi_version != RAC_PLUGIN_API_VERSION) {
        return;
    }
    if (vtable->on_unload == nullptr) {
        return;
    }
    auto on_unload = vtable->on_unload;
    try {
        on_unload();
    } catch (...) {
        RAC_LOG_ERROR(LOG_CAT, "failed-load on_unload threw");
    }
}

/* Balances an entry() side effect (e.g. a runtime retain) when a load fails
 * before publication. finish_failed_load reserves a cleanup barrier only when
 * this is the last in-flight load for the mapping and the vtable was never
 * published or leased, so an active plugin's on_unload is never called for a
 * refused BUSY/DUPLICATE reload or a concurrent successful load. Newer loads
 * of the mapping wait for callback cleanup so they cannot acquire the provider
 * and then have this cleanup unregister it; a same-thread reentrant load is
 * refused in begin_load instead of waiting on its own cleanup. */
struct FailedLoadCleanup {
    PendingLoadGuard& pending;
    const rac_engine_vtable_t* vtable;
    bool finished = false;

    FailedLoadCleanup(PendingLoadGuard& guard, const rac_engine_vtable_t* vt) noexcept
        : pending(guard), vtable(vt) {}
    ~FailedLoadCleanup() {
        if (!finished) {
            (void)finish();
        }
    }
    FailedLoadCleanup(const FailedLoadCleanup&) = delete;
    FailedLoadCleanup& operator=(const FailedLoadCleanup&) = delete;

    rac_bool_t finish() noexcept {
        finished = true;
        const rac_bool_t last_load = pending.finish_failed();
        if (last_load == RAC_TRUE) {
            run_failed_load_on_unload(vtable);
            rac_plugin_registry_complete_failed_load(pending.context.handle);
        }
        return last_load;
    }
    void disarm() noexcept { finished = true; }
};

/**
 * Derive the plugin entry-symbol name from a library path.
 *
 * Examples:
 *   "/lib/librunanywhere_llamacpp.so"  → "rac_plugin_entry_llamacpp"
 *   "../runanywhere_onnx.dylib"         → "rac_plugin_entry_onnx"
 *   "C:\plugins\runanywhere_qhexrt.dll" → "rac_plugin_entry_qhexrt"
 *   "/foo/myplugin.so"                  → "rac_plugin_entry_myplugin"
 *
 * The "rac_plugin_entry_" prefix is fixed; everything between the last path
 * separator + optional "lib" prefix + optional "runanywhere_" prefix and the
 * file extension is the plugin name.
 */
std::string entry_symbol_from_path(const char* path) {
    if (path == nullptr)
        return {};
    std::string s(path);
    // Drop directory.
    auto last_sep = s.find_last_of("/\\");
    if (last_sep != std::string::npos)
        s.erase(0, last_sep + 1);
    // Drop "lib" prefix (POSIX shared-lib convention; harmless on Win32).
    if (s.starts_with("lib"))
        s.erase(0, 3);
    // Drop file extension.
    auto dot = s.find('.');
    if (dot != std::string::npos)
        s.erase(dot);
    // Drop optional "runanywhere_" infix used by in-tree plugins.
    if (s.starts_with("runanywhere_"))
        s.erase(0, std::strlen("runanywhere_"));
    return std::string("rac_plugin_entry_") + s;
}

/**
 * The backend name to blame when a load fails before we ever see a vtable.
 * `dlopen`/`dlsym` failures have no `metadata.name`, but the file name carries
 * it — `librunanywhere_sherpa.dylib` → `sherpa` — which is exactly the label a
 * host wants in "sherpa is unavailable".
 */
std::string plugin_name_from_path(const char* path) {
    const std::string sym = entry_symbol_from_path(path);
    constexpr const char* kPrefix = "rac_plugin_entry_";
    return sym.size() > std::strlen(kPrefix) ? sym.substr(std::strlen(kPrefix)) : std::string();
}
#endif

}  // namespace

extern "C" {

uint32_t rac_plugin_api_version(void) {
    return RAC_PLUGIN_API_VERSION;
}

#if defined(RAC_PLUGIN_MODE_STATIC) && RAC_PLUGIN_MODE_STATIC

static rac_result_t load_plugin_impl(const char* path, char** out_name) {
    if (out_name != nullptr)
        *out_name = nullptr;
    if (path == nullptr)
        return RAC_ERROR_NULL_POINTER;
    RAC_LOG_DEBUG(LOG_CAT,
                  "rac_registry_load_plugin('%s'): host built with "
                  "RAC_STATIC_PLUGINS=ON; dynamic loading is disabled. Use "
                  "RAC_STATIC_PLUGIN_REGISTER(<name>) instead.",
                  path);
    return RAC_ERROR_FEATURE_NOT_AVAILABLE;
}

#else /* RAC_PLUGIN_MODE_SHARED — real dlopen path */

static rac_result_t load_plugin_impl(const char* path, char** out_name) {
    if (out_name != nullptr)
        *out_name = nullptr;
    if (path == nullptr)
        return RAC_ERROR_NULL_POINTER;

    /* Failures below are recorded against the name parsed from the file so the
     * host can name the degraded backend. The registry records its own
     * failures (ABI / capability / manifest) under the vtable's real name. */
    const std::string blame = plugin_name_from_path(path);

    DlGuard guard{rac_dl_open(path)};
    if (guard.h == nullptr) {
        RAC_LOG_ERROR(LOG_CAT, "rac_registry_load_plugin('%s'): dlopen failed (%s)", path,
                      rac_dl_error());
        rac_registry_record_plugin_unavailable(blame.c_str(), path, RAC_ERROR_PLUGIN_LOAD_FAILED);
        return RAC_ERROR_PLUGIN_LOAD_FAILED;
    }

    rac_plugin_load_context_t context{guard.h, nullptr};
    const rac_result_t tracking_rc = rac_plugin_registry_begin_load(&context);
    if (tracking_rc != RAC_SUCCESS) {
        return tracking_rc;
    }
    PendingLoadGuard load_guard(context);

    const std::string sym = entry_symbol_from_path(path);
    void* entry_sym = rac_dl_sym(guard.h, sym.c_str());
    if (entry_sym == nullptr) {
        RAC_LOG_ERROR(LOG_CAT, "rac_registry_load_plugin('%s'): dlsym('%s') failed (%s)", path,
                      sym.c_str(), rac_dl_error());
        rac_registry_record_plugin_unavailable(blame.c_str(), path, RAC_ERROR_PLUGIN_LOAD_FAILED);
        return RAC_ERROR_PLUGIN_LOAD_FAILED;
    }

    auto entry = reinterpret_cast<rac_plugin_entry_fn>(entry_sym);
    const rac_engine_vtable_t* vt = entry();
    if (vt == nullptr) {
        RAC_LOG_ERROR(LOG_CAT,
                      "rac_registry_load_plugin('%s'): entry '%s' returned NULL vtable", path,
                      sym.c_str());
        rac_registry_record_plugin_unavailable(blame.c_str(), path, RAC_ERROR_PLUGIN_LOAD_FAILED);
        return RAC_ERROR_PLUGIN_LOAD_FAILED;
    }
    load_guard.vtable = vt;
    FailedLoadCleanup failed_cleanup(load_guard, vt);
    if (vt->metadata.name == nullptr) {
        RAC_LOG_ERROR(LOG_CAT,
                      "rac_registry_load_plugin('%s'): entry '%s' returned an unnamed vtable",
                      path, sym.c_str());
        rac_registry_record_plugin_unavailable(blame.c_str(), path, RAC_ERROR_PLUGIN_LOAD_FAILED);
        return RAC_ERROR_PLUGIN_LOAD_FAILED;
    }

    // Copy before publishing: a concurrent unload may unmap vt on success.
    const std::string name(vt->metadata.name);
    /* The named entry point must return a caller-owned copy that outlives the
     * plugin mapping. Allocate it BEFORE registration publishes the entry so an
     * allocation failure cannot turn an already-successful load into a failure
     * the caller cannot retry safely. */
    std::unique_ptr<char, decltype(&rac_free)> name_copy(nullptr, &rac_free);
    if (out_name != nullptr) {
        name_copy.reset(rac_strdup(name.c_str()));
        if (name_copy == nullptr) {
            RAC_LOG_ERROR(LOG_CAT, "rac_registry_load_plugin('%s'): out of memory copying name",
                          path);
            /* A repeat load returns the already-registered vtable. Do not
             * detach its manifest or put the serving backend on the
             * unavailability ledger just because the caller's name copy could
             * not be allocated. A fresh unpublished load still balances its
             * entry side effect via the pending-load cleanup. */
            if (failed_cleanup.finish() == RAC_TRUE) {
                rac_registry_record_plugin_unavailable(name.c_str(), path, RAC_ERROR_OUT_OF_MEMORY);
            }
            return RAC_ERROR_OUT_OF_MEMORY;
        }
    }

    void* prior = nullptr;
    /* Registry centralizes ABI + capability + dedup checks. The single log
     * line on ABI mismatch is emitted from there (see
     * rac_plugin_registry.cpp). We do NOT (void)-cast the result here. */
    rac_result_t rc = rac_plugin_registry_register_dynamic(vt, guard.h, &prior);
    if (rc != RAC_SUCCESS) {
        if (!rac_plugin_registration_succeeded(rc)) {
            RAC_LOG_ERROR(LOG_CAT,
                          "rac_registry_load_plugin('%s'): rac_plugin_register('%s') -> %d", path,
                          vt->metadata.name, static_cast<int>(rc));
        }
        /* Only the last in-flight load for this handle may discard a pending
         * manifest and balance the entry side effect, and only if the vtable
         * was never published or leased. */
        const rac_bool_t last_load = failed_cleanup.finish();
        /* The registry recorded the reason under the vtable's own name; add
         * the path, which only the loader knows and which is what makes a
         * "wrong/stale library staged" diagnosis possible. */
        if (!rac_plugin_registration_succeeded(rc)) {
            if (last_load == RAC_TRUE) {
                rac_registry_record_plugin_unavailable(vt->metadata.name, path, rc);
            }
            return rc;
        }
        /* DUPLICATE/BUSY/MODULE_ALREADY_REGISTERED: an entry with this key is
         * already registered. Keep it, discard the redundant mapping (DlGuard)
         * and hand the caller the key it already serves. */
        if (out_name != nullptr) {
            *out_name = name_copy.release();
        }
        return rc;
    }

    // Registration already transferred ownership under the registry lock.
    // Do not touch vt again: unload may have removed and unmapped it meanwhile.
    (void)guard.release();
    failed_cleanup.disarm();
    // The replaced mapping stayed alive through its final on_unload callback.
    // Same-path dlopen returns the same handle with an extra reference, which
    // still needs this balancing close.
    if (prior != nullptr) {
        rac_dl_close(static_cast<rac_lib_handle_t>(prior));
    }
    (void)load_guard.finish();
    if (out_name != nullptr) {
        *out_name = name_copy.release();
    }
    RAC_LOG_DEBUG(LOG_CAT, "rac_registry_load_plugin('%s'): registered '%s' from '%s'", path,
                  name.c_str(), sym.c_str());
    return RAC_SUCCESS;
}

#endif /* RAC_PLUGIN_MODE_STATIC */

static rac_result_t load_plugin(const char* path, char** out_name) {
    try {
        return load_plugin_impl(path, out_name);
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

rac_result_t rac_registry_load_plugin(const char* path) {
    /* Raw contract: DUPLICATE/BUSY stay visible to low-level callers. Use
     * rac_registry_load_plugin_named() for the SDK-facing normalized result. */
    return load_plugin(path, nullptr);
}

rac_result_t rac_registry_load_plugin_named(const char* path, char** out_name) {
    rac_result_t rc = load_plugin(path, out_name);
    if (rac_plugin_registration_succeeded(rc)) {
        return RAC_SUCCESS;
    }
    if (out_name != nullptr && *out_name != nullptr) {
        rac_free(*out_name);
        *out_name = nullptr;
    }
    return rc;
}

rac_result_t rac_registry_load_plugins(const char* const* paths, size_t count, size_t* out_loaded) {
    if (out_loaded != nullptr)
        *out_loaded = 0;
    if (count == 0)
        return RAC_SUCCESS;
    if (paths == nullptr)
        return RAC_ERROR_NULL_POINTER;

    size_t loaded = 0;
    for (size_t i = 0; i < count; ++i) {
        const char* path = paths[i];
        if (path == nullptr || path[0] == '\0')
            continue;
        rac_result_t rc = rac_registry_load_plugin(path);
        /* DUPLICATE/BUSY mean a plugin is already serving — the host
         * pre-loaded it, or initialize() is replaying the same env list. The
         * caller asked for it to be available and it is. */
        if (rac_plugin_registration_succeeded(rc)) {
            ++loaded;
            continue;
        }
        /* Deliberately NOT a return. One backend that will not load is a
         * degraded SDK, not a dead one; the remaining paths still get their
         * chance and the failure is already in the ledger. */
        RAC_LOG_WARNING(LOG_CAT,
                        "rac_registry_load_plugins: '%s' failed (%d) — continuing with the rest",
                        path, static_cast<int>(rc));
    }
    if (out_loaded != nullptr)
        *out_loaded = loaded;
    return RAC_SUCCESS;
}

rac_result_t rac_registry_unload_plugin(const char* name) {
    if (name == nullptr)
        return RAC_ERROR_NULL_POINTER;

    void* handle = nullptr;
    // Removal and handle transfer share the registry lock. Busy model leases
    // leave both the plugin and its library mapping intact.
    rac_result_t rc = rac_plugin_registry_unregister(name, &handle);

#if !defined(RAC_PLUGIN_MODE_STATIC) || !RAC_PLUGIN_MODE_STATIC
    if (rc == RAC_SUCCESS && handle != nullptr) {
        /* The plugin is now unregistered (removed from every primitive bucket
         * under the registry lock), so no caller can obtain its vtable. Close
         * the dynamic library to unmap the plugin's code and `.rodata`. */
        rac_dl_close(static_cast<rac_lib_handle_t>(handle));
    }
#endif

    return rc;
}

size_t rac_registry_plugin_count(void) {
    return rac_plugin_count();
}

rac_result_t rac_registry_list_plugins(const char*** out_names, size_t* out_count) {
    if (out_names == nullptr || out_count == nullptr)
        return RAC_ERROR_NULL_POINTER;
    *out_count = rac_plugin_registry_snapshot_names(out_names);
    return RAC_SUCCESS;
}

void rac_registry_free_plugin_list(const char** names, size_t count) {
    if (names == nullptr)
        return;
    for (size_t i = 0; i < count; ++i) {
        std::free(const_cast<char*>(names[i]));
    }
    std::free(static_cast<void*>(const_cast<char**>(names)));
}

}  // extern "C"

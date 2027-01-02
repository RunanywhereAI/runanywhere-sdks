/**
 * @file rac_plugin_registry.cpp
 * @brief Unified engine plugin registry — keyed by `rac_primitive_t`.
 *
 * This is the SOLE plugin registration path. The legacy
 * `service_registry.cpp` / `rac_service_register_provider()` path was
 * removed. All engine backends (llamacpp, onnx, sherpa, qhexrt,
 * coreml, platform) register via
 * `rac_plugin_register(rac_plugin_entry_<name>())`, and commons consumers
 * route through `rac_plugin_find` + `vt->ops->create`.
 */

#include "infrastructure/model_management/bundle_policy_registry_internal.h"
#include "plugin_registry_internal.h"

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <mutex>
#include <ranges>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/plugin/rac_engine_manifest.h"
#include "rac/plugin/rac_engine_vtable.h"
#include "rac/plugin/rac_plugin_entry.h"
#include "rac/plugin/rac_plugin_loader.h"
#include "rac/plugin/rac_primitive.h"

/* Portable string duplicator from src/core/rac_memory.cpp — replaces POSIX
 * `strdup` so MSVC `/W4 /WX` builds stay green and so this TU shares the
 * single OOM-tolerant allocation path used by the rest of commons. */
extern "C" char* rac_strdup(const char* str);

namespace {

constexpr const char* LOG_CAT = "PluginRegistry";

/** One entry in the primitive table. */
struct Entry {
    std::string name;                   ///< copy of metadata.name for dedup lookup
    int32_t priority;                   ///< metadata.priority at register time
    const rac_engine_vtable_t* vtable;  ///< plugin-owned .rodata pointer
};

struct AttachedManifest {
    const rac_engine_manifest_t* manifest;
    void* load_handle;
};

thread_local rac_plugin_load_context_t* current_load_context = nullptr;

struct PendingLoad {
    size_t count = 0;
    std::thread::id cleanup_owner{};
};

struct State {
    std::mutex mu;
    std::condition_variable pending_load_cv;
    /** Primitive → descending-priority list of plugins. */
    std::unordered_map<rac_primitive_t, std::vector<Entry>> by_primitive;
    /** Name → vtable, used for dedup + unregister. */
    std::unordered_map<std::string, const rac_engine_vtable_t*> by_name;
    /** Name → dlopen handle for plugins loaded via
     *  `rac_registry_load_plugin()`. Statically-registered plugins have no
     *  entry here. Populated by the loader, drained by `rac_plugin_unregister`. */
    std::unordered_map<std::string, void*> dl_handles;
    /** Manifest attached by an engine entry before the vtable is registered. */
    std::unordered_map<const rac_engine_vtable_t*, AttachedManifest> manifests_by_vtable;
    /** Accepted manifest by engine name. Values are plugin-owned .rodata. */
    std::unordered_map<std::string, const rac_engine_manifest_t*> manifests_by_name;
    std::unordered_map<const rac_engine_vtable_t*, size_t> model_leases;
    /** In-flight loader calls keyed by OS handle, so aliases of the same
     *  mapped library share ownership of its pending manifest. A zero count is
     *  a teardown barrier owned by `cleanup_owner`, held while on_unload runs
     *  for an unload or a failed load: newer loads of the mapping wait until it
     *  is released, so teardown can never release a provider they acquired. A
     *  same-thread reentrant load is refused instead of waiting on itself. */
    std::unordered_map<void*, PendingLoad> pending_loads;
};

State& state() {
    // Meyers singleton; thread-safe initialization since C++11.
    static State s;
    return s;
}

/** Which primitive slots (in declaration order) the vtable fills.
 *  Generated from RAC_PRIMITIVE_TABLE (rac_engine_vtable.h) — the single
 *  source of truth for the primitive↔slot mapping. The retired wire value 6 is
 *  absent from the table, so it is never reported as served; the revived
 *  RERANK (wire value 11) is a live table row. */
void each_served_primitive(const rac_engine_vtable_t* v,
                           const std::function<void(rac_primitive_t)>& fn) {
#define X(ENUM, FIELD, NAME) \
    if (v->FIELD)            \
        fn(ENUM);
    RAC_PRIMITIVE_TABLE(X)
#undef X
}

/** Insert `e` into `bucket` preserving descending priority. */
void insert_by_priority(std::vector<Entry>& bucket, Entry e) {
    auto pos = std::ranges::lower_bound(
        bucket, e, [](const Entry& a, const Entry& b) { return a.priority > b.priority; });
    bucket.insert(pos, std::move(e));
}

template <typename T>
bool arrays_equal(const T* lhs, size_t lhs_count, const T* rhs, size_t rhs_count) {
    if (lhs_count != rhs_count)
        return false;
    if (lhs_count == 0)
        return true;
    if (lhs == nullptr || rhs == nullptr)
        return false;
    for (size_t i = 0; i < lhs_count; ++i) {
        if (lhs[i] != rhs[i])
            return false;
    }
    return true;
}

bool strings_equal(const char* lhs, const char* rhs) {
    if (lhs == nullptr && rhs == nullptr)
        return true;
    if (lhs == nullptr || rhs == nullptr)
        return false;
    return std::strcmp(lhs, rhs) == 0;
}

bool manifest_declares_primitive(const rac_engine_manifest_t* manifest, rac_primitive_t primitive) {
    if (manifest == nullptr || manifest->primitives == nullptr)
        return false;
    for (size_t i = 0; i < manifest->primitives_count; ++i) {
        if (manifest->primitives[i] == primitive)
            return true;
    }
    return false;
}

bool valid_manifest_availability(rac_engine_availability_t availability) {
    return availability == RAC_ENGINE_AVAILABILITY_PUBLIC ||
           availability == RAC_ENGINE_AVAILABILITY_PRIVATE;
}

const rac_engine_manifest_t* attached_manifest_locked(const State& s,
                                                      const rac_engine_vtable_t* vtable) {
    auto it = s.manifests_by_vtable.find(vtable);
    return it == s.manifests_by_vtable.end() ? nullptr : it->second.manifest;
}

bool published_or_leased_locked(const State& s, const rac_engine_vtable_t* vtable) {
    return s.model_leases.contains(vtable) ||
           std::ranges::any_of(s.by_name,
                               [vtable](const auto& entry) { return entry.second == vtable; });
}

/* Drop an unpublished pending attachment. An attachment shared with an active
 * (published or leased) vtable is preserved so a rejected reload of the same
 * library cannot erase the active plugin's manifest state. */
void detach_pending_manifest(const rac_engine_vtable_t* vtable) {
    auto& s = state();
    std::lock_guard<std::mutex> lock(s.mu);
    if (!published_or_leased_locked(s, vtable)) {
        s.manifests_by_vtable.erase(vtable);
    }
}

/** Erase `name` from every `by_primitive` bucket. Caller must hold `s.mu`. */
void erase_from_buckets_locked(State& s, const std::string& name) {
    for (auto& kv : s.by_primitive) {
        auto& vec = kv.second;
        const auto removed =
            std::ranges::remove_if(vec, [&](const Entry& e) { return e.name == name; });
        vec.erase(removed.begin(), removed.end());
    }
}

/** Pop the dl_handle (if any) associated with `name` from `s.dl_handles`.
 *  Caller must hold `s.mu`. Returns the popped handle or `nullptr`. */
void* take_dl_handle_locked(State& s, const std::string& name) {
    auto it = s.dl_handles.find(name);
    if (it == s.dl_handles.end()) {
        return nullptr;
    }
    void* handle = it->second;
    s.dl_handles.erase(it);
    return handle;
}

/** Releases the teardown barrier on `handle`, if one was reserved, on scope exit. */
struct LoadBarrierRelease {
    void* handle = nullptr;
    LoadBarrierRelease() = default;
    ~LoadBarrierRelease() { rac_plugin_registry_release_load_barrier(handle); }
    LoadBarrierRelease(const LoadBarrierRelease&) = delete;
    LoadBarrierRelease& operator=(const LoadBarrierRelease&) = delete;
};

}  // namespace

// =============================================================================
// Public ABI
// =============================================================================

extern "C" {

rac_result_t rac_plugin_registry_acquire(const rac_engine_vtable_t* vtable,
                                         const rac_engine_manifest_t** out_manifest) noexcept {
    if (!vtable || !out_manifest) {
        return RAC_ERROR_NULL_POINTER;
    }
    *out_manifest = nullptr;
    try {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        const auto accepted = std::ranges::find_if(
            s.by_name, [vtable](const auto& entry) { return entry.second == vtable; });
        if (accepted == s.by_name.end()) {
            return RAC_ERROR_BACKEND_NOT_READY;
        }
        ++s.model_leases[vtable];
        const auto manifest = s.manifests_by_name.find(accepted->first);
        *out_manifest = manifest == s.manifests_by_name.end() ? nullptr : manifest->second;
        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

rac_result_t rac_plugin_registry_begin_load(rac_plugin_load_context_t* context) noexcept {
    if (context == nullptr || context->handle == nullptr) {
        return RAC_ERROR_NULL_POINTER;
    }
    try {
        auto& s = state();
        std::unique_lock<std::mutex> lock(s.mu);
        const std::thread::id self = std::this_thread::get_id();
        s.pending_load_cv.wait(lock, [&s, handle = context->handle, self] {
            const auto inflight = s.pending_loads.find(handle);
            return inflight == s.pending_loads.end() || inflight->second.count != 0 ||
                   inflight->second.cleanup_owner == self;
        });
        const auto inflight = s.pending_loads.find(context->handle);
        if (inflight != s.pending_loads.end() && inflight->second.count == 0) {
            /* on_unload re-entered the loader for its own mapping: waiting
             * would deadlock on cleanup that cannot finish until it returns. */
            return RAC_ERROR_PLUGIN_LOAD_FAILED;
        }
        ++s.pending_loads[context->handle].count;
        context->previous = current_load_context;
        current_load_context = context;
        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

const rac_plugin_load_context_t* rac_plugin_registry_current_load(void) noexcept {
    return current_load_context;
}

namespace {

rac_bool_t finish_load_impl(rac_plugin_load_context_t* context,
                            const rac_engine_vtable_t* vtable,
                            bool hold_failed_cleanup) noexcept {
    if (context == nullptr || current_load_context != context) {
        return RAC_FALSE;
    }
    current_load_context = context->previous;
    try {
        auto& s = state();
        {
            std::lock_guard<std::mutex> lock(s.mu);

            rac::infra::bundle_policy::end_load(context);

            const auto inflight = s.pending_loads.find(context->handle);
            if (inflight == s.pending_loads.end() || inflight->second.count == 0) {
                return RAC_FALSE;
            }
            if (inflight->second.count > 1) {
                --inflight->second.count;
                return RAC_FALSE;
            }

            /* Attachment records its owner before entry returns. Only compare
             * host-owned keys here: a successful publication may already have
             * transferred and closed the library through a concurrent unload. */
            for (auto pending = s.manifests_by_vtable.begin();
                 pending != s.manifests_by_vtable.end();) {
                if (pending->second.load_handle == context->handle &&
                    !published_or_leased_locked(s, pending->first)) {
                    pending = s.manifests_by_vtable.erase(pending);
                } else {
                    ++pending;
                }
            }
            const bool unpublished =
                vtable != nullptr && !published_or_leased_locked(s, vtable);
            if (hold_failed_cleanup && unpublished) {
                /* Keep a zero-count barrier until rollback cleanup finishes.
                 * A newer load of this mapping waits in begin_load, so cleanup
                 * cannot release a provider the newer load just acquired.
                 * Track the owner so a same-thread reentrant load is refused
                 * instead of waiting on its own cleanup. */
                inflight->second.count = 0;
                inflight->second.cleanup_owner = std::this_thread::get_id();
                return RAC_TRUE;
            }
            s.pending_loads.erase(inflight);
            return vtable == nullptr || !published_or_leased_locked(s, vtable) ? RAC_TRUE
                                                                               : RAC_FALSE;
        }
    } catch (...) {
        return RAC_FALSE;
    }
}

}  // namespace

rac_bool_t rac_plugin_registry_finish_load(rac_plugin_load_context_t* context,
                                           const rac_engine_vtable_t* vtable) noexcept {
    return finish_load_impl(context, vtable, false);
}

rac_bool_t rac_plugin_registry_finish_failed_load(rac_plugin_load_context_t* context,
                                                  const rac_engine_vtable_t* vtable) noexcept {
    return finish_load_impl(context, vtable, true);
}

void rac_plugin_registry_release_load_barrier(void* handle) noexcept {
    if (handle == nullptr) {
        return;
    }
    try {
        auto& s = state();
        {
            std::lock_guard<std::mutex> lock(s.mu);
            const auto inflight = s.pending_loads.find(handle);
            if (inflight != s.pending_loads.end() && inflight->second.count == 0) {
                s.pending_loads.erase(inflight);
            }
        }
        s.pending_load_cv.notify_all();
    } catch (...) {
    }
}

void rac_plugin_registry_release(const rac_engine_vtable_t* vtable) noexcept {
    try {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        auto it = s.model_leases.find(vtable);
        if (it != s.model_leases.end() && --it->second == 0) {
            s.model_leases.erase(it);
        }
    } catch (...) {}
}

const char* rac_engine_availability_name(rac_engine_availability_t availability) {
    switch (availability) {
        case RAC_ENGINE_AVAILABILITY_PUBLIC:
            return "public";
        case RAC_ENGINE_AVAILABILITY_PRIVATE:
            return "private";
        case RAC_ENGINE_AVAILABILITY_UNSPECIFIED:
            return "unspecified";
        default:
            return "unknown";
    }
}

rac_result_t rac_engine_manifest_validate_vtable(const rac_engine_manifest_t* manifest,
                                                 const rac_engine_vtable_t* vtable) {
    if (manifest == nullptr || vtable == nullptr) {
        return RAC_ERROR_NULL_POINTER;
    }
    if (manifest->name == nullptr || manifest->package_owner == nullptr ||
        manifest->package_name == nullptr || vtable->metadata.name == nullptr) {
        return RAC_ERROR_INVALID_PARAMETER;
    }
    if (!valid_manifest_availability(manifest->availability)) {
        return RAC_ERROR_INVALID_PARAMETER;
    }
    if (vtable->metadata.abi_version != RAC_PLUGIN_API_VERSION) {
        return RAC_ERROR_ABI_VERSION_MISMATCH;
    }
    if (!strings_equal(manifest->name, vtable->metadata.name) ||
        !strings_equal(manifest->display_name, vtable->metadata.display_name) ||
        !strings_equal(manifest->version, vtable->metadata.engine_version) ||
        manifest->priority != vtable->metadata.priority ||
        manifest->capability_flags != vtable->metadata.capability_flags) {
        return RAC_ERROR_INVALID_PARAMETER;
    }
    if ((manifest->primitives_count > 0 && manifest->primitives == nullptr) ||
        (manifest->runtimes_count > 0 && manifest->runtimes == nullptr) ||
        (manifest->formats_count > 0 && manifest->formats == nullptr)) {
        return RAC_ERROR_INVALID_PARAMETER;
    }
    if (!arrays_equal(manifest->runtimes, manifest->runtimes_count, vtable->metadata.runtimes,
                      vtable->metadata.runtimes_count) ||
        !arrays_equal(manifest->formats, manifest->formats_count, vtable->metadata.formats,
                      vtable->metadata.formats_count)) {
        return RAC_ERROR_INVALID_PARAMETER;
    }

    /* A declared manifest primitive is valid iff it is a live routable
     * primitive (a RAC_PRIMITIVE_TABLE row) whose vtable slot is non-null.
     * `rac_engine_vtable_slot` returns NULL for everything absent from the
     * table — the reserved slots, UNSPECIFIED, the retired wire value 6, and
     * out-of-range values — so this single check also rejects them, with no
     * magic range bound to keep in sync. */
    for (size_t i = 0; i < manifest->primitives_count; ++i) {
        rac_primitive_t primitive = manifest->primitives[i];
        if (rac_engine_vtable_slot(vtable, primitive) == nullptr) {
            return RAC_ERROR_INVALID_PARAMETER;
        }
    }

    /* Every non-null routable slot the vtable fills must be declared in the
     * manifest. Iterate the table directly so reserved slots are excluded by
     * construction. */
#define X(ENUM, FIELD, NAME)                               \
    if (rac_engine_vtable_slot(vtable, ENUM) != nullptr && \
        !manifest_declares_primitive(manifest, ENUM)) {    \
        return RAC_ERROR_INVALID_PARAMETER;                \
    }
    RAC_PRIMITIVE_TABLE(X)
#undef X

    return RAC_SUCCESS;
}

rac_result_t rac_engine_manifest_attach_vtable(const rac_engine_manifest_t* manifest,
                                               const rac_engine_vtable_t* vtable) noexcept {
    /* C ABI boundary: noexcept. unordered_map::operator[] can throw
     * std::bad_alloc on bucket resize under memory pressure. */
    try {
        rac_result_t rc = rac_engine_manifest_validate_vtable(manifest, vtable);
        if (rc != RAC_SUCCESS)
            return rc;

        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        s.manifests_by_vtable[vtable] = AttachedManifest{
            manifest, current_load_context != nullptr ? current_load_context->handle : nullptr};
        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

rac_result_t rac_engine_manifest_detach_vtable(const rac_engine_vtable_t* vtable) noexcept {
    /* C ABI boundary: noexcept. */
    try {
        if (vtable == nullptr)
            return RAC_ERROR_NULL_POINTER;

        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        const rac_engine_manifest_t* manifest = nullptr;
        if (s.model_leases.contains(vtable)) {
            return RAC_ERROR_PLUGIN_BUSY;
        }
        auto it = s.manifests_by_vtable.find(vtable);
        if (it != s.manifests_by_vtable.end()) {
            manifest = it->second.manifest;
            s.manifests_by_vtable.erase(it);
        }
        if (manifest != nullptr && vtable->metadata.name != nullptr) {
            auto accepted = s.manifests_by_name.find(vtable->metadata.name);
            if (accepted != s.manifests_by_name.end() && accepted->second == manifest) {
                s.manifests_by_name.erase(accepted);
            }
        }
        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

const rac_engine_manifest_t* rac_engine_manifest_find(const char* name) noexcept {
    /* C ABI boundary: noexcept. */
    try {
        if (name == nullptr)
            return nullptr;
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        auto it = s.manifests_by_name.find(name);
        return it == s.manifests_by_name.end() ? nullptr : it->second;
    } catch (...) {
        return nullptr;
    }
}

size_t rac_engine_manifest_count(void) noexcept {
    /* C ABI boundary: noexcept. */
    try {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        return s.manifests_by_name.size();
    } catch (...) {
        return 0;
    }
}

/**
 * register_plugin: admit a plugin into the engine registry.
 *
 * Admits `vtable` under `vtable->metadata.name`. Refusal results: NULL/invalid
 * input, ABI mismatch, failed capability_check or manifest validation, an incoming
 * plugin with lower priority than the same-name active plugin
 * (RAC_ERROR_PLUGIN_DUPLICATE), or a same-name plugin still
 * serving a leased model (RAC_ERROR_PLUGIN_BUSY) — the busy path also removes
 * the pending manifest of a genuinely-new replacement while leaving the active
 * plugin's own manifest intact. An incoming plugin with equal or higher priority
 * replaces the idle existing plugin. On success, dynamic registration returns the
 * previous OS handle (if any) through `out_previous_handle` for the loader to close
 * after the unload callback. Static registration has no output handle.
 *
 * C ABI boundary: noexcept. Propagating a C++ exception past this
 * boundary is undefined behavior per ISO C++ [except.handle]/9 — every
 * SDK (Swift, Kotlin/JNI, Dart/FFI, NitroModules, WASM) calls this from
 * a non-C++ stack unwinder. std::string / std::unordered_map /
 * std::vector ops below can throw std::bad_alloc, and the third-party
 * `capability_check` callback can throw anything; both are coerced to
 * structured rac_result_t error codes.
 */
static rac_result_t register_plugin(const rac_engine_vtable_t* vtable, void* dl_handle,
                                    void** out_previous_handle) noexcept {
    try {
        if (vtable == nullptr) {
            RAC_LOG_ERROR(LOG_CAT, "rac_plugin_register: NULL vtable");
            return RAC_ERROR_NULL_POINTER;
        }
        if (vtable->metadata.name == nullptr) {
            RAC_LOG_ERROR(LOG_CAT, "rac_plugin_register: metadata.name is NULL");
            return RAC_ERROR_INVALID_PARAMETER;
        }
        if (vtable->metadata.abi_version != RAC_PLUGIN_API_VERSION) {
            RAC_LOG_ERROR(LOG_CAT, "rac_plugin_register: '%s' ABI mismatch (plugin=%u host=%u)",
                          vtable->metadata.name, vtable->metadata.abi_version,
                          RAC_PLUGIN_API_VERSION);
            rac_registry_record_plugin_unavailable(vtable->metadata.name, nullptr,
                                                   RAC_ERROR_ABI_VERSION_MISMATCH);
            return RAC_ERROR_ABI_VERSION_MISMATCH;
        }

        if (vtable->capability_check != nullptr) {
            /* Third-party callback. A throw here would corrupt the JVM /
             * Hermes / Dart exception state and crash the host SDK at
             * registration time; coerce to a load failure instead. */
            rac_result_t cap;
            try {
                cap = vtable->capability_check();
            } catch (...) {
                RAC_LOG_ERROR(LOG_CAT,
                              "rac_plugin_register: '%s' capability_check threw — refusing load",
                              vtable->metadata.name);
                detach_pending_manifest(vtable);
                rac_registry_record_plugin_unavailable(vtable->metadata.name, nullptr,
                                                       RAC_ERROR_PLUGIN_LOAD_FAILED);
                return RAC_ERROR_PLUGIN_LOAD_FAILED;
            }
            if (cap != RAC_SUCCESS) {
                RAC_LOG_DEBUG(
                    LOG_CAT,
                    "rac_plugin_register: '%s' capability_check rejected (%d) — not loading",
                    vtable->metadata.name, (int)cap);
                // Return the registry-level code; capability_check's raw status
                // is visible in the log above for debugging.
                detach_pending_manifest(vtable);
                // A declined capability_check is the single most common way a
                // backend goes missing (a stub build, unsupported hardware).
                // Record it so the host can report WHICH backend is degraded
                // instead of only observing that a feature does not work.
                rac_registry_record_plugin_unavailable(vtable->metadata.name, nullptr,
                                                       RAC_ERROR_CAPABILITY_UNSUPPORTED);
                return RAC_ERROR_CAPABILITY_UNSUPPORTED;
            }
        }

        auto& s = state();
        // A concurrent unload may unmap the newly published vtable after the
        // registry lock is released. Keep all subsequent diagnostics host-owned.
        const std::string name(vtable->metadata.name);

        /* Eviction + manifest lookup + manifest validate + insertion are a
         * SINGLE critical section, mirroring rac_runtime_registry.cpp lines
         * 264-322. Doing the attached-manifest lookup under one lock and
         * the validate() call under another previously created a TOCTOU
         * window in which a concurrent rac_engine_manifest_detach_vtable
         * could invalidate the accepted manifest. validate() is pure (no
         * I/O, no callbacks) so holding the lock across it is safe. */
        const rac_engine_vtable_t* evicted_vtable = nullptr;

        {
            std::lock_guard<std::mutex> lock(s.mu);

            const rac_engine_manifest_t* manifest = attached_manifest_locked(s, vtable);
            if (manifest != nullptr) {
                rac_result_t manifest_rc = rac_engine_manifest_validate_vtable(manifest, vtable);
                if (manifest_rc != RAC_SUCCESS) {
                    RAC_LOG_ERROR(LOG_CAT,
                                  "rac_plugin_register: '%s' manifest validation failed (%d)",
                                  vtable->metadata.name, (int)manifest_rc);
                    if (!published_or_leased_locked(s, vtable)) {
                        s.manifests_by_vtable.erase(vtable);
                    }
                    rac_registry_record_plugin_unavailable(vtable->metadata.name, nullptr,
                                                           manifest_rc);
                    return manifest_rc;
                }
            }

            auto dup = s.by_name.find(name);
            const bool replacing_existing = dup != s.by_name.end();
            if (replacing_existing) {
                if (s.model_leases.contains(dup->second)) {
                    // An identical vtable is still the active plugin, not a pending replacement.
                    if (vtable != dup->second) {
                        s.manifests_by_vtable.erase(vtable);
                    }
                    return RAC_ERROR_PLUGIN_BUSY;
                }
                // Duplicate by name: replace only if incoming priority >= existing.
                int32_t existing_prio = dup->second->metadata.priority;
                if (vtable->metadata.priority < existing_prio) {
                    RAC_LOG_DEBUG(LOG_CAT,
                                  "rac_plugin_register: '%s' rejected (priority %d < existing %d)",
                                  name.c_str(), (int)vtable->metadata.priority, (int)existing_prio);
                    s.manifests_by_vtable.erase(vtable);
                    return RAC_ERROR_PLUGIN_DUPLICATE;
                }
            }

            /* Prepare every allocation before publishing anything, so a
             * bad_alloc cannot leave a half-registered vtable whose library
             * the loader will unload. All of these may throw while the
             * registry still has no entry for the incoming vtable. */
            struct PreparedEntry {
                rac_primitive_t primitive;
                Entry entry;
            };
            std::vector<PreparedEntry> prepared;
            prepared.reserve(16);
            each_served_primitive(vtable, [&](rac_primitive_t p) {
                prepared.push_back(PreparedEntry{
                    p,
                    Entry{.name = name, .priority = vtable->metadata.priority, .vtable = vtable}});
            });
            for (auto& item : prepared) {
                auto& bucket = s.by_primitive[item.primitive];
                bucket.reserve(bucket.size() + 1);
            }
            if (!replacing_existing) {
                s.by_name.reserve(s.by_name.size() + 1);
            }
            s.manifests_by_name.reserve(s.manifests_by_name.size() + 1);

            bool manifest_entry_inserted = false;
            auto manifest_entry = s.manifests_by_name.end();
            bool dl_entry_inserted = false;
            auto dl_entry = s.dl_handles.end();
            try {
                if (manifest != nullptr) {
                    auto [it, inserted] = s.manifests_by_name.try_emplace(name, nullptr);
                    manifest_entry = it;
                    manifest_entry_inserted = inserted;
                }
                if (dl_handle) {
                    auto [it, inserted] = s.dl_handles.try_emplace(name, nullptr);
                    dl_entry = it;
                    dl_entry_inserted = inserted;
                }
                if (!replacing_existing) {
                    (void)s.by_name.try_emplace(name, vtable);
                }
            } catch (...) {
                if (manifest_entry_inserted) {
                    s.manifests_by_name.erase(manifest_entry);
                }
                if (dl_entry_inserted) {
                    s.dl_handles.erase(dl_entry);
                }
                throw;
            }

            if (replacing_existing) {
                // Steal the evicted vtable into a local so `on_unload` runs
                // AFTER the lock is released: the evicted plugin's teardown
                // is then free to call back into rac_plugin_find /
                // rac_plugin_count without self-deadlock, AND engine-global
                // resources owned by the previous instance finally get
                // their teardown notification (no more silent leak on
                // duplicate-replace). Dynamic registration returns the old OS
                // handle to the loader, keeping this callback mapped until it
                // completes, including when a concurrent unload removes the
                // newly published plugin.
                evicted_vtable = dup->second;
                // A same-library reload shares the incoming vtable pointer;
                // keep its attachment rather than erasing the active one.
                if (evicted_vtable != vtable) {
                    s.manifests_by_vtable.erase(evicted_vtable);
                }
                erase_from_buckets_locked(s, name);
                s.by_name[name] = vtable;
            }

            if (manifest != nullptr) {
                manifest_entry->second = manifest;
            } else if (replacing_existing) {
                s.manifests_by_name.erase(name);
            }

            for (auto& item : prepared) {
                insert_by_priority(s.by_primitive[item.primitive], std::move(item.entry));
            }

            if (dl_handle) {
                *out_previous_handle = dl_entry->second;
                dl_entry->second = dl_handle;
                if (current_load_context != nullptr) {
                    rac::infra::bundle_policy::accept_load(current_load_context);
                }
                if (*out_previous_handle != nullptr && *out_previous_handle != dl_handle) {
                    rac::infra::bundle_policy::forget_library(*out_previous_handle);
                }
            } else if (evicted_vtable != nullptr && evicted_vtable != vtable) {
                // A static engine replaces a loaded plugin, whose library stays mapped.
                if (const auto owner = s.dl_handles.find(name); owner != s.dl_handles.end()) {
                    rac::infra::bundle_policy::forget_library(owner->second);
                }
            }

            RAC_LOG_DEBUG(LOG_CAT, "rac_plugin_register: '%s' ok", name.c_str());
        }

        // Lock released. This name is serving now, so any earlier failure of
        // the same backend (a stale plugin path retried with a good one, a
        // capability_check that declined before the hardware was ready) must
        // stop being reported as unavailable.
        rac_plugin_availability_forget(name.c_str());

        // Tear down the evicted entry (only if we replaced one). An accepted
        // same-library reload reuses the same vtable pointer and module, so its
        // shared provider must stay active until the final unload. The evicted
        // vtable is no longer reachable from the registry so on_unload races
        // with nothing.
        if (evicted_vtable != nullptr && evicted_vtable != vtable &&
            evicted_vtable->on_unload != nullptr) {
            try {
                evicted_vtable->on_unload();
            } catch (...) {
                RAC_LOG_ERROR(LOG_CAT, "rac_plugin_register: evicted '%s' on_unload threw",
                              name.c_str());
            }
        }

        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        RAC_LOG_ERROR(LOG_CAT, "rac_plugin_register: out of memory");
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        RAC_LOG_ERROR(LOG_CAT, "rac_plugin_register: unexpected exception");
        return RAC_ERROR_INTERNAL;
    }
}

rac_result_t rac_plugin_register(const rac_engine_vtable_t* vtable) noexcept {
    return register_plugin(vtable, nullptr, nullptr);
}

rac_result_t rac_plugin_registry_register_dynamic(const rac_engine_vtable_t* vtable, void* handle,
                                                  void** out_previous_handle) noexcept {
    if (!handle || !out_previous_handle) {
        return RAC_ERROR_NULL_POINTER;
    }
    *out_previous_handle = nullptr;
    return register_plugin(vtable, handle, out_previous_handle);
}

rac_result_t rac_plugin_unregister(const char* name) noexcept {
    return rac_plugin_registry_unregister(name, nullptr);
}

rac_result_t rac_plugin_registry_unregister(const char* name, void** out_dl_handle) noexcept {
    /* C ABI boundary: noexcept. std::string / unordered_map ops may throw
     * std::bad_alloc, and the plugin-supplied `on_unload` is third-party
     * code that may also throw. */
    try {
        if (out_dl_handle) {
            *out_dl_handle = nullptr;
        }
        if (name == nullptr) {
            return RAC_ERROR_NULL_POINTER;
        }

        auto& s = state();

        /* Take the entry under the lock, then release BEFORE calling
         * on_unload so the unloading plugin can re-enter the public
         * registry surface (rac_plugin_find / rac_plugin_count) without
         * self-deadlocking. Mirrors rac_runtime_registry.cpp:343-356.
         *
         * Also drains `dl_handles`, honouring the contract documented in
         * plugin_registry_internal.h ("drained by rac_plugin_unregister").
         * The loader receives the handle through out_dl_handle in the same
         * critical section that removes the idle plugin. Busy model leases
         * leave both entries intact. For direct callers that bypass the loader (tests, future
         * Kotlin/Swift hot-swap helpers) draining here prevents the stale
         * `void*` from haunting a later same-name reload via
         * `rac_registry_load_plugin` → `take_dl_handle` → dlclose-on-
         * unmapped-handle → SIGSEGV. The registry has no dlclose hook so
         * the OS mapping is leaked in that direct-caller case; we log a
         * warning so the inconsistency is observable. */
        const rac_engine_vtable_t* v = nullptr;
        void* stale_dl_handle = nullptr;
        std::string key(name);
        LoadBarrierRelease barrier;  // declared before the lock: releasing takes it

        {
            std::lock_guard<std::mutex> lock(s.mu);

            auto it = s.by_name.find(key);
            if (it == s.by_name.end()) {
                return RAC_ERROR_NOT_FOUND;
            }
            v = it->second;
            if (s.model_leases.contains(v)) {
                return RAC_ERROR_PLUGIN_BUSY;
            }
            if (const auto dl = s.dl_handles.find(key); dl != s.dl_handles.end()) {
                /* An in-flight load may already have run entry(), which relies on
                 * what on_unload tears down. Otherwise hold new loads of this
                 * library until on_unload returns. Reserved before any removal,
                 * so an allocation failure leaves the plugin registered. */
                if (s.pending_loads.contains(dl->second)) {
                    return RAC_ERROR_PLUGIN_BUSY;
                }
                s.pending_loads.emplace(
                    dl->second,
                    PendingLoad{.count = 0, .cleanup_owner = std::this_thread::get_id()});
                barrier.handle = dl->second;
            }
            stale_dl_handle = take_dl_handle_locked(s, key);
            if (stale_dl_handle != nullptr) {
                rac::infra::bundle_policy::forget_library(stale_dl_handle);
            }

            s.by_name.erase(it);
            s.manifests_by_name.erase(key);
            s.manifests_by_vtable.erase(v);
            erase_from_buckets_locked(s, key);
        }

        if (v != nullptr && v->on_unload != nullptr) {
            try {
                v->on_unload();
            } catch (...) {
                RAC_LOG_ERROR(LOG_CAT, "rac_plugin_unregister: '%s' on_unload threw", name);
            }
        }
        if (out_dl_handle != nullptr) {
            *out_dl_handle = stale_dl_handle;
        } else if (stale_dl_handle != nullptr) {
            RAC_LOG_WARNING(LOG_CAT,
                            "rac_plugin_unregister: '%s' had a tracked dlopen handle but the "
                            "caller bypassed rac_registry_unload_plugin; OS handle leaked.",
                            name);
        }

        RAC_LOG_DEBUG(LOG_CAT, "rac_plugin_unregister: '%s' ok", name);
        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

const rac_engine_vtable_t* rac_plugin_find(rac_primitive_t primitive) noexcept {
    /* C ABI boundary: noexcept. unordered_map::find can throw std::bad_alloc
     * on hash bucket resize under memory pressure; swallow and return null. */
    try {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        auto it = s.by_primitive.find(primitive);
        if (it == s.by_primitive.end() || it->second.empty()) {
            return nullptr;
        }
        // Descending priority — first is best.
        return it->second.front().vtable;
    } catch (...) {
        return nullptr;
    }
}

const rac_engine_vtable_t* rac_plugin_find_for_engine(rac_primitive_t primitive,
                                                      const char* engine_name) noexcept {
    /* C ABI boundary: noexcept. Returns the plugin registered under
     * `engine_name` IFF it serves `primitive`, else nullptr. Lets the hybrid
     * STT router pin a specific engine where priority order cannot distinguish
     * two plugins serving one primitive. */
    if (engine_name == nullptr || engine_name[0] == '\0') {
        return nullptr;
    }
    try {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        auto it = s.by_primitive.find(primitive);
        if (it == s.by_primitive.end()) {
            return nullptr;
        }
        for (const auto& entry : it->second) {
            if (entry.name == engine_name) {
                return entry.vtable;
            }
        }
        return nullptr;
    } catch (...) {
        return nullptr;
    }
}

rac_result_t rac_plugin_list(rac_primitive_t primitive, const rac_engine_vtable_t** out_plugins,
                             size_t max, size_t* out_count) noexcept {
    /* C ABI boundary: noexcept. */
    try {
        if (out_plugins == nullptr || out_count == nullptr) {
            return RAC_ERROR_NULL_POINTER;
        }
        *out_count = 0;

        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        auto it = s.by_primitive.find(primitive);
        if (it == s.by_primitive.end()) {
            return RAC_SUCCESS;
        }
        size_t n = std::min(it->second.size(), max);
        for (size_t i = 0; i < n; ++i) {
            out_plugins[i] = it->second[i].vtable;
        }
        *out_count = n;
        return RAC_SUCCESS;
    } catch (const std::bad_alloc&) {
        return RAC_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return RAC_ERROR_INTERNAL;
    }
}

size_t rac_plugin_count(void) noexcept {
    /* C ABI boundary: noexcept. */
    try {
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        return s.by_name.size();
    } catch (...) {
        return 0;
    }
}

// =============================================================================
// Internal: registry snapshots (plugin_registry_internal.h)
// =============================================================================

size_t rac_plugin_registry_snapshot_names(const char*** out_names) noexcept {
    /* C ABI boundary: noexcept. Guards against a leak on partial allocation
     * failure and against POSIX `strdup` (not MSVC-portable + silent
     * truncation on NULL slots): use the portable rac_strdup helper, roll
     * back every previously-allocated entry on any NULL return, reject sizes
     * that would overflow size_t multiplication. */
    try {
        if (out_names == nullptr)
            return 0;
        auto& s = state();
        std::lock_guard<std::mutex> lock(s.mu);
        size_t n = s.by_name.size();
        if (n == 0) {
            *out_names = nullptr;
            return 0;
        }
        // Reject sizes that would overflow the array byte count. The cap
        // matches std::malloc's untyped contract and prevents a wrap-then-
        // undersized-malloc footgun.
        if (n > SIZE_MAX / sizeof(const char*)) {
            *out_names = nullptr;
            return 0;
        }
        auto* arr = static_cast<const char**>(std::malloc(n * sizeof(const char*)));
        if (arr == nullptr) {
            *out_names = nullptr;
            return 0;
        }
        size_t i = 0;
        for (auto& kv : s.by_name) {
            char* dup = rac_strdup(kv.first.c_str());
            if (dup == nullptr) {
                // Roll back every successful dup AND the array itself; the
                // caller must be able to treat (0, nullptr) as a clean
                // failure rather than chase NULL slots in a partial array.
                for (size_t j = 0; j < i; ++j) {
                    std::free(const_cast<char*>(arr[j]));
                }
                std::free(arr);
                *out_names = nullptr;
                return 0;
            }
            arr[i++] = dup;
        }
        *out_names = arr;
        return n;
    } catch (...) {
        if (out_names != nullptr) {
            *out_names = nullptr;
        }
        return 0;
    }
}

// =============================================================================
// Helpers from rac_primitive.h / rac_engine_vtable.h
// =============================================================================

const char* rac_primitive_name(rac_primitive_t p) {
    switch (p) {
        /* Live routable primitives generated from RAC_PRIMITIVE_TABLE
         * (rac_engine_vtable.h). */
#define X(ENUM, FIELD, NAME) \
    case ENUM:               \
        return NAME;
        RAC_PRIMITIVE_TABLE(X)
#undef X
        case RAC_PRIMITIVE_UNSPECIFIED:
            return "unspecified";
        default:
            return "unknown";
    }
}

const void* rac_engine_vtable_slot(const rac_engine_vtable_t* vt, rac_primitive_t primitive) {
    if (vt == nullptr)
        return nullptr;
    /* Cases generated from RAC_PRIMITIVE_TABLE (rac_engine_vtable.h). The
     * `default` covers everything absent from the table — the retired wire
     * value 6, the reserved slots, and UNSPECIFIED — all of which are
     * non-routable and return NULL. */
    switch (primitive) {
#define X(ENUM, FIELD, NAME) \
    case ENUM:               \
        return vt->FIELD;
        RAC_PRIMITIVE_TABLE(X)
#undef X
        default:
            return nullptr;
    }
}

}  // extern "C"

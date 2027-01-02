/**
 * @file plugin_registry_internal.h
 * @brief Internal coupling between the unified plugin registry and the
 *        dynamic loader.
 *
 * The PUBLIC ABI lives in `rac/plugin/rac_plugin_loader.h`. This header is
 * intentionally not installed. The registry, loader and segmentation service
 * use it to keep library bookkeeping and model leases private to commons.
 */

#ifndef RAC_PLUGIN_REGISTRY_INTERNAL_H
#define RAC_PLUGIN_REGISTRY_INTERNAL_H

#include <stddef.h>

#include "rac/plugin/rac_engine_manifest.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Internal C ABI surface — same noexcept rationale as the public surface in
 * rac/plugin/rac_plugin_entry.h. RAC_PLUGIN_REGISTRY_NOEXCEPT expands to
 * `noexcept` under C++ and nothing under plain C. The macro may already be
 * defined by rac_plugin_entry.h; guarded so both inclusions work. */
#ifndef RAC_PLUGIN_REGISTRY_NOEXCEPT
#ifdef __cplusplus
#define RAC_PLUGIN_REGISTRY_NOEXCEPT noexcept
#else
#define RAC_PLUGIN_REGISTRY_NOEXCEPT
#endif
#endif

/**
 * Register a dynamic plugin and transfer its OS handle under the registry lock.
 * On success, the registry owns `handle` and returns the replaced handle (if any)
 * through `out_previous_handle`; the loader closes it after the unload callback.
 * On failure, the caller retains `handle` and no handle ownership is transferred.
 */
rac_result_t
rac_plugin_registry_register_dynamic(const rac_engine_vtable_t* vtable, void* handle,
                                     void** out_previous_handle) RAC_PLUGIN_REGISTRY_NOEXCEPT;

/** Atomically remove an idle plugin and return its OS handle to the loader.
 * A model lease returns RAC_ERROR_PLUGIN_BUSY without removing any state.
 */
rac_result_t rac_plugin_registry_unregister(const char* name,
                                            void** out_dl_handle) RAC_PLUGIN_REGISTRY_NOEXCEPT;

/** Pin an accepted vtable by pointer identity without dereferencing stale data.
 * The returned manifest remains valid until the matching release. */
rac_result_t rac_plugin_registry_acquire(const rac_engine_vtable_t* vtable,
                                         const rac_engine_manifest_t** out_manifest)
    RAC_PLUGIN_REGISTRY_NOEXCEPT;

/** Stack-owned context for synchronous manifest attachments during a load.
 * The previous link lets nested loads restore the outer attachment owner. */
typedef struct rac_plugin_load_context {
    void* handle;
    struct rac_plugin_load_context* previous;
} rac_plugin_load_context_t;

/** Mark an in-flight loader call before calling its entry function and make
 * `context` the current thread's attachment owner until finish_load.
 * Aliased paths share the same mapped handle. Keep `context` alive until finish.
 * While an unload or failed-load cleanup is running on_unload for the mapping,
 * other threads wait here; the thread running it is refused with
 * RAC_ERROR_PLUGIN_LOAD_FAILED instead of waiting on itself.
 * Pair a successful call with rac_plugin_registry_finish_load(); on failure,
 * close the handle without entering the plugin or finishing an untracked load. */
rac_result_t
rac_plugin_registry_begin_load(rac_plugin_load_context_t* context) RAC_PLUGIN_REGISTRY_NOEXCEPT;

/** The load whose entry runs on this thread, or null outside a load. */
const rac_plugin_load_context_t* rac_plugin_registry_current_load(void)
    RAC_PLUGIN_REGISTRY_NOEXCEPT;

/** Restore the previous attachment context and finish this load. The final
 * load for a mapping removes all of its unpublished manifests, even when an
 * entry threw before returning its vtable, and the bundle policies of a refused
 * plugin. Published/leased entries are kept.
 * Returns RAC_FALSE when another load for this mapping is still in flight or
 * `vtable` is published/leased; otherwise RAC_TRUE. Cleanup never dereferences
 * plugin memory and also runs when the last concurrent load succeeds. */
rac_bool_t
rac_plugin_registry_finish_load(rac_plugin_load_context_t* context,
                                const rac_engine_vtable_t* vtable) RAC_PLUGIN_REGISTRY_NOEXCEPT;

/**
 * Finish a failed load that may have invoked entry-side effects (such as a
 * retained runtime provider). When this is the last in-flight load for the
 * mapping and `vtable` was never published or leased, the mapping stays
 * blocked against new loads until the caller invokes
 * rac_plugin_registry_release_load_barrier() after running rollback cleanup.
 * That makes the last-load decision and rollback atomic with respect to a
 * newer load entering the same library. Other threads wait in begin_load; a
 * same-thread reentrant load for the mapping is refused with
 * RAC_ERROR_PLUGIN_LOAD_FAILED so cleanup cannot deadlock waiting on itself.
 * Returns RAC_FALSE without reserving cleanup when another load is in flight
 * or the vtable is published/leased.
 */
rac_bool_t
rac_plugin_registry_finish_failed_load(rac_plugin_load_context_t* context,
                                       const rac_engine_vtable_t* vtable)
    RAC_PLUGIN_REGISTRY_NOEXCEPT;

/** Release the teardown barrier reserved by rac_plugin_registry_finish_failed_load
 * or by rac_plugin_registry_unregister, and wake waiting loads. NULL is ignored. */
void rac_plugin_registry_release_load_barrier(void* handle) RAC_PLUGIN_REGISTRY_NOEXCEPT;
void rac_plugin_registry_release(const rac_engine_vtable_t* vtable) RAC_PLUGIN_REGISTRY_NOEXCEPT;

/**
 * Snapshot the names of every currently-registered plugin into `out_names`
 * (heap-allocated copies via the portable `rac_strdup` helper; caller frees
 * each entry with `free()` then the array with `free()`). Returns the count
 * via the function's return value. On allocator failure the function rolls
 * back every entry already duplicated, leaves `*out_names == NULL` and
 * returns 0 — the caller never sees a partial array with NULL slots.
 */
size_t rac_plugin_registry_snapshot_names(const char*** out_names) RAC_PLUGIN_REGISTRY_NOEXCEPT;

/**
 * Drop `name` from the unavailability ledger (`plugin_availability.cpp`).
 * Called by the registry the moment a plugin registers successfully, so a
 * backend that failed once and then loaded is not still reported as missing.
 *
 * The recording half of this pair is public
 * (`rac_registry_record_plugin_unavailable` in `rac/plugin/rac_plugin_loader.h`)
 * because SDKs that call `rac_backend_<x>_register()` directly need it; only
 * the clearing half is internal, since nothing outside commons can know that a
 * registration just succeeded.
 */
void rac_plugin_availability_forget(const char* name) RAC_PLUGIN_REGISTRY_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif /* RAC_PLUGIN_REGISTRY_INTERNAL_H */

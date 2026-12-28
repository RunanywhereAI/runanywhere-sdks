/**
 * @file test_plugin_loader_double_load.cpp
 * @brief Verifies double-load is idempotent (registry dedups by name; the
 *        loader's redundant dlopen is balanced by an extra dlclose so the
 *        OS reference count stays at 1 after one explicit unload).
 */

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include "../src/infrastructure/model_management/bundle_policy_registry_internal.h"
#include "../src/plugin/plugin_registry_internal.h"
#include "rac/core/rac_error.h"
#include "rac/plugin/rac_engine_manifest.h"
#include "rac/plugin/rac_plugin_entry.h"
#include "rac/plugin/rac_plugin_loader.h"
#include "rac/plugin/rac_primitive.h"

#if (!defined(RAC_PLUGIN_MODE_STATIC) || !RAC_PLUGIN_MODE_STATIC) && !defined(_WIN32)
#include <dlfcn.h>
#endif

#ifndef RAC_TEST_PLUGIN_PATH
#error "RAC_TEST_PLUGIN_PATH must be set by tests/CMakeLists.txt"
#endif

#ifndef RAC_TEST_PLUGIN_ALIAS_PATH
#error "RAC_TEST_PLUGIN_ALIAS_PATH must be set by tests/CMakeLists.txt"
#endif

#if !defined(RAC_PLUGIN_MODE_STATIC) || !RAC_PLUGIN_MODE_STATIC
static rac_bundle_policy_t coreml_policy() {
    rac_bundle_policy_t policy{};
    policy.struct_size = sizeof(policy);
    policy.framework = RAC_FRAMEWORK_COREML;
    return policy;
}

/* Registers `policy` the way a plugin entry does, for a plugin that is then refused. */
static bool refused_load(void* library, const rac_bundle_policy_t* policy) {
    rac_plugin_load_context_t context{library, nullptr};
    const bool registered = rac_plugin_registry_begin_load(&context) == RAC_SUCCESS &&
                            rac_bundle_policy_register(policy) == RAC_SUCCESS;
    (void)rac_plugin_registry_finish_load(&context, nullptr);
    return registered;
}

/* A bundle policy lives in the plugin library that registers it, so a refused
 * plugin must not leave its policy behind or lose the one that applied before. */
static bool refused_plugin_leaves_policies_alone() {
    using rac::infra::bundle_policy::find;
    const rac_bundle_policy_t plugin_policy = coreml_policy();
    const rac_bundle_policy_t host_policy = coreml_policy();
    int library = 0;

    const bool dropped = refused_load(&library, &plugin_policy) &&
                         find(RAC_FRAMEWORK_COREML) == nullptr;
    const bool restored = rac_bundle_policy_register(&host_policy) == RAC_SUCCESS &&
                          refused_load(&library, &plugin_policy) &&
                          find(RAC_FRAMEWORK_COREML) == &host_policy;
    (void)rac_bundle_policy_unregister(RAC_FRAMEWORK_COREML);

    /* A load that ends while another load of the same library is open drops its own. */
    rac_plugin_load_context_t other{&library, nullptr};
    const bool isolated = rac_plugin_registry_begin_load(&other) == RAC_SUCCESS &&
                          rac_bundle_policy_register(&host_policy) == RAC_SUCCESS &&
                          refused_load(&library, &plugin_policy);
    rac::infra::bundle_policy::accept_load(&other);
    /* A plugin that is loading cannot unregister a policy that already applies. */
    (void)rac_bundle_policy_unregister(RAC_FRAMEWORK_COREML);
    const bool own_policy = find(RAC_FRAMEWORK_COREML) == &host_policy;
    (void)rac_plugin_registry_finish_load(&other, nullptr);
    (void)rac_bundle_policy_unregister(RAC_FRAMEWORK_COREML);
    return dropped && restored && isolated && own_policy;
}

#if !defined(_WIN32)
/* The fixture runs these inside its entry() and on_unload, which fixes each
 * interleaving without relying on timing. */
namespace hooked {
rac_result_t unload_during_load = RAC_SUCCESS;
rac_result_t load_during_unload = RAC_SUCCESS;
rac_result_t other_load_result = RAC_ERROR_INTERNAL;
size_t plugins_during_unload = 1;
std::atomic<bool> unloading{false};
std::atomic<bool> entered_while_unloading{false};
std::thread other_load;

void unload_from_entry() {
    unload_during_load = rac_registry_unload_plugin("test_plugin");
}

void record_entry() {
    if (unloading) {
        entered_while_unloading = true;
    }
}

void load_from_on_unload() {
    unloading = true;
    plugins_during_unload = rac_registry_plugin_count();
    load_during_unload = rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH);
    other_load =
        std::thread([] { other_load_result = rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH); });
    unloading = false;
}
}  // namespace hooked

static bool unload_and_load_do_not_interleave() {
    if (rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH) != RAC_SUCCESS) {
        return false;
    }
    void* library = dlopen(RAC_TEST_PLUGIN_PATH, RTLD_NOLOAD | RTLD_LAZY);  // keeps hooks mapped
    if (library == nullptr) {
        return false;
    }
    using hook_fn = void (*)();
    const auto set_hooks =
        reinterpret_cast<void (*)(hook_fn, hook_fn)>(dlsym(library, "rac_test_plugin_set_hooks"));
    if (set_hooks == nullptr) {
        dlclose(library);
        return false;
    }

    /* An unload landing between a reload's entry() and its registration is refused. */
    set_hooks(hooked::unload_from_entry, nullptr);
    const bool refused = rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH) == RAC_SUCCESS &&
                         hooked::unload_during_load == RAC_ERROR_PLUGIN_BUSY &&
                         rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != nullptr;

    /* on_unload may call back into the registry. Its own load of the library is
     * refused; another thread's waits for it and registers the plugin again. */
    set_hooks(hooked::record_entry, hooked::load_from_on_unload);
    const bool unloaded = rac_registry_unload_plugin("test_plugin") == RAC_SUCCESS;
    if (hooked::other_load.joinable()) {
        hooked::other_load.join();
    }
    set_hooks(nullptr, nullptr);
    const bool waited = unloaded && hooked::plugins_during_unload == 0 &&
                        hooked::load_during_unload == RAC_ERROR_PLUGIN_LOAD_FAILED &&
                        hooked::other_load_result == RAC_SUCCESS &&
                        !hooked::entered_while_unloading &&
                        rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != nullptr;

    const bool cleaned = rac_registry_unload_plugin("test_plugin") == RAC_SUCCESS;
    dlclose(library);
    return refused && waited && cleaned;
}
#endif
#endif

int main() {
    std::fprintf(stdout, "test_plugin_loader_double_load: %s\n", RAC_TEST_PLUGIN_PATH);

#if defined(RAC_PLUGIN_MODE_STATIC) && RAC_PLUGIN_MODE_STATIC
    std::fprintf(stdout, "  skip: static-plugins build\n");
    return 0;
#else
    /* (1) First load → success. */
    rac_result_t rc = rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH);
    if (rc != RAC_SUCCESS) {
        std::fprintf(stderr, "first load failed: %d\n", static_cast<int>(rc));
        return 1;
    }
    size_t count_after_first = rac_registry_plugin_count();

    /* (2) Second load → registry dedups by metadata.name. The current dedup
     * policy returns RAC_ERROR_PLUGIN_DUPLICATE when the second registration
     * has lower priority; here it has equal priority so the registry MAY
     * accept (replace) it. Either outcome is acceptable; what matters is
     * that the count does not grow. */
    rc = rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH);
    if (rc != RAC_SUCCESS && rc != RAC_ERROR_PLUGIN_DUPLICATE) {
        std::fprintf(stderr, "second load returned unexpected code: %d\n", static_cast<int>(rc));
        return 1;
    }
    size_t count_after_second = rac_registry_plugin_count();
    if (count_after_second != count_after_first) {
        std::fprintf(stderr, "registry leaked: count after first=%zu, after second=%zu\n",
                     count_after_first, count_after_second);
        return 1;
    }

    // An attached manifest must survive a reload while the active vtable is leased.
    const auto* active = rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT);
    if (!refused_plugin_leaves_policies_alone()) {
        std::fprintf(stderr, "a refused plugin changed the bundle policies\n");
        return 1;
    }
    const rac_primitive_t primitive = RAC_PRIMITIVE_GENERATE_TEXT;
    rac_engine_manifest_t manifest{};
    manifest.name = active->metadata.name;
    manifest.display_name = active->metadata.display_name;
    manifest.version = active->metadata.engine_version;
    manifest.package_owner = "tests";
    manifest.package_name = "test_plugin";
    manifest.availability = RAC_ENGINE_AVAILABILITY_PUBLIC;
    manifest.priority = active->metadata.priority;
    manifest.primitives = &primitive;
    manifest.primitives_count = 1;
    const rac_engine_manifest_t* leased_manifest = nullptr;
    if (rac_engine_manifest_attach_vtable(&manifest, active) != RAC_SUCCESS ||
        rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH) != RAC_SUCCESS ||
        rac_plugin_registry_acquire(active, &leased_manifest) != RAC_SUCCESS ||
        leased_manifest != &manifest) {
        std::fprintf(stderr, "could not attach/acquire fixture manifest\n");
        return 1;
    }
    // Low-level load/unload still expose BUSY; only registration consumers normalize it.
    if (rac_registry_load_plugin(RAC_TEST_PLUGIN_PATH) != RAC_ERROR_PLUGIN_BUSY ||
        rac_registry_unload_plugin("test_plugin") != RAC_ERROR_PLUGIN_BUSY) {
        std::fprintf(stderr, "leased plugin did not refuse replacement/unload\n");
        return 1;
    }
    const char* paths[] = {nullptr, "", RAC_TEST_PLUGIN_PATH, RAC_TEST_PLUGIN_PATH};
    size_t loaded = 0;
    if (rac_registry_load_plugins(paths, 4, &loaded) != RAC_SUCCESS || loaded != 2 ||
        rac_registry_plugin_count() != count_after_first ||
        rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != active ||
        rac_engine_manifest_find("test_plugin") != &manifest) {
        std::fprintf(stderr, "busy batch did not preserve availability, count or manifest\n");
        return 1;
    }
    rac_plugin_unavailable_t* unavailable = nullptr;
    size_t unavailable_count = 0;
    if (rac_registry_list_unavailable_plugins(&unavailable, &unavailable_count) != RAC_SUCCESS ||
        unavailable_count != 0) {
        std::fprintf(stderr, "busy backend was recorded as unavailable\n");
        return 1;
    }
    rac_registry_free_unavailable_plugins(unavailable, unavailable_count);
    // A genuinely missing plugin is still isolated, counted as a failure and reported.
    const char* mixed_paths[] = {"runanywhere_registration_missing_backend.invalid",
                                 RAC_TEST_PLUGIN_PATH};
    if (rac_registry_load_plugins(mixed_paths, 2, &loaded) != RAC_SUCCESS || loaded != 1 ||
        rac_registry_list_unavailable_plugins(&unavailable, &unavailable_count) != RAC_SUCCESS ||
        unavailable_count != 1 ||
        std::strcmp(unavailable[0].name, "registration_missing_backend") != 0 ||
        unavailable[0].status != RAC_ERROR_PLUGIN_LOAD_FAILED ||
        rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != active) {
        std::fprintf(stderr, "mixed batch swallowed failure or lost busy backend\n");
        return 1;
    }
    rac_registry_free_unavailable_plugins(unavailable, unavailable_count);
    rac_plugin_registry_release(active);

#if !defined(_WIN32)
    /* An accepted load publishes its policy, and a failed reload keeps that one. */
    const rac_bundle_policy_t accepted = coreml_policy();
    const rac_bundle_policy_t rejected = coreml_policy();
    void* library = dlopen(RAC_TEST_PLUGIN_PATH, RTLD_NOLOAD | RTLD_LAZY);
    void* previous = nullptr;
    rac_plugin_load_context_t context{library, nullptr};
    const bool kept =
        rac_plugin_registry_begin_load(&context) == RAC_SUCCESS &&
        rac_bundle_policy_register(&accepted) == RAC_SUCCESS &&
        rac::infra::bundle_policy::find(RAC_FRAMEWORK_COREML) == nullptr &&
        rac_plugin_registry_register_dynamic(active, library, &previous) == RAC_SUCCESS &&
        previous == library &&
        rac_plugin_registry_finish_load(&context, active) == RAC_FALSE &&
        refused_load(library, &rejected) &&
        rac::infra::bundle_policy::find(RAC_FRAMEWORK_COREML) == &accepted;
    if (library != nullptr) {
        dlclose(library);
    }
    if (!kept) {
        std::fprintf(stderr, "a failed reload dropped the serving plugin's bundle policy\n");
        return 1;
    }
#endif

    /* (3) Single unregister suffices to remove the entry and its bundle policy. */
    rc = rac_registry_unload_plugin("test_plugin");
    if (rc != RAC_SUCCESS) {
        std::fprintf(stderr, "unload failed: %d\n", static_cast<int>(rc));
        return 1;
    }
    if (rac::infra::bundle_policy::find(RAC_FRAMEWORK_COREML) != nullptr) {
        std::fprintf(stderr, "unload left the plugin's bundle policy behind\n");
        return 1;
    }
    if (rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != nullptr) {
        std::fprintf(stderr, "still in registry after unload\n");
        return 1;
    }

    /* (3b) The redundant dlopen from step (2) must be balanced by an extra
     * dlclose inside rac_registry_load_plugin, otherwise the OS keeps the
     * library mapped after the single unload in step (3). On POSIX we can
     * confirm this with dlopen(RTLD_NOLOAD): it returns NULL if and only if
     * the library is no longer present in the process. We immediately
     * dlclose() any non-null result so the probe is side-effect free. */
#if !defined(_WIN32)
    void* probe = dlopen(RAC_TEST_PLUGIN_PATH, RTLD_NOLOAD | RTLD_LAZY);
    if (probe != nullptr) {
        std::fprintf(stderr,
                     "leak detected: '%s' is still mapped after one unload "
                     "following two loads (RTLD_NOLOAD returned %p)\n",
                     RAC_TEST_PLUGIN_PATH, probe);
        dlclose(probe);
        return 1;
    }
#endif

    /* (4) Unloading a name that no longer exists returns NOT_FOUND, never crash. */
    rc = rac_registry_unload_plugin("test_plugin");
    if (rc != RAC_ERROR_NOT_FOUND) {
        std::fprintf(stderr, "second unload returned unexpected: %d (want NOT_FOUND)\n",
                     static_cast<int>(rc));
        return 1;
    }

#if !defined(_WIN32)
    if (!unload_and_load_do_not_interleave()) {
        std::fprintf(stderr, "an unload and a load of the same library interleaved\n");
        return 1;
    }
#endif

    const size_t count_before_alias = rac_plugin_count();

    /* (5) Missing library: named loader returns an error and leaves the output
     * name NULL even when the caller supplied a non-NULL sentinel. */
    char sentinel = 0;
    char* named = &sentinel;
    rc = rac_registry_load_plugin_named("runanywhere_test_missing_named_backend.invalid", &named);
    if (rc != RAC_ERROR_PLUGIN_LOAD_FAILED || named != nullptr) {
        std::fprintf(stderr, "missing named load returned %d, name=%p\n", static_cast<int>(rc),
                     static_cast<void*>(named));
        return 1;
    }

    /* (6) First and repeat named loads return the alias fixture's exact
     * metadata.name registry key, not its file stem / entry symbol. */
    const char* const alias_key = "test_plugin_alias_registry_key";
    rc = rac_registry_load_plugin_named(RAC_TEST_PLUGIN_ALIAS_PATH, &named);
    if (rc != RAC_SUCCESS || named == nullptr || std::strcmp(named, alias_key) != 0 ||
        std::strcmp(named, "test_plugin_alias") == 0 ||
        rac_plugin_count() != count_before_alias + 1) {
        std::fprintf(stderr, "first named load failed or returned wrong key: %d '%s'\n",
                     static_cast<int>(rc), named != nullptr ? named : "(null)");
        rac_free(named);
        return 1;
    }
    const rac_engine_vtable_t* alias_active = rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT);
    if (alias_active == nullptr || alias_active->metadata.name == nullptr ||
        std::strcmp(alias_active->metadata.name, alias_key) != 0) {
        std::fprintf(stderr, "alias fixture not found under metadata registry key\n");
        rac_free(named);
        return 1;
    }
    rac_free(named);
    named = nullptr;

    const rac_primitive_t alias_primitive = RAC_PRIMITIVE_GENERATE_TEXT;
    rac_engine_manifest_t alias_manifest{};
    alias_manifest.name = alias_active->metadata.name;
    alias_manifest.display_name = alias_active->metadata.display_name;
    alias_manifest.version = alias_active->metadata.engine_version;
    alias_manifest.package_owner = "tests";
    alias_manifest.package_name = "test_plugin_alias";
    alias_manifest.availability = RAC_ENGINE_AVAILABILITY_PUBLIC;
    alias_manifest.priority = alias_active->metadata.priority;
    alias_manifest.primitives = &alias_primitive;
    alias_manifest.primitives_count = 1;
    const rac_result_t attach_rc = rac_engine_manifest_attach_vtable(&alias_manifest, alias_active);
    if (attach_rc != RAC_SUCCESS) {
        std::fprintf(stderr, "could not attach alias fixture manifest: %d\n",
                     static_cast<int>(attach_rc));
        return 1;
    }
    if (rac_registry_load_plugin_named(RAC_TEST_PLUGIN_ALIAS_PATH, &named) != RAC_SUCCESS ||
        named == nullptr || std::strcmp(named, alias_key) != 0 ||
        rac_plugin_count() != count_before_alias + 1 ||
        rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != alias_active ||
        rac_engine_manifest_find(alias_key) != &alias_manifest) {
        std::fprintf(stderr, "repeat named load did not keep registry key and manifest\n");
        rac_free(named);
        return 1;
    }
    rac_free(named);
    named = nullptr;

    /* (7) Under an active model lease, the named loader still reports the
     * active key while the raw loader exposes BUSY. */
    const rac_engine_manifest_t* alias_leased_manifest = nullptr;
    if (rac_plugin_registry_acquire(alias_active, &alias_leased_manifest) != RAC_SUCCESS ||
        alias_leased_manifest != &alias_manifest) {
        std::fprintf(stderr, "could not acquire alias fixture lease/manifest\n");
        return 1;
    }
    if (rac_registry_load_plugin_named(RAC_TEST_PLUGIN_ALIAS_PATH, &named) != RAC_SUCCESS ||
        named == nullptr || std::strcmp(named, alias_key) != 0 ||
        rac_registry_load_plugin(RAC_TEST_PLUGIN_ALIAS_PATH) != RAC_ERROR_PLUGIN_BUSY ||
        rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != alias_active ||
        rac_engine_manifest_find(alias_key) != &alias_manifest) {
        std::fprintf(stderr, "leased named load did not match active key or raw BUSY\n");
        rac_free(named);
        return 1;
    }
    rac_plugin_registry_release(alias_active);

    /* (8) The key returned by the named loader unloads the alias fixture and
     * clears plugin lookup and manifest state. */
    rc = rac_registry_unload_plugin(named);
    if (rc != RAC_SUCCESS) {
        std::fprintf(stderr, "unload via named key failed: %d\n", static_cast<int>(rc));
        rac_free(named);
        return 1;
    }
    rac_free(named);
    named = nullptr;
    if (rac_plugin_find(RAC_PRIMITIVE_GENERATE_TEXT) != nullptr ||
        rac_plugin_count() != count_before_alias ||
        rac_engine_manifest_find(alias_key) != nullptr ||
        rac_registry_unload_plugin(alias_key) != RAC_ERROR_NOT_FOUND) {
        std::fprintf(stderr, "alias fixture cleanup left registry or manifest state\n");
        return 1;
    }
#if !defined(_WIN32)
    void* alias_probe = dlopen(RAC_TEST_PLUGIN_ALIAS_PATH, RTLD_NOLOAD | RTLD_LAZY);
    if (alias_probe != nullptr) {
        std::fprintf(stderr, "leak detected: alias fixture still mapped after unload\n");
        dlclose(alias_probe);
        return 1;
    }
#endif

    std::fprintf(stdout, "  ok: double-load deduped, named keys and alias cleanup clean\n");
    return 0;
#endif
}

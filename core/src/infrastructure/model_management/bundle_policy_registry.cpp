/**
 * @file bundle_policy_registry.cpp
 * @brief Per-framework bundle-policy registry (see rac_bundle_policy.h).
 *
 * Meyers-singleton list + mutex so registration is safe from plugin static
 * initializers (same rationale as the plugin registry). The registry stores
 * caller-owned pointers. A policy registered while a plugin library loads lives
 * in that library: it waits until the plugin is accepted, and is dropped before
 * the library closes. The policy it replaced then applies again.
 */

#include "bundle_policy_registry_internal.h"

#include <algorithm>
#include <mutex>
#include <vector>

#include "plugin/plugin_registry_internal.h"
#include "rac/core/rac_error.h"

namespace {

struct Entry {
    const rac_bundle_policy_t* policy;
    void* library;  // the plugin library that was loading at registration, or null
    bool waiting;   // that plugin is not accepted yet
};

struct Registry {
    std::mutex mutex;
    std::vector<Entry> entries;  // the last accepted one per framework applies
};

Registry& registry() {
    static Registry instance;
    return instance;
}

}  // namespace

extern "C" rac_result_t rac_bundle_policy_register(const rac_bundle_policy_t* policy) {
    if (policy == nullptr || policy->framework == RAC_FRAMEWORK_UNKNOWN) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    if (policy->struct_size != sizeof(rac_bundle_policy_t)) {
        return RAC_ERROR_ABI_VERSION_MISMATCH;
    }
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    void* const library = rac_plugin_registry_loading_library();
    const bool waiting = library != nullptr;
    r.entries.reserve(r.entries.size() + 1);
    // Registering again from the same place replaces.
    std::erase_if(r.entries, [&](const Entry& entry) {
        return entry.policy->framework == policy->framework && entry.library == library &&
               entry.waiting == waiting;
    });
    r.entries.push_back({policy, library, waiting});
    return RAC_SUCCESS;
}

extern "C" rac_result_t rac_bundle_policy_unregister(rac_inference_framework_t framework) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    std::erase_if(r.entries,
                  [&](const Entry& entry) { return entry.policy->framework == framework; });
    return RAC_SUCCESS;
}

namespace rac::infra::bundle_policy {

const rac_bundle_policy_t* find(rac_inference_framework_t framework) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = std::find_if(r.entries.rbegin(), r.entries.rend(), [&](const Entry& entry) {
        return entry.policy->framework == framework && !entry.waiting;
    });
    return it == r.entries.rend() ? nullptr : it->policy;
}

void accept_library(void* library) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    const auto is_new = [&](const Entry& entry) {
        return entry.library == library && entry.waiting;
    };
    if (std::none_of(r.entries.begin(), r.entries.end(), is_new)) {
        return;
    }
    std::erase_if(r.entries,
                  [&](const Entry& entry) { return entry.library == library && !entry.waiting; });
    for (Entry& entry : r.entries) {
        if (is_new(entry)) {
            entry.waiting = false;
        }
    }
}

void refuse_library(void* library) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    std::erase_if(r.entries,
                  [&](const Entry& entry) { return entry.library == library && entry.waiting; });
}

void forget_library(void* library) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    std::erase_if(r.entries,
                  [&](const Entry& entry) { return entry.library == library && !entry.waiting; });
}

}  // namespace rac::infra::bundle_policy

/**
 * @file bundle_policy_registry.cpp
 * @brief Per-framework bundle-policy registry (see rac_bundle_policy.h).
 *
 * Meyers-singleton map + mutex so registration is safe from plugin static
 * initializers (same rationale as the plugin registry). The registry stores
 * caller-owned pointers. A policy registered while a plugin library loads lives
 * in that library, so it is dropped again before the library closes, and the
 * policy it replaced applies again.
 */

#include "bundle_policy_registry_internal.h"

#include <map>
#include <mutex>
#include <vector>

#include "plugin/plugin_registry_internal.h"
#include "rac/core/rac_error.h"

namespace {

struct Entry {
    const rac_bundle_policy_t* policy;
    void* library;  // the plugin library being loaded at registration, or null
};

struct Registry {
    std::mutex mutex;
    std::map<rac_inference_framework_t, std::vector<Entry>> policies;  // the last one applies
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
    auto& entries = r.policies[policy->framework];
    std::erase_if(entries, [library](const Entry& entry) { return entry.library == library; });
    entries.push_back({policy, library});
    return RAC_SUCCESS;
}

extern "C" rac_result_t rac_bundle_policy_unregister(rac_inference_framework_t framework) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    r.policies.erase(framework);
    return RAC_SUCCESS;
}

namespace rac::infra::bundle_policy {

const rac_bundle_policy_t* find(rac_inference_framework_t framework) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    const auto it = r.policies.find(framework);
    return it == r.policies.end() ? nullptr : it->second.back().policy;
}

void forget_library(void* library) {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    std::erase_if(r.policies, [library](auto& item) {
        std::erase_if(item.second,
                      [library](const Entry& entry) { return entry.library == library; });
        return item.second.empty();
    });
}

}  // namespace rac::infra::bundle_policy

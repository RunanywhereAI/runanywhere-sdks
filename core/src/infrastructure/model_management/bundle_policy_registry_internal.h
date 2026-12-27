#ifndef RAC_INFRASTRUCTURE_MODEL_MANAGEMENT_BUNDLE_POLICY_REGISTRY_INTERNAL_H
#define RAC_INFRASTRUCTURE_MODEL_MANAGEMENT_BUNDLE_POLICY_REGISTRY_INTERNAL_H

#include "plugin/plugin_registry_internal.h"
#include "rac/infrastructure/model_management/rac_bundle_policy.h"

namespace rac::infra::bundle_policy {

const rac_bundle_policy_t* find(rac_inference_framework_t framework);

/* A policy that a plugin registers while it loads belongs to that load until the
 * plugin is accepted. The plugin registry makes these calls under its own lock. */

/** The plugin was accepted: its policies apply and replace those of an earlier load. */
void accept_load(const rac_plugin_load_context_t* load);
/** The load is over: drop the policies it registered that were not accepted. */
void end_load(const rac_plugin_load_context_t* load);
/** The plugin is gone and its library may close: drop its accepted policies. */
void forget_library(void* library);

}  // namespace rac::infra::bundle_policy

#endif  // RAC_INFRASTRUCTURE_MODEL_MANAGEMENT_BUNDLE_POLICY_REGISTRY_INTERNAL_H

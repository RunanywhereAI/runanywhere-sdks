#ifndef RAC_INFRASTRUCTURE_MODEL_MANAGEMENT_BUNDLE_POLICY_REGISTRY_INTERNAL_H
#define RAC_INFRASTRUCTURE_MODEL_MANAGEMENT_BUNDLE_POLICY_REGISTRY_INTERNAL_H

#include "rac/infrastructure/model_management/rac_bundle_policy.h"

namespace rac::infra::bundle_policy {

const rac_bundle_policy_t* find(rac_inference_framework_t framework);

/* A policy that a plugin library registers while it loads waits for one of the
 * first two calls. The plugin registry makes all three under its own lock. */

/** The plugin was accepted: its policies apply and replace those of an earlier load. */
void accept_library(void* library);
/** The load ended: drop the policies that were not accepted. */
void refuse_library(void* library);
/** The library is about to close: drop its accepted policies. */
void forget_library(void* library);

}  // namespace rac::infra::bundle_policy

#endif  // RAC_INFRASTRUCTURE_MODEL_MANAGEMENT_BUNDLE_POLICY_REGISTRY_INTERNAL_H

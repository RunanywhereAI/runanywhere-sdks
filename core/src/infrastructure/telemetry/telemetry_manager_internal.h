/**
 * @file telemetry_manager_internal.h
 * @brief What the event router asks of the SDK's own telemetry manager.
 */

#ifndef RAC_INFRASTRUCTURE_TELEMETRY_TELEMETRY_MANAGER_INTERNAL_H
#define RAC_INFRASTRUCTURE_TELEMETRY_TELEMETRY_MANAGER_INTERNAL_H

#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"

namespace rac::telemetry {

/**
 * The SDK is starting: send nothing until it is known whether the run has an account. What an
 * earlier run left unsent is dropped, because it belongs to the account of that run.
 */
void wait_for_start(rac_telemetry_manager_t* manager);

/** rac_telemetry_manager_flush() that also sends failed batches whose next try is not due yet. */
rac_result_t flush_with_failed_batches(rac_telemetry_manager_t* manager);

}  // namespace rac::telemetry

#endif  // RAC_INFRASTRUCTURE_TELEMETRY_TELEMETRY_MANAGER_INTERNAL_H

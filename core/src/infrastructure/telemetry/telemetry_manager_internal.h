/**
 * @file telemetry_manager_internal.h
 * @brief What the event router asks of the SDK's own telemetry manager.
 */

#ifndef RAC_INFRASTRUCTURE_TELEMETRY_TELEMETRY_MANAGER_INTERNAL_H
#define RAC_INFRASTRUCTURE_TELEMETRY_TELEMETRY_MANAGER_INTERNAL_H

#include <cstddef>
#include <cstdint>

#include "rac/infrastructure/telemetry/rac_telemetry_manager.h"

namespace rac::telemetry {

/** The SDK is starting: send nothing until it is known whether the run has an account. */
void wait_for_start(rac_telemetry_manager_t* manager);

/**
 * Counts the starts of the SDK with another account than before. An event is only for the
 * account of the run it happened in.
 */
uint32_t current_run();

/**
 * The SDK starts with another account. Its sink, if it has one, forgets at once what is not
 * delivered yet, also what is being sent. Any other manager does when it is used next.
 */
void start_run_of_another_account(rac_telemetry_manager_t* sink);

/** rac_telemetry_manager_track_proto() for an event of `run`; dropped when that is over. */
rac_result_t track(rac_telemetry_manager_t* manager, uint32_t run, const uint8_t* sdk_event_bytes,
                   size_t len);

/** rac_telemetry_manager_flush() that also sends failed batches whose next try is not due yet. */
rac_result_t flush_with_failed_batches(rac_telemetry_manager_t* manager);

}  // namespace rac::telemetry

#endif  // RAC_INFRASTRUCTURE_TELEMETRY_TELEMETRY_MANAGER_INTERNAL_H

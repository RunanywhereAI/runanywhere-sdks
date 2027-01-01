#ifndef RAC_INFRASTRUCTURE_DOWNLOAD_DOWNLOAD_PROGRESS_INTERNAL_H
#define RAC_INFRASTRUCTURE_DOWNLOAD_DOWNLOAD_PROGRESS_INTERNAL_H

// Internal (not installed): test-only observation of the progress-callback
// setter. The setter blocks while a progress callback is in flight; the
// reentrancy test uses this counter to confirm the clearing thread has reached
// the setter before it releases the blocked callback.

namespace rac::download {

// Number of threads currently inside rac_download_set_progress_proto_callback.
int progress_callback_setter_waiters_for_test();

// When enabled, partial sidecar removal leaves the file in place and reports
// zero deleted bytes, so tests can check retained-progress accounting.
void set_partial_delete_failure_for_test(bool fail);

}  // namespace rac::download

#endif  // RAC_INFRASTRUCTURE_DOWNLOAD_DOWNLOAD_PROGRESS_INTERNAL_H

#pragma once

namespace rac::vad {

// Test-only: threads blocked in rac_vad_component_set_activity_callback()
// waiting for the previous registration to go idle.
int activity_callback_replace_waiters_for_test();

// Test-only: threads blocked in rac_vad_component_destroy() waiting for
// admitted operations to finish.
int activity_component_destroy_waiters_for_test();

}  // namespace rac::vad

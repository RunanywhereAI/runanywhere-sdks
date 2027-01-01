/**
 * @file vad_lifecycle_threshold.h
 * @brief Threshold state of one lifecycle-loaded VAD detector.
 *
 * NOT part of the public C ABI. It lives on the loaded model
 * (`model_lifecycle_internal.h`), so every load starts with a fresh state and a
 * late call on a model being replaced can only touch its own. Reach it through
 * `lifecycle_vad_threshold_state()` and guard it with `lifecycle_vad_mutex()`.
 */

#ifndef RAC_FEATURES_VAD_VAD_LIFECYCLE_THRESHOLD_H
#define RAC_FEATURES_VAD_VAD_LIFECYCLE_THRESHOLD_H

namespace rac::lifecycle {

// Threshold a model-backed detector runs at until something sets one.
inline constexpr float kDefaultModelVadThreshold = 0.5f;

// A per-request override is applied lazily and never undone right after its
// request: on some backends (Sherpa) set_threshold rebuilds the detector and
// drops its buffered audio and speech state, so restoring after every request
// would break continuity across consecutive chunks. Instead `applied` tracks
// the value the detector is at, set_threshold is skipped when it already
// matches, and the configured value is put back only before a request that
// needs it.
struct VadThresholdState {
    // The value requests without an override run at once anything has set the
    // threshold: the last one rac_vad_configure_lifecycle_proto applied, or
    // kDefaultModelVadThreshold (as on the component path). The VAD ops have no
    // getter, so a never-configured detector's starting value can't be read
    // back after an override. kDefaultModelVadThreshold stands in for it: it is
    // Sherpa's starting threshold (rac_vad_sherpa.h), and Sherpa is the only
    // backend that implements set_threshold, so the only one an override can
    // move. A backend that starts elsewhere would need a get_threshold op.
    float configured = kDefaultModelVadThreshold;
    enum class Applied {
        // Nothing has called set_threshold since load: the detector is at the
        // backend's own starting value, whatever that is. Requests without an
        // override run there unchanged (as before #896); an override must set.
        kUntouched,
        // The detector is at `applied`.
        kKnown,
        // A set_threshold failed, so the detector's value is unknown: the next
        // request sets it again.
        kUnknown,
    };
    Applied status = Applied::kUntouched;
    float applied = kDefaultModelVadThreshold;
};

}  // namespace rac::lifecycle

#endif  // RAC_FEATURES_VAD_VAD_LIFECYCLE_THRESHOLD_H

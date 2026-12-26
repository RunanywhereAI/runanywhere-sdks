/**
 * @file artifact_write_internal.h
 * @brief Coordinates artifact writers with optimistic orphan reconciliation.
 */
#ifndef RAC_INFRA_MODEL_MANAGEMENT_ARTIFACT_WRITE_INTERNAL_H
#define RAC_INFRA_MODEL_MANAGEMENT_ARTIFACT_WRITE_INTERNAL_H

#include <cstdint>
#include <limits>
#include <mutex>

namespace rac::infra::model_registry {

// Saturation makes observations permanently inconclusive rather than allowing
// an old revision to match after wraparound.
inline void advance_revision(uint64_t& revision) {
    if (revision != std::numeric_limits<uint64_t>::max()) {
        ++revision;
    }
}

struct ArtifactWriteState {
    std::mutex mutex;
    uint64_t revision = 0;
    uint64_t active_writers = 0;

    bool quiet() const {
        return active_writers == 0 && revision != std::numeric_limits<uint64_t>::max();
    }
};

inline ArtifactWriteState& artifact_write_state() {
    // No borrowed registry/adapter pointers; asynchronous writers can outlive a
    // registry. Do not reset the revision during SDK shutdown/reinitialization.
    static ArtifactWriteState state;
    return state;
}

// Own this for the actual I/O lifetime, not the lifetime of a retained task
// record. Construction/destruction only briefly lock the activity state. Never
// hold its mutex across I/O, callbacks, registry calls, or task-map locks.
class ArtifactWriteLease {
   public:
    ArtifactWriteLease() {
        auto& state = artifact_write_state();
        std::lock_guard<std::mutex> lock(state.mutex);
        advance_revision(state.revision);
        if (state.active_writers == std::numeric_limits<uint64_t>::max()) {
            state.revision = std::numeric_limits<uint64_t>::max();
        } else {
            ++state.active_writers;
        }
    }

    ~ArtifactWriteLease() {
        auto& state = artifact_write_state();
        std::lock_guard<std::mutex> lock(state.mutex);
        advance_revision(state.revision);
        --state.active_writers;
    }

    ArtifactWriteLease(const ArtifactWriteLease&) = delete;
    ArtifactWriteLease& operator=(const ArtifactWriteLease&) = delete;
};

}  // namespace rac::infra::model_registry

#endif  // RAC_INFRA_MODEL_MANAGEMENT_ARTIFACT_WRITE_INTERNAL_H

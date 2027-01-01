/**
 * @file model_registry_refresh.cpp
 * @brief Model registry — refresh proto entry + adapter rescan + fetch + infer.
 *
 * SRP split of model_registry.cpp (pure code-motion). Owns the platform-adapter
 * directory rescan (shared with discovery), the rac_model_registry_refresh_proto
 * entry point, artifact-type inference, and the fetch-assignments entry point
 * (see model_registry_internal.h).
 */

#include "model_registry_internal.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/download/partial_download_internal.h"
#include "infrastructure/network/auth_session_internal.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/foundation/rac_proto_adapters.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/model_management/rac_model_assignment.h"
#include "rac/infrastructure/model_management/rac_model_paths.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"

using namespace rac::infra::model_registry::detail;  // NOLINT(build/namespaces)

// =============================================================================
// REFRESH HELPERS — file_list_directory adapter rescan
// =============================================================================
//
// When the proto refresh request asks for `rescan_local` and no platform
// discovery callback is wired, we fall back to the platform adapter's
// file_list_directory callback. This rescans
// {base_dir}/RunAnywhere/Models/{framework}/{model_id}/ folders and links
// registered models to their on-disk folders via
// rac_model_registry_update_download_status.

namespace {

constexpr size_t kRescanMaxEntryCapacity = 4096;

// A directory entry that counts as evidence of a completed artifact.
//
// Regular file, not hidden, and not an in-flight "<final>.part" sidecar. The
// partial is excluded because rac_http_download promotes it to the final name
// with a single atomic rename only after validation, so its presence is proof
// the transfer is unfinished — treating it as an artifact is what made a
// process-killed download reappear as "downloaded".
bool is_finished_artifact_entry(const rac_directory_entry_t& entry) {
    return entry.is_dir != RAC_TRUE && entry.name[0] != '\0' && entry.name[0] != '.' &&
           !rac::download::is_partial_download_filename(entry.name);
}

std::string format_listing_failure_warning(const std::string& path, rac_result_t rc) {
    return "refresh skipped folder '" + path +
           "': directory listing failed (rc=" + std::to_string(rc) + ")";
}

}  // namespace

namespace rac::infra::model_registry::detail {

bool RefreshWarningCollector::add_listing_failure(const std::string& path, rac_result_t rc) {
    if (is_missing_directory_result(rc)) {
        return false;
    }
    const ListingFailureKey key{path, rc};
    if (pending_.find(key) != pending_.end()) {
        return false;
    }
    return pending_.emplace(key, format_listing_failure_warning(path, rc)).second;
}

void RefreshWarningCollector::finalize() {
    if (finalized_) {
        return;
    }
    finalized_ = true;
    warnings_.reserve(pending_.size());
    for (const auto& entry : pending_) {
        const std::string& warning = entry.second;
        warnings_.push_back(warning);
        RAC_LOG_WARNING("ModelRegistry", "%s", warning.c_str());
    }
}

void report_refresh_listing_failure(RefreshWarningCollector* collector, const std::string& path,
                                    rac_result_t rc) {
    if (!collector || is_missing_directory_result(rc)) {
        return;
    }
    collector->add_listing_failure(path, rc);
}

// List a directory through the platform adapter using the POSIX two-call
// contract documented on `rac_file_list_directory_fn`: first call with
// out_entries=NULL to learn the required entry count, then allocate and call
// again with a buffer of at least that capacity. Header-compliant adapters
// (e.g. the Web TypeScript implementation) never write more than the capacity
// we pass on the second call, so we cannot rely on a "needed more space"
// signal — we must size up-front.
rac_result_t list_directory_via_adapter(const rac_platform_adapter_t* adapter, const char* dir_path,
                                        std::vector<rac_directory_entry_t>* out_entries) {
    if (!adapter || !adapter->file_list_directory || !dir_path || !out_entries) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
    out_entries->clear();

    // Step 1: capacity probe.
    size_t required = 0;
    rac_result_t probe_rc = adapter->file_list_directory(dir_path, /*out_entries=*/nullptr,
                                                         &required, adapter->user_data);
    if (probe_rc != RAC_SUCCESS) {
        return probe_rc;
    }
    if (required == 0) {
        return RAC_SUCCESS;
    }
    if (required > kRescanMaxEntryCapacity) {
        // Defensive cap to keep refresh sweep bounded even on pathological dirs.
        return RAC_ERROR_OUT_OF_MEMORY;
    }

    // Step 2: allocate and fetch. Use a small headroom in case the directory
    // gained entries between the probe and the read; entries written beyond
    // the probed count are still safe because we resize to the actual count
    // the adapter reports.
    const size_t capacity = required + 4;
    out_entries->resize(capacity);
    size_t count = capacity;
    rac_result_t fill_rc =
        adapter->file_list_directory(dir_path, out_entries->data(), &count, adapter->user_data);
    if (fill_rc != RAC_SUCCESS) {
        out_entries->clear();
        return fill_rc;
    }
    if (count > capacity) {
        // Header forbids this, but guard against a buggy adapter — never
        // expose entries we did not actually receive.
        count = capacity;
    }
    if (count == capacity) {
        // A saturated fill can hide entries added after the capacity probe.
        // Treat it as inconclusive so the whole-tree guard preserves state.
        out_entries->clear();
        return RAC_ERROR_FILE_READ_FAILED;
    }
    out_entries->resize(count);
    return RAC_SUCCESS;
}

// Walk a model folder's bounded directory tree.
//
// kFinishedArtifact is the cheap rescan probe: stop at the first finished
// artifact. kWholeTree is the pruning guard: it visits every child directory
// (including hidden ones, which a required descriptor may live under) and
// reports the first failed listing or exhausted bound instead of treating it as
// absence. Both modes propagate unreadable directories so callers never mistake
// an I/O failure for a missing artifact.
enum class FolderWalkMode {
    kFinishedArtifact,
    kWholeTree,
};

static rac_result_t walk_model_folder(const rac_platform_adapter_t* adapter,
                                      const std::string& model_path, FolderWalkMode mode,
                                      bool* has_finished_artifact,
                                      RefreshWarningCollector* warnings = nullptr) {
    *has_finished_artifact = false;
    std::vector<std::string> pending{model_path};
    std::vector<rac_directory_entry_t> entries;
    size_t directory_count = 1;
    rac_result_t nested_error = RAC_SUCCESS;
    while (!pending.empty()) {
        const std::string current_path = std::move(pending.back());
        pending.pop_back();
        const rac_result_t rc = list_directory_via_adapter(adapter, current_path.c_str(), &entries);
        if (rc != RAC_SUCCESS) {
            // Report the actual directory that failed, not the collapsed
            // parent-level error returned to traversal callers below.
            report_refresh_listing_failure(warnings, current_path, rc);
            if (current_path == model_path) {
                return rc;
            }
            // The parent exists; a child disappearing during enumeration is
            // an inconclusive read, not proof that the parent path vanished.
            if (mode == FolderWalkMode::kWholeTree) {
                return RAC_ERROR_FILE_READ_FAILED;
            }
            nested_error = RAC_ERROR_FILE_READ_FAILED;
            continue;
        }
        if (mode == FolderWalkMode::kFinishedArtifact) {
            for (const rac_directory_entry_t& child : entries) {
                if (is_finished_artifact_entry(child)) {
                    *has_finished_artifact = true;
                    return RAC_SUCCESS;
                }
            }
        }
        // Descriptors can name arbitrarily nested subdirectories. Bound the
        // total walk (including directory-link cycles) using the listing cap;
        // exhaustion is inconclusive, so pruning preserves the registry row.
        for (const rac_directory_entry_t& child : entries) {
            if (child.is_dir != RAC_TRUE || child.name[0] == '\0') {
                continue;
            }
            if (mode == FolderWalkMode::kFinishedArtifact && child.name[0] == '.') {
                continue;
            }
            if (directory_count >= kRescanMaxEntryCapacity) {
                return RAC_ERROR_OUT_OF_MEMORY;
            }
            ++directory_count;
            pending.push_back(current_path + "/" + child.name);
        }
    }
    return mode == FolderWalkMode::kWholeTree ? RAC_SUCCESS : nested_error;
}

// Check the same finished-artifact shapes for both rescan and orphan pruning.
static rac_result_t folder_has_finished_artifact(const rac_platform_adapter_t* adapter,
                                                 const std::string& model_path,
                                                 bool* has_finished_artifact,
                                                 RefreshWarningCollector* warnings = nullptr) {
    return walk_model_folder(adapter, model_path, FolderWalkMode::kFinishedArtifact,
                             has_finished_artifact, warnings);
}

// A failed completeness check is only prunable evidence when the whole tree is
// enumerable. A readable root companion file can otherwise hide an unreadable
// nested directory that holds the required weights.
static bool folder_tree_is_fully_enumerable(const rac_platform_adapter_t* adapter,
                                            const std::string& model_path,
                                            RefreshWarningCollector* warnings = nullptr) {
    bool unused = false;
    return walk_model_folder(adapter, model_path, FolderWalkMode::kWholeTree, &unused, warnings) ==
           RAC_SUCCESS;
}

// Walk {models_dir}/{framework}/{model_id}/ and link any registry entry whose
// on-disk folder contains at least one file. Returns the number of models we
// linked.
int32_t rescan_local_via_platform_adapter(rac_model_registry_handle_t handle,
                                          RefreshWarningCollector* warnings) {
    if (!handle) {
        return 0;
    }
    const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
    if (!adapter || !adapter->file_list_directory) {
        return 0;
    }

    char models_dir[1024];
    if (rac_model_paths_get_models_directory(models_dir, sizeof(models_dir)) != RAC_SUCCESS) {
        return 0;
    }

    // Scan the framework set covering every backend an SDK can install so the
    // ABI refresh path links downloads regardless of which backend produced them.
    const rac_inference_framework_t frameworks[] = {
        RAC_FRAMEWORK_LLAMACPP,   RAC_FRAMEWORK_ONNX,        RAC_FRAMEWORK_COREML,
        RAC_FRAMEWORK_MLX,        RAC_FRAMEWORK_FLUID_AUDIO, RAC_FRAMEWORK_FOUNDATION_MODELS,
        RAC_FRAMEWORK_SYSTEM_TTS, RAC_FRAMEWORK_QHEXRT,      RAC_FRAMEWORK_SHERPA,
        RAC_FRAMEWORK_UNKNOWN};

    int32_t linked = 0;
    std::vector<rac_directory_entry_t> framework_entries;

    for (const rac_inference_framework_t framework : frameworks) {
        char framework_dir[1024];
        if (rac_model_paths_get_framework_directory(framework, framework_dir,
                                                    sizeof(framework_dir)) != RAC_SUCCESS) {
            continue;
        }

        rac_result_t list_rc =
            list_directory_via_adapter(adapter, framework_dir, &framework_entries);
        if (list_rc != RAC_SUCCESS) {
            // Missing framework dirs are normal — only one or two backends may
            // have downloads on this device. Non-missing failures are reported.
            report_refresh_listing_failure(warnings, framework_dir, list_rc);
            continue;
        }

        for (const rac_directory_entry_t& entry : framework_entries) {
            if (entry.name[0] == '\0' || entry.name[0] == '.') {
                continue;  // skip hidden / empty
            }
            if (entry.is_dir != RAC_TRUE) {
                continue;  // model_id slots are always directories
            }

            const std::string model_id = entry.name;
            const std::string model_path = std::string(framework_dir) + "/" + model_id;

            // Verify the model folder contains at least one finished file —
            // mirrors the Kotlin self-heal heuristic (file existence is enough;
            // we don't filter by extension because each backend defines its own
            // file shape). An in-flight ".part" sidecar is deliberately NOT
            // enough: it is the one file whose presence proves the transfer did
            // not finish, and counting it linked a killed download as a
            // downloaded model that then failed at load with "no .gguf file
            // found". See is_finished_artifact_entry.
            bool has_regular_file = false;
            if (folder_has_finished_artifact(adapter, model_path, &has_regular_file, warnings) !=
                RAC_SUCCESS) {
                // The walk reported the failing directory (and original rc).
                continue;
            }
            if (!has_regular_file) {
                RAC_LOG_INFO("ModelRegistry",
                             "Refresh rescan: '%s' holds no finished artifact (interrupted "
                             "download) — leaving unlinked so a retry can resume",
                             model_id.c_str());
                continue;
            }

            // Only link models that are actually registered.
            bool registered = false;
            {
                std::lock_guard<std::mutex> lock(handle->mutex);
                registered = handle->models.find(model_id) != handle->models.end();
            }
            if (!registered) {
                continue;
            }

            // Entries with explicit artifact descriptors get the strict
            // per-artifact completeness check instead of the "any regular
            // file" heuristic, so a partial or corrupted folder is left
            // unlinked and a re-download can heal it. The resolver walks
            // std::filesystem, so only apply where the folder is visible to
            // it (native + hydrated MEMFS). The snapshot type is a generated
            // proto, so protobuf-less builds (wasm preset) keep the
            // pre-existing "any regular file" heuristic.
#if defined(RAC_HAVE_PROTOBUF)
            {
                ModelInfo snapshot;
                std::error_code fs_ec;
                if (get_model_snapshot_by_id(handle, model_id, &snapshot) &&
                    std::filesystem::exists(model_path, fs_ec)) {
                    // ModelInfo.expected_files (top-level) was deleted; the
                    // per-artifact completeness check now applies whenever
                    // the single_file/archive artifact declares its own
                    // expected_files, or the artifact is multi_file.
                    const bool has_expected_files_manifest =
                        (snapshot.artifact_case() == ModelInfo::kSingleFile &&
                         snapshot.single_file().has_expected_files()) ||
                        (snapshot.artifact_case() == ModelInfo::kArchive &&
                         snapshot.archive().has_expected_files());
                    if ((has_expected_files_manifest || snapshot.has_multi_file()) &&
                        !model_folder_is_complete(snapshot, model_path)) {
                        RAC_LOG_WARNING(
                            "ModelRegistry",
                            "Refresh rescan: '%s' folder is incomplete — leaving unlinked",
                            model_id.c_str());
                        continue;
                    }
                }
            }
#endif  // RAC_HAVE_PROTOBUF

            rac_result_t update_rc = rac_model_registry_update_download_status(
                handle, model_id.c_str(), model_path.c_str());
            if (update_rc == RAC_SUCCESS) {
                ++linked;
                RAC_LOG_INFO("ModelRegistry", "Refresh rescan: linked '%s' to local_path '%s'",
                             model_id.c_str(), model_path.c_str());
            } else {
                RAC_LOG_WARNING("ModelRegistry", "Refresh rescan: failed to update '%s' (rc=%d)",
                                model_id.c_str(), update_rc);
            }
        }
    }

    return linked;
}

#ifdef RAC_HAVE_PROTOBUF
// Metadata-only exclusions: these models can never be pruned, so they must not
// count as deferred while an artifact write is active.
static bool is_prune_candidate(const ModelInfo& model) {
    return !model.local_path().empty() && !model_is_built_in(model) &&
           model.local_path().rfind("builtin:", 0) != 0;
}

// Same exclusions from the live registry row, before snapshot allocation.
static bool is_prune_candidate(const rac_model_info_t* model) {
    if (!model || !model->local_path || model->local_path[0] == '\0') {
        return false;
    }
    return model->artifact_info.kind != RAC_ARTIFACT_KIND_BUILT_IN &&
           std::strncmp(model->local_path, "builtin:", 8) != 0;
}

// Only confirmed orphans may be cleared; an inconclusive read may become
// deferred when a concurrent change overlaps it.
enum class OrphanProbe {
    kOrphan,
    kNotOrphan,
    kInconclusive,
};

static OrphanProbe model_path_is_orphan_impl(const rac_platform_adapter_t* adapter,
                                             const ModelInfo& model) {
    if (!is_prune_candidate(model)) {
        return OrphanProbe::kNotOrphan;
    }
    // Archive and multi-file downloads record a model folder as local_path.
    const bool is_directory_artifact = model.has_archive() || model.has_multi_file();
    if (adapter->file_list_directory) {
        bool has_finished_artifact = false;
        const rac_result_t probe_rc =
            folder_has_finished_artifact(adapter, model.local_path(), &has_finished_artifact);
        if (probe_rc == RAC_SUCCESS) {
            if (has_finished_artifact) {
                const bool has_expected_files =
                    (model.has_single_file() && model.single_file().has_expected_files()) ||
                    (model.has_archive() && model.archive().has_expected_files());
                std::error_code ec;
                if (!(has_expected_files || model.has_multi_file()) ||
                    !std::filesystem::exists(model.local_path(), ec) ||
                    model_folder_is_complete(model, model.local_path())) {
                    return OrphanProbe::kNotOrphan;
                }
                // The folder is incomplete, but a failed completeness scan can
                // also mean a nested directory was unreadable. Only prune when
                // the whole bounded tree could be enumerated.
                if (!folder_tree_is_fully_enumerable(adapter, model.local_path())) {
                    RAC_LOG_WARNING("ModelRegistry",
                                    "Skipping orphan prune for '%s': folder tree is not fully "
                                    "enumerable",
                                    model.id().c_str());
                    return OrphanProbe::kInconclusive;
                }
            } else if (!folder_tree_is_fully_enumerable(adapter, model.local_path())) {
                // No finished artifact at the root, but the folder could still
                // hold one under a hidden or unreadable child directory.
                RAC_LOG_WARNING("ModelRegistry",
                                "Skipping orphan prune for '%s': folder tree is not fully "
                                "enumerable",
                                model.id().c_str());
                return OrphanProbe::kInconclusive;
            }
        } else {
            // Some adapters report a non-directory file as FILE_NOT_FOUND;
            // desktop reports a storage error. Only regular files may use
            // file_exists after a failed directory probe.
            std::error_code ec;
            const bool is_regular_file = std::filesystem::is_regular_file(model.local_path(), ec);
            if (!is_directory_artifact &&
                (is_regular_file || probe_rc == RAC_ERROR_FILE_NOT_FOUND ||
                 probe_rc == RAC_ERROR_DIRECTORY_NOT_FOUND) &&
                adapter->file_exists(model.local_path().c_str(), adapter->user_data) == RAC_TRUE) {
                return OrphanProbe::kNotOrphan;
            }
            if (probe_rc != RAC_ERROR_FILE_NOT_FOUND && probe_rc != RAC_ERROR_DIRECTORY_NOT_FOUND) {
                RAC_LOG_WARNING("ModelRegistry", "Skipping orphan prune for '%s': probe rc=%d",
                                model.id().c_str(), probe_rc);
                return OrphanProbe::kInconclusive;
            }
        }
    } else {
        // Without enumeration we cannot distinguish a model folder from
        // one containing only a manifest or partial download. Preserve it.
        if (is_directory_artifact ||
            rac_path_is_non_empty_directory(model.local_path().c_str()) == RAC_TRUE) {
            RAC_LOG_WARNING("ModelRegistry",
                            "Skipping orphan prune for '%s': directory listing unavailable",
                            model.id().c_str());
            return OrphanProbe::kInconclusive;
        }
        if (adapter->file_exists(model.local_path().c_str(), adapter->user_data) == RAC_TRUE) {
            return OrphanProbe::kNotOrphan;
        }
    }
    return OrphanProbe::kOrphan;
}

// Allocation failure anywhere in the probe sequence is inconclusive.
static OrphanProbe model_path_is_orphan(const rac_platform_adapter_t* adapter,
                                        const ModelInfo& model) {
    try {
        return model_path_is_orphan_impl(adapter, model);
    } catch (const std::bad_alloc&) {
        return OrphanProbe::kInconclusive;
    }
}

// Outcome of one orphan-prune attempt. kDeferred distinguishes an inconclusive
// observation (active artifact writes or a concurrent revision change) from a
// model that is simply not an orphan, so refresh can report the deferral
// instead of silently treating it as nothing to prune.
enum class PruneOutcome {
    kNotOrphan,
    kDeferred,
    kPruned,
    kFailed,
};

// An observation is valid only while both registry metadata and artifact
// writers remain unchanged. The expensive probe never owns either mutex.
static PruneOutcome prune_model_if_unchanged(rac_model_registry_handle_t handle,
                                             const std::string& model_id,
                                             const rac_platform_adapter_t* adapter) {
    if (model_id.empty()) {
        return PruneOutcome::kFailed;
    }
    try {
        ModelInfo snapshot;
        uint64_t registry_revision;
        uint64_t filesystem_revision;
        auto& writes = rac::infra::model_registry::artifact_write_state();
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            std::lock_guard<std::mutex> activity_lock(writes.mutex);
            auto it = handle->models.find(model_id);
            if (it == handle->models.end()) {
                return PruneOutcome::kNotOrphan;
            }
            if (!is_prune_candidate(it->second)) {
                return PruneOutcome::kNotOrphan;
            }
            const bool writes_quiet =
                writes.quiet() && handle->revision != std::numeric_limits<uint64_t>::max();
            try {
                snapshot = model_snapshot_locked(handle, model_id, it->second);
            } catch (const std::bad_alloc&) {
                // Preserve the deferral warning when an allocation failure hits
                // during an active write; non-candidates were excluded above.
                return writes_quiet ? PruneOutcome::kFailed : PruneOutcome::kDeferred;
            }
            if (!is_prune_candidate(snapshot)) {
                return PruneOutcome::kNotOrphan;
            }
            if (!writes_quiet) {
                return PruneOutcome::kDeferred;
            }
            registry_revision = handle->revision;
            filesystem_revision = writes.revision;
        }

        const OrphanProbe probe = model_path_is_orphan(adapter, snapshot);
        if (probe == OrphanProbe::kNotOrphan) {
            return PruneOutcome::kNotOrphan;
        }
        if (probe == OrphanProbe::kInconclusive) {
            // Only a probe that overlapped a concurrent change is deferred;
            // otherwise there is nothing to prune.
            std::lock_guard<std::mutex> lock(handle->mutex);
            std::lock_guard<std::mutex> activity_lock(writes.mutex);
            if (!writes.quiet() || handle->revision != registry_revision ||
                writes.revision != filesystem_revision) {
                return PruneOutcome::kDeferred;
            }
            return PruneOutcome::kNotOrphan;
        }
        const std::string missing_path = snapshot.local_path();
        // The clock is a platform callback too. Read it before reacquiring locks.
        const int64_t updated_at = rac_get_current_time_ms();
        snapshot.clear_local_path();
        snapshot.set_updated_at_unix_ms(updated_at);
        overwrite_download_state_from_local_path(&snapshot);
        auto* files =
            snapshot.has_multi_file() ? snapshot.mutable_multi_file()->mutable_files() : nullptr;
        if (snapshot.has_single_file() && snapshot.single_file().has_expected_files()) {
            files = snapshot.mutable_single_file()->mutable_expected_files()->mutable_files();
        } else if (snapshot.has_archive() && snapshot.archive().has_expected_files()) {
            files = snapshot.mutable_archive()->mutable_expected_files()->mutable_files();
        }
        if (files) {
            for (ModelFileDescriptor& file : *files) {
                file.clear_local_path();
            }
        }

        // Single lock order: registry -> activity. Writers never hold the
        // activity mutex while calling the registry or doing I/O. Holding it
        // through commit prevents a writer starting after the final comparison.
        bool committed;
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            std::lock_guard<std::mutex> activity_lock(writes.mutex);
            auto it = handle->models.find(model_id);
            if (it == handle->models.end() || !it->second->local_path) {
                return PruneOutcome::kNotOrphan;
            }
            if (missing_path != it->second->local_path || handle->revision != registry_revision ||
                !writes.quiet() || writes.revision != filesystem_revision) {
                return PruneOutcome::kDeferred;
            }
            committed =
                commit_pruned_download_locked(handle, model_id, it->second, updated_at, snapshot,
                                              [](const ModelInfo& candidate, std::string* bytes) {
                                                  return candidate.SerializeToString(bytes);
                                              });
        }
        if (!committed) {
            RAC_LOG_WARNING("ModelRegistry",
                            "Failed to persist orphan prune for '%s'; state preserved",
                            model_id.c_str());
            return PruneOutcome::kFailed;
        }
        return PruneOutcome::kPruned;
    } catch (const std::bad_alloc&) {
        return PruneOutcome::kFailed;
    }
}

struct OrphanPruneOutcome {
    int32_t pruned = 0;
    int32_t deferred = 0;
};

// Clear registry state for downloaded models whose recorded artifact path no
// longer exists. This intentionally never removes files; it only reconciles
// the registry with the platform filesystem.
OrphanPruneOutcome prune_orphans_via_platform_adapter(rac_model_registry_handle_t handle) {
    OrphanPruneOutcome outcome;
    if (!handle) {
        return outcome;
    }
    const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
    if (!adapter || !adapter->file_exists) {
        return outcome;
    }

    std::vector<std::string> model_ids;
    {
        std::lock_guard<std::mutex> lock(handle->mutex);
        // Include platform-hidden models. Capture a fresh observation per ID,
        // since our own commits also advance the handle-wide revision.
        model_ids.reserve(handle->models.size());
        for (const auto& [model_id, model_info] : handle->models) {
            model_ids.push_back(model_id);
        }
    }

    for (const std::string& model_id : model_ids) {
        switch (prune_model_if_unchanged(handle, model_id, adapter)) {
            case PruneOutcome::kPruned:
                ++outcome.pruned;
                RAC_LOG_INFO("ModelRegistry", "Pruned vanished download for '%s'",
                             model_id.c_str());
                break;
            case PruneOutcome::kDeferred:
                ++outcome.deferred;
                RAC_LOG_DEBUG("ModelRegistry",
                              "Orphan prune deferred for '%s': model artifacts or registry "
                              "state changed concurrently",
                              model_id.c_str());
                break;
            case PruneOutcome::kFailed:
            case PruneOutcome::kNotOrphan:
                break;
        }
    }
    return outcome;
}
#endif  // RAC_HAVE_PROTOBUF

}  // namespace rac::infra::model_registry::detail

rac_result_t rac_model_registry_refresh_proto(rac_model_registry_handle_t handle,
                                              const uint8_t* request_proto_bytes,
                                              size_t request_proto_size,
                                              rac_proto_buffer_t* out_result) {
    if (!out_result) {
        return RAC_ERROR_INVALID_ARGUMENT;
    }
#ifndef RAC_HAVE_PROTOBUF
    (void)handle;
    (void)request_proto_bytes;
    (void)request_proto_size;
    return rac_proto_buffer_set_error(out_result, RAC_ERROR_FEATURE_NOT_AVAILABLE,
                                      "protobuf runtime is not available");
#else
    if (!handle) {
        return proto_buffer_error(out_result, RAC_ERROR_INVALID_ARGUMENT,
                                  "registry handle is required");
    }

    ModelRegistryRefreshRequest request;
    rac_result_t parse_rc =
        parse_proto_message_bytes(request_proto_bytes, request_proto_size, &request,
                                  "ModelRegistryRefreshRequest", out_result);
    if (parse_rc != RAC_SUCCESS) {
        return parse_rc;
    }

    // Remote catalog fetch (inlined — the former rac_model_registry_refresh
    // struct-opts entry point did only this; rescan_local / prune_orphans were
    // already no-ops there and the actual filesystem rescan runs below via the
    // platform adapter). The assignment manager delegates HTTP to whatever
    // transport the SDK wired up.
    rac_result_t refresh_rc = RAC_SUCCESS;
    RefreshWarningCollector listing_warnings;
    const rac::auth::Session session = rac::auth::start_session();
    const auto is_account_gone = [&] {
        return request.include_remote_catalog() && session != rac::auth::current_session();
    };
    const auto cancel = [out_result] {
        ModelRegistryRefreshResult result;
        rac::foundation::populate_sdk_error(result.mutable_error(), RAC_ERROR_CANCELLED);
        return serialize_proto_to_buffer(result, out_result);
    };
    if (request.include_remote_catalog()) {
        rac_model_info_t** remote_models = nullptr;
        size_t remote_count = 0;
        rac_result_t remote_rc =
            rac_model_assignment_fetch(RAC_TRUE, &remote_models, &remote_count);
        if (remote_rc == RAC_SUCCESS) {
            RAC_LOG_INFO("ModelRegistry", "Remote catalog refreshed (%zu models)", remote_count);
            if (remote_models) {
                rac_model_info_array_free(remote_models, remote_count);
            }
        } else {
            RAC_LOG_WARNING("ModelRegistry", "Remote catalog refresh failed: %d", remote_rc);
            refresh_rc = remote_rc;
        }
        if (is_account_gone()) {
            // In Flutter the file callbacks can belong to another isolate by now, and calling them
            // from this one ends the process.
            return cancel();
        }
    }

    // Platform-adapter-backed local rescan: when the request asked for
    // rescan_local and the SDK has wired up file_list_directory on the
    // platform adapter, walk the canonical model folders and link registered
    // entries to their downloads. Falls back to the legacy warning when the
    // callback is NULL so older SDK builds keep working without changes.
    int32_t adapter_rescan_linked = 0;
    int32_t manifest_restored = 0;
    bool adapter_rescan_ran = false;
    bool orphan_prune_deferred = false;
    if (request.rescan_local()) {
        const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
        if (adapter && adapter->file_list_directory) {
            // First restore un-seeded models from durable folder manifests
            // (ad-hoc URL / HF pulls from previous runs), then relink the
            // re-seeded catalog entries.
            manifest_restored = restore_models_from_folder_manifests(handle, &listing_warnings);
            adapter_rescan_linked = rescan_local_via_platform_adapter(handle, &listing_warnings);
            adapter_rescan_ran = true;
            // Emit warning logs before the rescan summary and any later
            // cancellation early-return so each collected warning is logged
            // exactly once in deterministic order.
            listing_warnings.finalize();
            // discovered_count/updated_count (derivations of these two
            // figures) were reserved off ModelRegistryRefreshResult; log
            // them instead of silently dropping the diagnostic.
            RAC_LOG_INFO("ModelRegistry",
                         "Refresh rescan: manifest_restored=%d adapter_rescan_linked=%d",
                         manifest_restored, adapter_rescan_linked);
        }
    }

    if (request.prune_orphans()) {
        const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
        if (adapter && adapter->file_exists) {
            const OrphanPruneOutcome prune = prune_orphans_via_platform_adapter(handle);
            RAC_LOG_INFO("ModelRegistry", "Refresh pruned %d vanished downloads", prune.pruned);
            orphan_prune_deferred = prune.deferred > 0;
        }
    }

    if (is_account_gone()) {
        return cancel();
    }

    std::vector<ModelInfo> models;
    {
        std::lock_guard<std::mutex> lock(handle->mutex);
        models = collect_model_snapshots_locked(handle);
    }
    if (request.has_query()) {
        std::vector<ModelInfo> filtered;
        for (const ModelInfo& model : models) {
            if (model_matches_query(model, request.query())) {
                filtered.push_back(model);
            }
        }
        sort_query_results(request.query(), &filtered);
        models = std::move(filtered);
    }
    // registered_count/updated_count/discovered_count/pruned_count/
    // downloaded_count/available_count/error_count were all reserved off
    // ModelRegistryRefreshResult: pure derivations over `models` with no
    // remaining consumer. `models`/refreshed_at_unix_ms/warnings/error are
    // the only fields that survive.
    ModelRegistryRefreshResult result;
    result.set_refreshed_at_unix_ms(rac_get_current_time_ms());
    if (refresh_rc != RAC_SUCCESS) {
        rac::foundation::populate_sdk_error(result.mutable_error(), refresh_rc);
    }
    if (request.rescan_local() && !adapter_rescan_ran) {
        result.add_warnings(
            "rescan_local requires platform filesystem callbacks in the C ABI refresh path");
    }
    if (request.prune_orphans()) {
        const rac_platform_adapter_t* adapter = rac_get_platform_adapter();
        if (!adapter || !adapter->file_exists) {
            result.add_warnings(
                "prune_orphans requires the platform file_exists callback "
                "in the C ABI refresh path");
        }
    }
    if (orphan_prune_deferred) {
        result.add_warnings(
            "orphan pruning was deferred: model artifacts or registry state changed concurrently");
    }
    if (!request.catalog_uri().empty()) {
        result.add_warnings(
            "catalog_uri transport is platform-owned and was not executed by commons");
    }
    listing_warnings.finalize();
    for (const std::string& warning : listing_warnings.warnings()) {
        result.add_warnings(warning);
    }
    move_models_to_list(&models, result.mutable_models());
    return serialize_proto_to_buffer(result, out_result);
#endif
}

rac_artifact_type_kind_t rac_model_infer_artifact_type(const char* url, rac_model_format_t format) {
    // Infer from URL extension
    if (url) {
        size_t len = strlen(url);

        if (len > 4 && strcmp(url + len - 4, ".zip") == 0) {
            return RAC_ARTIFACT_KIND_ARCHIVE;
        }
        if (len > 4 && strcmp(url + len - 4, ".tar") == 0) {
            return RAC_ARTIFACT_KIND_ARCHIVE;
        }
        if (len > 7 && strcmp(url + len - 7, ".tar.gz") == 0) {
            return RAC_ARTIFACT_KIND_ARCHIVE;
        }
        if (len > 4 && strcmp(url + len - 4, ".tgz") == 0) {
            return RAC_ARTIFACT_KIND_ARCHIVE;
        }
    }

    // Default to single file for most formats
    switch (format) {
        case RAC_MODEL_FORMAT_GGUF:
        case RAC_MODEL_FORMAT_ONNX:
        case RAC_MODEL_FORMAT_BIN:
            return RAC_ARTIFACT_KIND_SINGLE_FILE;
        default:
            return RAC_ARTIFACT_KIND_SINGLE_FILE;
    }
}

// =============================================================================
// FETCH ASSIGNMENTS — Unified cross-SDK entry point (Web WASM)
// =============================================================================

rac_result_t rac_model_registry_fetch_assignments(rac_bool_t force_refresh,
                                                  rac_model_info_t*** out_models,
                                                  size_t* out_count) {
    // Initialise caller outputs to safe defaults.
    if (out_models)
        *out_models = nullptr;
    if (out_count)
        *out_count = 0;

    // Delegate to the model assignment layer which handles caching, HTTP, and
    // JSON parsing.  If callbacks have not been set yet (e.g. offline WASM),
    // rac_model_assignment_fetch returns RAC_SUCCESS with zero models — that
    // is the correct behaviour for the Web SDK's offline path.
    rac_model_info_t** models = nullptr;
    size_t count = 0;

    rac_result_t rc = rac_model_assignment_fetch(force_refresh, &models, &count);
    if (rc != RAC_SUCCESS) {
        RAC_LOG_WARNING("ModelRegistry", "rac_model_registry_fetch_assignments: fetch returned %d",
                        rc);
        return rc;
    }

    if (out_models)
        *out_models = models;
    else
        rac_model_info_array_free(models, count);  // caller doesn't want the array

    if (out_count)
        *out_count = count;

    RAC_LOG_INFO("ModelRegistry", "rac_model_registry_fetch_assignments: fetched %zu models",
                 count);
    return RAC_SUCCESS;
}

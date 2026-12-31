/*
 * Copyright 2026 RunAnywhere SDK
 * SPDX-License-Identifier: Apache-2.0
 *
 * ModelRegistry extension for CppBridge.
 * Provides direct access to the C++ model registry.
 *
 * Mirrors iOS CppBridge+ModelRegistry.swift architecture:
 * - Uses the global C++ model registry directly via JNI
 * - NO Kotlin-side caching - everything is in C++
 * - Service providers in C++ look up models from this registry
 */

package com.runanywhere.sdk.foundation.bridge.extensions

import com.runanywhere.sdk.foundation.bridge.withNativeProtoFailure
import com.runanywhere.sdk.foundation.errors.SDKException
import com.runanywhere.sdk.native.bridge.RunAnywhereBridge
import ai.runanywhere.proto.v1.ErrorCategory as ProtoErrorCategory
import ai.runanywhere.proto.v1.ErrorCode as ProtoErrorCode
import ai.runanywhere.proto.v1.InferenceFramework as ProtoInferenceFramework
import ai.runanywhere.proto.v1.ModelDiscoveryRequest as ProtoModelDiscoveryRequest
import ai.runanywhere.proto.v1.ModelDiscoveryResult as ProtoModelDiscoveryResult
import ai.runanywhere.proto.v1.ModelImportRequest as ProtoModelImportRequest
import ai.runanywhere.proto.v1.ModelImportResult as ProtoModelImportResult
import ai.runanywhere.proto.v1.ModelInfo as ProtoModelInfo
import ai.runanywhere.proto.v1.ModelInfoList as ProtoModelInfoList
import ai.runanywhere.proto.v1.ModelQuery as ProtoModelQuery
import ai.runanywhere.proto.v1.ModelRegistryRefreshRequest as ProtoModelRegistryRefreshRequest
import ai.runanywhere.proto.v1.ModelRegistryRefreshResult as ProtoModelRegistryRefreshResult
import ai.runanywhere.proto.v1.RegisterModelFromUrlRequest as ProtoRegisterModelFromUrlRequest
import ai.runanywhere.proto.v1.RegisterMultiFileModelRequest as ProtoRegisterMultiFileModelRequest

/**
 * Model registry bridge that provides direct access to the C++ model registry.
 *
 * IMPORTANT: This does NOT maintain a Kotlin-side cache. All models are stored
 * in the C++ registry (rac_model_registry) so that C++ service providers can
 * find models when loading. This mirrors the Swift SDK architecture.
 *
 * Usage:
 * - Register models during SDK initialization via [registerModel]
 * - C++ backends will use these models when loading
 * - Download status is updated via [updateDownloadStatus]
 */
object CppBridgeModelRegistry {
    private const val TAG = "CppBridge/CppBridgeModelRegistry"

    /**
     * Inference framework constants matching C++ RAC_FRAMEWORK_* values.
     * IMPORTANT: Must match rac_model_types.h exactly!
     *
     * Used by JNI surfaces that accept `rac_inference_framework_t` values.
     */
    object Framework {
        const val ONNX = 0 // RAC_FRAMEWORK_ONNX
        const val LLAMACPP = 1 // RAC_FRAMEWORK_LLAMACPP
        const val FOUNDATION_MODELS = 2 // RAC_FRAMEWORK_FOUNDATION_MODELS
        const val SYSTEM_TTS = 3 // RAC_FRAMEWORK_SYSTEM_TTS
        const val FLUID_AUDIO = 4 // RAC_FRAMEWORK_FLUID_AUDIO
        const val BUILTIN = 5 // RAC_FRAMEWORK_BUILTIN
        const val NONE = 6 // RAC_FRAMEWORK_NONE
        const val MLX = 7 // RAC_FRAMEWORK_MLX
        const val COREML = 8 // RAC_FRAMEWORK_COREML
        const val SHERPA = 12 // RAC_FRAMEWORK_SHERPA (Sherpa-ONNX speech engine)
        const val QHEXRT = 13 // RAC_FRAMEWORK_QHEXRT (Qualcomm Hexagon NPU)
        const val UNKNOWN = 99 // RAC_FRAMEWORK_UNKNOWN
    }

    // Public API — mirrors Swift CppBridge.ModelRegistry

    /**
     * Save model to C++ registry.
     *
     * This stores the model in the C++ registry so that C++ service providers
     * (like LlamaCPP) can find it when loading models.
     *
     * @param model The model info to save
     * @throws RuntimeException if save fails
     */
    fun save(model: ProtoModelInfo) {
        val result = registerProto(model)

        if (result != RunAnywhereBridge.RAC_SUCCESS) {
            log(CppBridgePlatformAdapter.LogLevel.ERROR, "Failed to save model: ${model.id}, error=$result")
            throw RuntimeException("Failed to save model to C++ registry: $result")
        }

        log(CppBridgePlatformAdapter.LogLevel.DEBUG, "Model saved to C++ registry: ${model.id}")
    }

    /**
     * Update existing model metadata in the C++ registry.
     *
     * Mirrors Swift `CppBridge.ModelRegistry.update(_:)`.
     *
     * @param model The model info to update.
     * @throws SDKException if the registry is unavailable or the model is not found.
     */
    fun update(model: ProtoModelInfo) {
        val result = updateProto(model)

        if (result != RunAnywhereBridge.RAC_SUCCESS) {
            throw SDKException.modelNotFound(model.id)
        }

        log(CppBridgePlatformAdapter.LogLevel.DEBUG, "Model updated via proto registry: ${model.id}")
    }

    /**
     * Get model info from C++ registry.
     *
     * @param modelId The model ID
     * @return ModelInfo or null if not found
     */
    fun get(modelId: String): ProtoModelInfo? = getProto(modelId)

    /**
     * Get all models from C++ registry.
     *
     * @return List of all models
     */
    fun getAll(): List<ProtoModelInfo> = listProto()?.models.orEmpty()

    /**
     * Get downloaded models from C++ registry.
     *
     * @return List of downloaded models
     */
    fun getDownloaded(): List<ProtoModelInfo> = listDownloadedProto()?.models.orEmpty()

    /**
     * Get models filtered to the requested inference frameworks.
     *
     * Mirrors Swift `CppBridge.ModelRegistry.getByFrameworks(_:)`. Derives from
     * [getAll] + Kotlin-side filter (no dedicated JNI thunk).
     *
     * @param frameworks The frameworks to filter by. Empty list returns empty result.
     * @return Models whose [ProtoModelInfo.framework] is contained in [frameworks].
     */
    fun getByFrameworks(frameworks: List<ProtoInferenceFramework>): List<ProtoModelInfo> {
        if (frameworks.isEmpty()) return emptyList()
        val frameworkSet = frameworks.toSet()
        return getAll().filter { it.framework in frameworkSet }
    }

    /**
     * Query registered models using the generated ModelQuery proto.
     */
    fun query(query: ProtoModelQuery): ProtoModelInfoList =
        queryProto(query) ?: ProtoModelInfoList()

    /**
     * List downloaded models using the generated ModelInfoList proto result.
     */
    fun listDownloaded(): ProtoModelInfoList =
        listDownloadedProto() ?: ProtoModelInfoList()

    /**
     * Refresh registered models through the generated ModelRegistryRefresh proto ABI.
     *
     * Logs every warning carried by the decoded result at WARN before returning it.
     */
    fun refresh(request: ProtoModelRegistryRefreshRequest): ProtoModelRegistryRefreshResult? =
        refreshProto(request)?.also { result ->
            for (warning in result.warnings) {
                log(
                    CppBridgePlatformAdapter.LogLevel.WARN,
                    "Model registry refresh warning: $warning",
                )
            }
        }

    /**
     * Discover downloaded models on the file system and link them into the
     * registry. Mirrors Swift `CppBridge.ModelRegistry.discoverDownloadedModels(_:)`.
     *
     * Uses the canonical [ProtoModelDiscoveryRequest] / [ProtoModelDiscoveryResult]
     * proto ABI (`rac_model_registry_discover_proto`). On failure (native
     * operation failure, deserialization issue, etc.) returns a result whose
     * `error` submessage carries the failure reason.
     *
     * @param request The discovery request. Defaults to the same configuration
     *                Swift uses for SDK-init discovery (recursive, link downloaded,
     *                include user imports, downloaded-only query).
     */
    fun discoverDownloadedModels(
        request: ProtoModelDiscoveryRequest = defaultDiscoveryRequest(),
    ): ProtoModelDiscoveryResult {
        val bytes =
            try {
                withNativeProtoFailure {
                    RunAnywhereBridge.racModelRegistryDiscoverProto(
                        ProtoModelDiscoveryRequest.ADAPTER.encode(request),
                    )
                }
            } catch (e: SDKException) {
                return ProtoModelDiscoveryResult(error = e.error)
            } ?: return ProtoModelDiscoveryResult(
                error =
                    ai.runanywhere.proto.v1.SDKError(
                        code = ProtoErrorCode.ERROR_CODE_UNKNOWN,
                        category = ProtoErrorCategory.ERROR_CATEGORY_COMPONENT,
                        message = "Native registry returned no response for discoverProto",
                    ),
            )

        return try {
            val result = ProtoModelDiscoveryResult.ADAPTER.decode(bytes)
            // `linked_count`/`scanned_count` are deleted outright
            // (idl/model_types.proto): the result now only carries
            // `discovered_models`/`warnings`/`error`, so the discovered
            // count is read from the list directly. Mirrors Swift's
            // `CppBridge+ModelRegistry.swift`.
            log(
                CppBridgePlatformAdapter.LogLevel.INFO,
                "Discovery complete via proto: ${result.discovered_models.size} models discovered",
            )
            result
        } catch (e: Exception) {
            log(CppBridgePlatformAdapter.LogLevel.WARN, "Discovery proto decode failed: ${e.message}")
            ProtoModelDiscoveryResult(
                error =
                    ai.runanywhere.proto.v1.SDKError(
                        code = ProtoErrorCode.ERROR_CODE_UNKNOWN,
                        category = ProtoErrorCategory.ERROR_CATEGORY_COMPONENT,
                        message = "Failed to decode ModelDiscoveryResult proto: ${e.message}",
                    ),
            )
        }
    }

    /**
     * Canonical single-call URL → saved [ProtoModelInfo] via the
     * `rac_register_model_from_url_proto` C ABI. Mirrors Swift
     * `RunAnywhere.registerModelFromUrl(_:)`.
     *
     * Commons performs the full build-and-save flow (URL → ModelInfoMakeRequest
     * → registry save) and returns the persisted [ProtoModelInfo].
     */
    fun registerModelFromUrl(request: ProtoRegisterModelFromUrlRequest): ProtoModelInfo? {
        val bytes =
            withNativeProtoFailure {
                RunAnywhereBridge.racRegisterModelFromUrlProto(
                    ProtoRegisterModelFromUrlRequest.ADAPTER.encode(request),
                )
            } ?: return null

        return decodeProtoModel(bytes)
    }

    /**
     * Canonical multi-file registration (VLM gguf+mmproj pairs, embedding
     * model+vocab sets) via the `rac_register_multi_file_model_proto` C ABI.
     * Mirrors Swift `CppBridge.ModelRegistry.registerMultiFile(_:)` — commons
     * builds the MultiFileArtifact ModelInfo and persists it with
     * merge-on-reseed semantics.
     */
    fun registerMultiFileModel(request: ProtoRegisterMultiFileModelRequest): ProtoModelInfo? {
        val bytes =
            withNativeProtoFailure {
                RunAnywhereBridge.racRegisterMultiFileModelProto(
                    ProtoRegisterMultiFileModelRequest.ADAPTER.encode(request),
                )
            } ?: return null

        return decodeProtoModel(bytes)
    }

    /**
     * Import platform-normalized local model metadata through the generated
     * registry import contract. Mirrors Swift
     * `CppBridge.ModelRegistry.importModel(_:)`.
     *
     * Backed by `rac_model_registry_import_proto`. Kotlin supplies stable paths
     * after download/file-picker work; commons owns the registry merge.
     *
     * @param request The import request describing the model and source path.
     * @return The serialized import result from commons.
     * @throws SDKException if the native operation fails or the response
     *         cannot be decoded.
     */
    fun importModel(request: ProtoModelImportRequest): ProtoModelImportResult {
        val bytes =
            withNativeProtoFailure {
                RunAnywhereBridge.racModelRegistryImportProto(
                    ProtoModelImportRequest.ADAPTER.encode(request),
                )
            } ?: throw SDKException.make(
                code = ProtoErrorCode.ERROR_CODE_PROCESSING_FAILED,
                message = "$TAG: Native registry returned no response for importProto",
                category = ProtoErrorCategory.ERROR_CATEGORY_INTERNAL,
            )

        return try {
            ProtoModelImportResult.ADAPTER.decode(bytes)
        } catch (e: Exception) {
            throw SDKException.make(
                code = ProtoErrorCode.ERROR_CODE_PROCESSING_FAILED,
                message = "$TAG: Failed to decode ModelImportResult proto: ${e.message}",
                category = ProtoErrorCategory.ERROR_CATEGORY_INTERNAL,
                cause = e,
            )
        }
    }

    /**
     * Remove model from C++ registry.
     *
     * @param modelId The model ID
     * @return true if removed successfully
     */
    fun remove(modelId: String): Boolean {
        return removeProto(modelId) == RunAnywhereBridge.RAC_SUCCESS
    }

    /**
     * Update download status in C++ registry (in-memory only).
     *
     * Commons owns `updated_at_unix_ms` via
     * `rac_model_registry_update_download_status` — platforms must not stamp
     * the clock before `update_proto`.
     *
     * @param modelId The model ID
     * @param localPath The local path (or null to clear download)
     * @return true if updated successfully
     */
    fun updateDownloadStatus(modelId: String, localPath: String?): Boolean {
        log(
            CppBridgePlatformAdapter.LogLevel.DEBUG,
            "Updating download status: $modelId -> ${localPath ?: "null"}",
        )
        val result = RunAnywhereBridge.racModelRegistryUpdateDownloadStatus(modelId, localPath)
        if (result == RunAnywhereBridge.RAC_SUCCESS) {
            return true
        }
        log(
            CppBridgePlatformAdapter.LogLevel.WARN,
            "Commons download status update failed for $modelId: $result",
        )
        return false
    }

    /**
     * Update last-used timestamp for a model.
     *
     * Commons owns `last_used_at_unix_ms` via
     * `rac_model_registry_update_last_used`. `usage_count` (tag 35) remains
     * reserved off the wire. Mirrors Swift
     * `CppBridge.ModelRegistry.updateLastUsed(modelId:)`.
     *
     * @param modelId The model ID whose usage metadata should be touched.
     * @throws SDKException if the model is not found in the registry.
     */
    fun updateLastUsed(modelId: String) {
        val result = RunAnywhereBridge.racModelRegistryUpdateLastUsed(modelId)
        if (result != RunAnywhereBridge.RAC_SUCCESS) {
            throw SDKException.modelNotFound(modelId)
        }
    }

    // Proto ABI

    private fun registerProto(model: ProtoModelInfo): Int =
        RunAnywhereBridge.racModelRegistryRegisterProto(ProtoModelInfo.ADAPTER.encode(model))

    private fun updateProto(model: ProtoModelInfo): Int =
        RunAnywhereBridge.racModelRegistryUpdateProto(ProtoModelInfo.ADAPTER.encode(model))

    private fun getProto(modelId: String): ProtoModelInfo? {
        val bytes = RunAnywhereBridge.racModelRegistryGetProto(modelId) ?: return null

        return decodeProtoModel(bytes)
    }

    private fun listProto(): ProtoModelInfoList? {
        val bytes = RunAnywhereBridge.racModelRegistryListProto() ?: return null

        return try {
            ProtoModelInfoList.ADAPTER.decode(bytes)
        } catch (e: Exception) {
            log(CppBridgePlatformAdapter.LogLevel.WARN, "Failed to decode ModelInfoList proto: ${e.message}")
            null
        }
    }

    private fun queryProto(query: ProtoModelQuery): ProtoModelInfoList? {
        val bytes =
            RunAnywhereBridge.racModelRegistryQueryProto(ProtoModelQuery.ADAPTER.encode(query))
                ?: return null

        return decodeModelInfoList(bytes, "ModelQuery")
    }

    private fun listDownloadedProto(): ProtoModelInfoList? {
        val bytes = RunAnywhereBridge.racModelRegistryListDownloadedProto() ?: return null

        return decodeModelInfoList(bytes, "downloaded ModelInfoList")
    }

    /**
     * Run a native registry refresh and decode its result.
     *
     * Returns null when the bridge supplies no bytes or decoding fails. Native
     * operation failures propagate as [SDKException] before decoding begins.
     */
    private fun refreshProto(request: ProtoModelRegistryRefreshRequest): ProtoModelRegistryRefreshResult? {
        val bytes =
            withNativeProtoFailure {
                RunAnywhereBridge.racModelRegistryRefreshProto(
                    ProtoModelRegistryRefreshRequest.ADAPTER.encode(request),
                )
            } ?: return null

        return try {
            ProtoModelRegistryRefreshResult.ADAPTER.decode(bytes)
        } catch (e: Exception) {
            log(CppBridgePlatformAdapter.LogLevel.WARN, "Failed to decode ModelRegistryRefreshResult proto: ${e.message}")
            null
        }
    }

    private fun removeProto(modelId: String): Int =
        RunAnywhereBridge.racModelRegistryRemoveProto(modelId)

    /** Decode a native model record, logging malformed payloads and returning null. */
    private fun decodeProtoModel(bytes: ByteArray): ProtoModelInfo? =
        try {
            ProtoModelInfo.ADAPTER.decode(bytes)
        } catch (e: Exception) {
            log(CppBridgePlatformAdapter.LogLevel.WARN, "Failed to decode ModelInfo proto: ${e.message}")
            null
        }

    /** Decode a native model list; [label] identifies malformed responses in logs. */
    private fun decodeModelInfoList(bytes: ByteArray, label: String): ProtoModelInfoList? =
        try {
            ProtoModelInfoList.ADAPTER.decode(bytes)
        } catch (e: Exception) {
            log(CppBridgePlatformAdapter.LogLevel.WARN, "Failed to decode $label proto: ${e.message}")
            null
        }

    /**
     * Default discovery request matching Swift's `defaultDiscoveryRequest()` —
     * recursive scan that links downloaded models and includes user imports,
     * filtered to downloaded-only entries.
     */
    private fun defaultDiscoveryRequest(): ProtoModelDiscoveryRequest =
        ProtoModelDiscoveryRequest(
            recursive = true,
            link_downloaded = true,
            include_user_imports = true,
            query = ProtoModelQuery(downloaded_only = true),
        )

    // Logging

    // Log levels share the single source of truth in
    // CppBridgePlatformAdapter.LogLevel (Int consts mirroring RAC_LOG_LEVEL_*),
    // rather than a private enum copy that just re-maps onto it.
    private fun log(level: Int, message: String) {
        CppBridgePlatformAdapter.logCallback(level, TAG, message)
    }
}

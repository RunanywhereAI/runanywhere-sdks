/*
 * Copyright 2026 RunAnywhere SDK
 * SPDX-License-Identifier: Apache-2.0
 */

package com.runanywhere.sdk.foundation.bridge.extensions

import ai.runanywhere.proto.v1.DownloadCancelRequest
import ai.runanywhere.proto.v1.DownloadCancelResult
import ai.runanywhere.proto.v1.DownloadPlanRequest
import ai.runanywhere.proto.v1.DownloadPlanResult
import ai.runanywhere.proto.v1.DownloadProgress
import ai.runanywhere.proto.v1.DownloadStartRequest
import ai.runanywhere.proto.v1.DownloadStartResult
import com.runanywhere.sdk.foundation.bridge.withNativeProtoFailure
import com.runanywhere.sdk.native.bridge.NativeProtoProgressListener
import com.runanywhere.sdk.native.bridge.RunAnywhereBridge
import com.squareup.wire.Message
import com.squareup.wire.ProtoAdapter

private fun <M : Message<M, *>> decodeOrNull(
    adapter: ProtoAdapter<M>,
    bytes: ByteArray?,
    operation: String,
): M? {
    if (bytes == null) return null
    return try {
        adapter.decode(bytes)
    } catch (e: Exception) {
        CppBridgePlatformAdapter.logCallback(
            CppBridgePlatformAdapter.LogLevel.WARN,
            "CppBridgeDownload",
            "Failed to decode $operation result: ${e.message}",
        )
        null
    }
}

/**
 * Runs a caller-supplied listener from a native callback. Such callbacks often run on a
 * native thread with no Java caller to receive an exception, so log it and return [fallback].
 */
internal inline fun <T> invokeListener(
    operation: String,
    fallback: T,
    block: () -> T,
): T =
    try {
        block()
    } catch (e: Exception) {
        CppBridgePlatformAdapter.logCallback(
            CppBridgePlatformAdapter.LogLevel.ERROR,
            "CppBridgeListener",
            "$operation listener threw ${e::class.java.name}: ${e.message}",
        )
        fallback
    }

/**
 * Thin generated-proto facade over the canonical download workflow ABI.
 *
 * Mirrors iOS [CppBridge+Download.swift](../../../../../../../../../../../../bindings/swift/Sources/RunAnywhere/Foundation/Bridge/Extensions/CppBridge+Download.swift).
 */
object CppBridgeDownload {
    /**
     * Registers the process-wide download progress listener, or clears it when [onProgress] is null.
     *
     * [onProgress] runs on a native download thread. It may call download APIs such as [start] and
     * [cancel]; progress emitted by those calls before they return is queued and delivered after
     * [onProgress] returns. Cancelling a running download from inside [onProgress] is accepted
     * without waiting for the worker; the download finishes cancelling after [onProgress] returns.
     * Calling [setProgressCallback] from inside [onProgress] returns an
     * error and leaves the current listener registered. An exception thrown by [onProgress] is
     * logged and dropped, and later progress updates still arrive.
     */
    fun setProgressCallback(onProgress: ((DownloadProgress) -> Boolean)?): Int {
        val listener =
            onProgress?.let {
                NativeProtoProgressListener { bytes ->
                    val progress = decodeOrNull(DownloadProgress.ADAPTER, bytes, "downloadProgressCallback")
                    progress != null && invokeListener("downloadProgressCallback", false) { it(progress) }
                }
            }
        return RunAnywhereBridge.racDownloadSetProgressProtoCallback(listener)
    }

    fun plan(request: DownloadPlanRequest): DownloadPlanResult? =
        decodeOrNull(
            DownloadPlanResult.ADAPTER,
            withNativeProtoFailure { RunAnywhereBridge.racDownloadPlanProto(DownloadPlanRequest.ADAPTER.encode(request)) },
            "downloadPlan",
        )

    fun start(request: DownloadStartRequest): DownloadStartResult? =
        decodeOrNull(
            DownloadStartResult.ADAPTER,
            withNativeProtoFailure { RunAnywhereBridge.racDownloadStartProto(DownloadStartRequest.ADAPTER.encode(request)) },
            "downloadStart",
        )

    fun cancel(request: DownloadCancelRequest): DownloadCancelResult? =
        decodeOrNull(
            DownloadCancelResult.ADAPTER,
            withNativeProtoFailure { RunAnywhereBridge.racDownloadCancelProto(DownloadCancelRequest.ADAPTER.encode(request)) },
            "downloadCancel",
        )

    // resume(_:) is deleted: DownloadResumeRequest/Result were removed
    // outright (idl/download_service.proto) -- rac_download_resume_proto is
    // a retired stub in commons; rac_download_start_proto resumes
    // automatically now. Mirrors Swift's CppBridge+Download.swift.

    fun pollProgress(request: ai.runanywhere.proto.v1.DownloadSubscribeRequest): DownloadProgress? =
        decodeOrNull(
            DownloadProgress.ADAPTER,
            withNativeProtoFailure {
                RunAnywhereBridge.racDownloadProgressPollProto(
                    ai.runanywhere.proto.v1.DownloadSubscribeRequest.ADAPTER
                        .encode(request),
                )
            },
            "downloadProgressPoll",
        )
}

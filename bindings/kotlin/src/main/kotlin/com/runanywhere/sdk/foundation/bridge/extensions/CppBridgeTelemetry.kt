/*
 * Copyright 2026 RunAnywhere SDK
 * SPDX-License-Identifier: Apache-2.0
 *
 * Telemetry bridge extension for CppBridge.
 *
 * Mirrors Swift's `CppBridge+Telemetry.swift`. C++ owns event logic,
 * JSON serialization, and batching; Kotlin only provides:
 *   - the native telemetry-manager lifecycle (create/destroy/flush),
 *   - the HTTP callback that C++ uses to drain queued events to the
 *     backend — routed through [HTTPClientAdapter] (W2-6).
 *
 * The previous ~600 LOC of bespoke HTTP transport, header parsing, dev-
 * config-aware URL resolution, and listener / interceptor surface has
 * been deleted. All dev-config queries now live in [CppBridgeDevConfig];
 * all HTTP transport routes through [HTTPClientAdapter].
 */

package com.runanywhere.sdk.foundation.bridge.extensions

import com.runanywhere.sdk.foundation.bridge.HTTPClientAdapter
import com.runanywhere.sdk.foundation.constants.SDKConstants
import com.runanywhere.sdk.native.bridge.RunAnywhereBridge
import com.runanywhere.sdk.public.configuration.SDKEnvironment
import com.runanywhere.sdk.public.configuration.cEnvironment
import com.runanywhere.sdk.public.configuration.description
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.joinAll
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking

/**
 * Telemetry bridge — owns the native `rac_telemetry_manager_*` handle
 * and forwards the HTTP callback from C++ through [HTTPClientAdapter].
 *
 * Thread safety: handle/state mutations are guarded by a [lock] sync
 * block; each SDK lifetime owns a replaceable callback scope that is drained
 * before copied HTTP configuration can be released.
 */
internal object CppBridgeTelemetry {
    private const val TAG = "CppBridgeTelemetry"

    @Volatile private var isRegistered: Boolean = false

    @Volatile private var telemetryManagerHandle: Long = 0

    @Volatile private var _apiKey: String? = null

    @Volatile private var telemetryHttpDisabled: Boolean = false

    /**
     * Current SDK environment. Mirrors Swift's
     * `Telemetry.activeEnvironment: OSAllocatedUnfairLock<SDKEnvironment?>`.
     * Set by [setEnvironment] from `CppBridge.initialize` so
     * `CppBridgeDevice.isDeviceRegisteredCallback` can branch on it. `null`
     * before initialization and after [unregister] / shutdown.
     */
    @Volatile
    var currentEnvironment: SDKEnvironment? = null
        private set

    private val lock = Any()

    private data class CallbackLifetime(
        val environment: SDKEnvironment,
        val job: Job,
        val scope: CoroutineScope,
    )

    private data class TeardownSnapshot(
        val lifetime: CallbackLifetime?,
        val managerHandle: Long,
    )

    private var callbackLifetime: CallbackLifetime? = null

    @Volatile
    internal var heldToken: String? = null
        private set

    // Lifecycle (parity with Swift `CppBridge.Events.register/unregister`
    // and `CppBridge.Telemetry.initialize/shutdown`)

    /**
     * Create the native telemetry manager and wire the HTTP callback.
     * Mirrors Swift's `Telemetry.initialize(environment:)`.
     */
    fun initialize(
        environment: SDKEnvironment,
        deviceId: String,
        deviceModel: String,
        osVersion: String,
        sdkVersion: String,
    ) {
        synchronized(lock) {
            val callbackJob = SupervisorJob()
            val lifetime =
                CallbackLifetime(
                    environment = environment,
                    job = callbackJob,
                    scope = CoroutineScope(callbackJob + Dispatchers.IO),
                )
            callbackLifetime = lifetime
            telemetryHttpDisabled = false
            currentEnvironment = environment

            telemetryManagerHandle =
                RunAnywhereBridge.racTelemetryManagerCreate(
                    environment.cEnvironment,
                    deviceId,
                    SDKConstants.SDK_PLATFORM,
                    sdkVersion,
                )

            if (telemetryManagerHandle == 0L) {
                log(CppBridgePlatformAdapter.LogLevel.WARN, "Failed to create telemetry manager")
                return
            }

            RunAnywhereBridge.racTelemetryManagerSetDeviceInfo(
                telemetryManagerHandle,
                deviceModel,
                osVersion,
            )

            // HTTP callback shape (matched by JNI lookup):
            //   onHttpRequest(endpoint: String, body: String, bodyLength: Int, requiresAuth: Boolean, batchId: Int)
            val httpCallback =
                object {
                    @Suppress("unused")
                    fun onHttpRequest(
                        endpoint: String,
                        body: String,
                        bodyLength: Int,
                        requiresAuth: Boolean,
                        batchId: Int,
                    ) {
                        synchronized(lock) {
                            if (callbackLifetime !== lifetime) return
                            val managerHandle = telemetryManagerHandle
                            lifetime.scope.launch {
                                val error =
                                    performTelemetryHttp(
                                        path = endpoint,
                                        json = body,
                                        requiresAuth = requiresAuth,
                                    )
                                RunAnywhereBridge.racTelemetryManagerHttpComplete(managerHandle, batchId, error)
                            }
                        }
                    }
                }
            RunAnywhereBridge.racTelemetryManagerSetHttpCallback(telemetryManagerHandle, httpCallback)

            // Attach this manager as the C++ event router's telemetry sink so
            // the router (`rac::events::route`) feeds every TELEMETRY-bit event
            // into it for batching + HTTP transport. The router does the
            // per-event translation internally — no analytics callback needed.
            // Mirrors Swift's `rac_events_set_telemetry_sink(...)` wired in
            // `CppBridge.Events.register()`. Pass `0` to detach.
            val sinkRc = RunAnywhereBridge.racEventsSetTelemetrySink(telemetryManagerHandle)
            if (sinkRc != 0) {
                log(
                    CppBridgePlatformAdapter.LogLevel.WARN,
                    "Failed to register telemetry sink (rc=$sinkRc)",
                )
            }

            isRegistered = true
            log(
                CppBridgePlatformAdapter.LogLevel.INFO,
                "Telemetry manager initialized (handle=$telemetryManagerHandle, env=${environment.description})",
            )
        }
    }

    /**
     * Keep the access token for the batches that a shutdown still sends. A
     * repeated shutdown has no token any more and keeps the one held before.
     */
    fun holdToken(token: String? = RunAnywhereBridge.racAuthGetAccessToken()) {
        if (!token.isNullOrEmpty()) heldToken = token
    }

    /**
     * Tear down the telemetry bridge.
     *
     * Mirrors Swift's `CppBridge.Telemetry.shutdown()`, which flushes pending
     * events BEFORE destroying the manager so in-flight analytics are not
     * silently dropped at SDK shutdown.
     */
    fun unregister() {
        runBlocking { unregisterSuspending() }
    }

    /** Suspend until every callback from the retiring lifetime has stopped. */
    suspend fun unregisterSuspending() {
        val snapshot =
            synchronized(lock) {
                TeardownSnapshot(
                    lifetime = callbackLifetime,
                    managerHandle = telemetryManagerHandle,
                )
            }

        if (snapshot.managerHandle != 0L) {
            // Native sink detach is quiescent: it may wait for an active route
            // whose JNI callback needs [lock]. Never hold the Kotlin monitor
            // across detach, flush, or destroy.
            try {
                RunAnywhereBridge.racEventsSetTelemetrySink(0L)
            } catch (_: Throwable) {
                // Best-effort; native lib may already be unloaded.
            }
            // Keep admission open through the synchronous terminal flush so
            // every final callback is attached to the retiring lifetime.
            try {
                RunAnywhereBridge.racTelemetryManagerFlush(snapshot.managerHandle)
            } catch (_: Throwable) {
                runCatching {
                    log(
                        CppBridgePlatformAdapter.LogLevel.WARN,
                        "Telemetry flush failed during teardown",
                    )
                }
            }
        }

        synchronized(lock) {
            if (callbackLifetime === snapshot.lifetime && telemetryManagerHandle == snapshot.managerHandle) {
                // Close admission and reset every owner after the terminal
                // flush. Credentials are copied independently of manager
                // creation and must not survive a failed lifetime.
                callbackLifetime = null
                telemetryManagerHandle = 0
                currentEnvironment = null
                telemetryHttpDisabled = false
                isRegistered = false
                _apiKey = null
            }
        }

        if (snapshot.managerHandle != 0L) {
            try {
                RunAnywhereBridge.racTelemetryManagerDestroy(snapshot.managerHandle)
            } catch (_: Throwable) {
                runCatching {
                    log(
                        CppBridgePlatformAdapter.LogLevel.WARN,
                        "Telemetry destroy failed during teardown",
                    )
                }
            }
        }

        snapshot.lifetime?.job?.let { callbackJob ->
            // Admission is closed under [lock], so this is a stable snapshot of
            // every callback accepted before or during the terminal flush.
            // Let that final work finish before retiring its parent lifetime.
            callbackJob.children.toList().joinAll()
            callbackJob.cancelAndJoin()
        }
        heldToken = null
        runCatching {
            log(CppBridgePlatformAdapter.LogLevel.DEBUG, "Telemetry unregistered")
        }
    }

    /** Native telemetry manager handle (0 if not initialized). */
    fun getTelemetryHandle(): Long = telemetryManagerHandle

    // Configuration (called by CppBridge.kt + PlatformBridge.kt during
    // Phase 1 init). Mirrors Swift, where the same values feed
    // `CppBridge.HTTP.configure(baseURL:apiKey:)`.

    fun setApiKey(key: String) {
        _apiKey = key
    }

    fun getApiKey(): String? = _apiKey

    /** Set the active environment so callbacks can branch on prod vs dev. */
    fun setEnvironment(environment: SDKEnvironment) {
        currentEnvironment = environment
        log(
            CppBridgePlatformAdapter.LogLevel.DEBUG,
            "Environment set to: ${environment.cEnvironment} (${environment.description})",
        )
    }

    // HTTP callback path

    /**
     * Forward a telemetry HTTP request from C++ through the canonical
     * [HTTPClientAdapter]. Mirrors Swift's `performTelemetryHTTP(...)`.
     *
     * Not sent when the adapter has no usable configuration — matches Swift's
     * `CppBridge.HTTP.hasUsableConfiguration` preflight. Every environment goes
     * through this same gate.
     *
     * @return null when the batch was delivered, otherwise why it was not.
     */
    private suspend fun performTelemetryHttp(
        path: String,
        json: String,
        requiresAuth: Boolean,
    ): String? {
        if (telemetryHttpDisabled) {
            log(CppBridgePlatformAdapter.LogLevel.DEBUG, "Skipping telemetry $path: endpoint disabled")
            return "telemetry endpoint disabled"
        }
        if (!HTTPClientAdapter.hasUsableConfiguration) {
            log(
                CppBridgePlatformAdapter.LogLevel.WARN,
                "Telemetry $path not sent: HTTPClientAdapter not configured",
            )
            return "HTTP not configured"
        }
        return try {
            HTTPClientAdapter.post(path, json, requiresAuth = requiresAuth, heldToken = heldToken)
            log(CppBridgePlatformAdapter.LogLevel.INFO, "Telemetry sent to $path")
            null
        } catch (e: Exception) {
            if (isInvalidTelemetryEndpoint(path, e.message)) {
                telemetryHttpDisabled = true
                log(
                    CppBridgePlatformAdapter.LogLevel.WARN,
                    "Disabling telemetry HTTP for this session; endpoint rejected $path",
                )
            } else {
                log(CppBridgePlatformAdapter.LogLevel.WARN, "Telemetry HTTP failed for $path")
            }
            "telemetry POST failed"
        }
    }

    private fun isInvalidTelemetryEndpoint(path: String, message: String?): Boolean =
        path.contains(TELEMETRY_ENDPOINT_MARKER) &&
            (
                message.orEmpty().contains(INVALID_ENDPOINT_MESSAGE, ignoreCase = true) ||
                    message.orEmpty().contains(HTTP_NOT_FOUND_MESSAGE, ignoreCase = true)
            )

    private fun log(level: Int, message: String) {
        CppBridgePlatformAdapter.logCallback(level, TAG, message)
    }

    private const val TELEMETRY_ENDPOINT_MARKER: String = "/telemetry/"
    private const val INVALID_ENDPOINT_MESSAGE: String = "requested path is invalid"
    private const val HTTP_NOT_FOUND_MESSAGE: String = "HTTP error 404"
}

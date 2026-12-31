/*
 * Copyright 2026 RunAnywhere SDK
 * SPDX-License-Identifier: Apache-2.0
 *
 * The main entry point for the RunAnywhere SDK.
 * Two-phase initialization delegates to CppBridge:
 *   * Phase 1 → CppBridge.initialize() → CppBridgeSdkInit.phase1
 *     (rac_sdk_init_phase1_proto) for validation + config/state init.
 *   * Phase 2 → CppBridge.initializeServices() registers platform adapters,
 *     then CppBridgeSdkInit.phase2 runs auth/refresh, device registration,
 *     model assignments, telemetry flush, and model discovery in commons.
 *   * HTTP retry → retryHTTPSetup() calls CppBridgeSdkInit.retryHTTP()
 *     (rac_sdk_retry_http_proto).
 * Kotlin retains only the parts that cannot move into C++:
 *   * Coroutine Mutex + servicesMutex concurrency primitive
 *   * Android Keystore / file-backed SDK params persistence
 *   * JNI platform-plugin/callback registration
 *   * OkHttp HTTP transport implementation and adapter configuration
 */

package com.runanywhere.sdk.public

import android.content.Context
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeAuth
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeDevice
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeFileManager
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeModelPaths
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeSDKEvents
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeSdkInit
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeState
import com.runanywhere.sdk.foundation.constants.SDKConstants
import com.runanywhere.sdk.foundation.errors.SDKException
import com.runanywhere.sdk.foundation.security.AndroidPlatformContext
import com.runanywhere.sdk.generated.convenience.wireString
import com.runanywhere.sdk.infrastructure.logging.Logging
import com.runanywhere.sdk.infrastructure.logging.SDKLogger
import com.runanywhere.sdk.native.bridge.RunAnywhereBridge
import com.runanywhere.sdk.public.api.Environment
import com.runanywhere.sdk.public.api.SDKCapabilities
import com.runanywhere.sdk.public.api.SdkEvent
import com.runanywhere.sdk.public.api.sdkCapabilitiesSnapshot
import com.runanywhere.sdk.public.api.toSdkEvents
import com.runanywhere.sdk.public.configuration.SDKEnvironment
import com.runanywhere.sdk.public.configuration.SDKInitParams
import com.runanywhere.sdk.public.events.EventBus
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Deferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import java.net.URL
import com.runanywhere.sdk.public.extensions.CUA.CUA as CuaNamespace

/** Linearizes synchronous initialization with asynchronous SDK reset. */
internal class SDKLifetimeGate {
    internal data class ResetOperation(
        val completion: CompletableDeferred<Unit>,
        val isOwner: Boolean,
        val retiringRetryWork: Deferred<Unit>? = null,
    )

    private var resetCompletion: CompletableDeferred<Unit>? = null
    private var resetRequired: Boolean = false
    private var generation: Long = 0
    private var retryWork: Deferred<Unit>? = null

    fun requireInitializationAllowed() {
        if (!isInitializationAllowed()) {
            throw SDKException.invalidState(
                if (resetRequired) {
                    "SDK reset must be retried before initialization"
                } else {
                    "SDK reset is in progress; retry initialization after reset completes"
                },
            )
        }
    }

    fun isInitializationAllowed(): Boolean = resetCompletion == null && !resetRequired

    fun currentGeneration(): Long {
        requireInitializationAllowed()
        return generation
    }

    fun isCurrent(candidateGeneration: Long): Boolean =
        candidateGeneration == generation && isInitializationAllowed()

    fun currentRetryWork(candidateGeneration: Long): Deferred<Unit>? =
        if (isCurrent(candidateGeneration)) retryWork else null

    fun installRetryWork(
        candidateGeneration: Long,
        candidate: Deferred<Unit>,
    ): Deferred<Unit>? {
        if (!isCurrent(candidateGeneration)) return null
        val existing = retryWork
        if (existing != null) return existing
        retryWork = candidate
        return candidate
    }

    fun clearRetryWork(
        candidateGeneration: Long,
        candidate: Deferred<Unit>,
    ) {
        if (candidateGeneration == generation && retryWork === candidate) {
            retryWork = null
        }
    }

    fun beginOrJoinReset(): ResetOperation {
        val existing = resetCompletion
        if (existing != null && !existing.isCompleted) {
            return ResetOperation(existing, isOwner = false)
        }

        val completion = CompletableDeferred<Unit>()
        resetCompletion = completion
        val retiringRetryWork = retryWork
        retryWork = null
        generation += 1
        return ResetOperation(
            completion = completion,
            isOwner = true,
            retiringRetryWork = retiringRetryWork,
        )
    }

    fun latchResetRequired(failure: Throwable) {
        val completion = CompletableDeferred<Unit>()
        resetRequired = true
        resetCompletion = completion
        retryWork?.cancel()
        retryWork = null
        generation += 1
        completion.completeExceptionally(failure)
    }

    fun finishReset(
        completion: CompletableDeferred<Unit>,
        failure: Throwable?,
    ): Boolean {
        if (resetCompletion !== completion) return false
        if (failure == null) {
            resetRequired = false
            resetCompletion = null
            completion.complete(Unit)
        } else {
            // Keep the failed completion as the fail-closed latch. A later
            // reset replaces it with a new owned attempt; initialization stays
            // rejected until that attempt finishes successfully.
            resetRequired = true
            completion.completeExceptionally(failure)
        }
        return true
    }
}

/**
 * The single entry point for on-device AI.
 *
 * Call [initialize] once, then reach every capability through its namespace:
 * `llm`, `vlm`, `stt`, `tts`, `vad`, `embeddings`, `rerank`, `images`,
 * `diarization`, `segmentation`, `voice`, `rag`, `models`, and `lora`.
 *
 * ```kotlin
 * RunAnywhere.initialize(context)
 * val reply = RunAnywhere.llm.generate("Hello", LlmOptions(model = "qwen3-0.6b"))
 * ```
 */
object RunAnywhere {
    // Private state

    private data class ServicesRecoverySnapshot(
        val servicesReady: Boolean,
        val generation: Long,
        val retryWork: Deferred<Unit>?,
    )

    private val logger = SDKLogger("RunAnywhere")

    /**
     * Computer-use-agent scaffold namespace. Mirrors Swift's
     * `RunAnywhere.CUA`. Stateless and model-agnostic — pair it with the VLM
     * inference APIs. See [com.runanywhere.sdk.public.extensions.CUA.CUA].
     */
    val CUA = CuaNamespace

    /**
     * Persisted init params from the most recent [initialize] call. Mirrors
     * Swift's `internal static var initParams: SDKInitParams?`. Consumed by
     * [completeServicesInitialization] and [ensureServicesReady] when the
     * HTTP/auth retry path is invoked.
     */
    @Volatile
    private var _initParams: SDKInitParams? = null

    @Volatile
    private var _currentEnvironment: SDKEnvironment? = null

    @Volatile
    private var _isInitialized: Boolean = false

    @Volatile
    private var _areServicesReady: Boolean = false

    /**
     * Whether HTTP/auth setup succeeded during Phase 2. Tracked separately from
     * [_areServicesReady] so a caller that initialized offline can retry the
     * HTTP path through [ensureServicesReady] without re-running the entire
     * services bootstrap. Mirrors Swift's `hasCompletedHTTPSetup`.
     */
    @Volatile
    private var _hasCompletedHTTPSetup: Boolean = false

    /**
     * Whether HTTP/auth setup is applicable for the active configuration. False
     * when there is no usable external config (local-only / development without
     * a backend), where [_hasCompletedHTTPSetup] can never become true because
     * there is nothing to connect to. Used by [ensureServicesReady] to skip the
     * retry path in that case, so the Phase 2 service bootstrap is not re-run on
     * every API call. Distinct from a transient offline failure (config present,
     * network down), where retrying is still worthwhile.
     */
    @Volatile
    private var _httpSetupApplicable: Boolean = true

    /**
     * Monotonic timestamp of the last HTTP/auth retry attempted by
     * [ensureServicesReady]. Debounces the recovery path so a backend that
     * never converges does not add a network round-trip to every API call.
     * 0 = never attempted (retry immediately).
     */
    @Volatile
    private var lastHttpRetryAtNs: Long = 0L

    /** Minimum interval between HTTP/auth retries from [ensureServicesReady]. */
    private const val HTTP_RETRY_MIN_INTERVAL_NS: Long = 30_000_000_000L // 30s

    private val lock = Any()
    private val servicesMutex = Mutex()
    private var servicesInitJob: Job? = null
    private val lifetimeGate = SDKLifetimeGate()

    /**
     * Coroutine scope used to spawn Phase 2 in the background from the
     * synchronous [initialize] call site. Mirrors Swift's
     * `Task.detached(priority: .userInitiated)` spawn. SupervisorJob so a
     * Phase 2 failure does not poison the rest of the SDK.
     */
    private val initScope = CoroutineScope(SupervisorJob() + Dispatchers.Default)

    // Public properties

    /** True once local inference is usable. */
    val isReady: Boolean
        get() = _isInitialized

    /**
     * Check if SDK is initialized (Phase 1 complete)
     */
    val isInitialized: Boolean
        get() = _isInitialized

    /**
     * Check if services are fully ready (Phase 2 complete)
     */
    @Deprecated(
        "Phase 2 runs in the background from initialize(); use isReady.",
        ReplaceWith("isReady"),
    )
    val areServicesReady: Boolean
        get() = _areServicesReady

    /**
     * Check if SDK is active and ready for use
     */
    val isActive: Boolean
        get() = _isInitialized && _initParams != null

    /** The SDK's semantic version. */
    val version: String
        get() = SDKConstants.SDK_VERSION

    /**
     * Current environment (null if not initialized)
     */
    val environment: SDKEnvironment?
        get() = _currentEnvironment

    // Event access

    /** Lifecycle, model, and error breadcrumbs from the whole SDK. */
    val events: Flow<SdkEvent>
        get() = EventBus.events.toSdkEvents()

    /**
     * Raw proto event envelope stream, for consumers that need categories and
     * payloads the [events] grammar does not surface.
     */
    val eventBus: EventBus
        get() = EventBus

    /**
     * Installed, packaged, and executable surface of this SDK build.
     *
     * Every v4 namespace ships on Android except the namespaces the v4
     * contract explicitly excludes from every SDK (`agents`, `wakeword`,
     * `realtime`). This is a static per-build manifest; it does not yet
     * probe engine registration the way [com.runanywhere.sdk.public.api.ModelsNamespace.state]
     * probes residency, so a namespace listed here can still fail an
     * individual call with `unsupportedCapability` when the specific option
     * it was given cannot be honored by the resolved engine.
     */
    fun capabilities(): SDKCapabilities = sdkCapabilitiesSnapshot()

    // Authentication info (production/staging only)

    /**
     * Get the current user ID from authentication state.
     *
     * @return User ID if authenticated, `null` otherwise.
     */
    fun getUserId(): String? = platformGetUserId()

    /**
     * Get the current organization ID from authentication state.
     *
     * @return Organization ID if authenticated, `null` otherwise.
     */
    fun getOrganizationId(): String? = platformGetOrganizationId()

    /**
     * Check if the SDK is currently authenticated with a valid token.
     *
     * Equivalent to Swift's `RunAnywhere.isAuthenticated` static var.
     */
    val isAuthenticated: Boolean
        get() = platformIsAuthenticated()

    /**
     * Check if this device is registered with the backend.
     *
     * @return true if the device-registration handshake completed successfully.
     */
    fun isDeviceRegistered(): Boolean = platformIsDeviceRegistered()

    /**
     * The persistent device ID. Stored in platform secure storage (Keychain on Apple platforms /
     * Android Keystore-backed storage on Android) for the lifetime of the app installation.
     *
     * Resolved by commons via the device-identity chain
     * (secure_get → vendor ID → freshly synthesized UUID).
     */
    val deviceId: String
        get() = platformDeviceId()

    // HuggingFace model-download authentication

    /**
     * Supply a HuggingFace bearer token so the SDK can download **private**
     * model repos (e.g. gated `runanywhere/<name>_HNPU` NPU bundles that are
     * otherwise 401/403). Auth lives in the C++ commons layer
     * (`rac_http_hf_token_set`), so every path — downloads, HEAD size
     * preflight, resumable transfers, and HF repo registration — attaches
     * `Authorization: Bearer <token>` ONLY to https `huggingface.co`/`hf.co`
     * requests (never subdomains/CDN hosts, never overriding a caller
     * Authorization, never logged) on every platform uniformly.
     *
     * Pass an empty string to clear the token and restore the public no-auth
     * behavior; pass `null` to reset to the default state, where the
     * `HF_TOKEN` environment variable acts as the fallback.
     */
    fun setHfToken(token: String?) {
        RunAnywhereBridge.ensureNativeLibraryLoaded()
        RunAnywhereBridge.racHttpHfTokenSet(token)
    }

    // Phase 1: core initialization (synchronous)

    /**
     * Bring the SDK up: platform adapters, native load, auth, device
     * registration, model catalog, and telemetry.
     *
     * The call returns as soon as local inference is usable. Auth, device
     * registration, and catalog fetch continue in the background and retry, so
     * there is no second phase for callers to remember. A null [apiKey] and
     * null [baseUrl] together mean keyless local mode, which always runs in the
     * development environment regardless of [environment].
     *
     * ```kotlin
     * RunAnywhere.initialize(context)                                   // keyless, local only
     * RunAnywhere.initialize(context, apiKey = key, baseUrl = endpoint) // control plane
     * ```
     *
     * @throws SDKException when the API key or base URL fail validation for
     *   the requested environment.
     */
    fun initialize(
        apiKey: String? = null,
        baseUrl: String? = null,
        environment: Environment = Environment.SDK_ENVIRONMENT_PRODUCTION,
    ) {
        performCoreInit(
            params = resolveInitParams(apiKey, baseUrl, environment),
            startBackgroundServices = true,
        )
    }

    /**
     * Bring the SDK up with a typed [URL] for the control plane.
     *
     * @throws SDKException when the API key or base URL fail validation.
     */
    fun initialize(
        apiKey: String,
        baseUrl: URL,
        environment: Environment = Environment.SDK_ENVIRONMENT_PRODUCTION,
    ) {
        initialize(apiKey = apiKey, baseUrl = baseUrl.toString(), environment = environment)
    }

    /**
     * Bring the SDK up, wiring [context] into secure storage and model paths first.
     *
     * ```kotlin
     * RunAnywhere.initialize(context)
     * ```
     *
     * @param context Any Android Context; the application context is retained,
     *   never the activity.
     * @throws SDKException when the API key or base URL fail validation.
     */
    fun initialize(
        context: Context,
        apiKey: String? = null,
        baseUrl: String? = null,
        environment: Environment = Environment.SDK_ENVIRONMENT_PRODUCTION,
    ) {
        AndroidPlatformContext.initialize(context)
        initialize(apiKey = apiKey, baseUrl = baseUrl, environment = environment)
    }

    /**
     * Bring the SDK up with an Android [Context] and a typed control-plane [URL].
     *
     * @throws SDKException when the API key or base URL fail validation.
     */
    fun initialize(
        context: Context,
        apiKey: String,
        baseUrl: URL,
        environment: Environment = Environment.SDK_ENVIRONMENT_PRODUCTION,
    ) {
        AndroidPlatformContext.initialize(context)
        initialize(apiKey = apiKey, baseUrl = baseUrl, environment = environment)
    }

    /**
     * Keyless local mode has nothing to authenticate against, so it always
     * resolves to the development envelope even when the caller left
     * [environment] at its production default. An explicit [baseUrl] is always
     * kept; the core validates a development one in Phase 1.
     */
    internal fun resolveInitParams(
        apiKey: String?,
        baseUrl: String?,
        environment: Environment,
    ): SDKInitParams {
        val key = apiKey.orEmpty()
        val url = baseUrl.orEmpty()
        val isDevelopment = environment == Environment.SDK_ENVIRONMENT_DEVELOPMENT
        return when {
            url.isBlank() && (isDevelopment || key.isBlank()) -> SDKInitParams.forDevelopment(apiKey = key)
            isDevelopment -> SDKInitParams(apiKey = key, baseURL = url, environment = environment)
            else -> SDKInitParams.create(apiKey = key, baseURL = url, environment = environment)
        }
    }

    /**
     * Phase 1 core init — delegated to commons. Mirrors Swift's
     * `performCoreInit(with:startBackgroundServices:)`.
     *
     * The platform bridge encapsulates the canonical step list:
     *   * `rac_sdk_init_phase1_proto` via `CppBridgeSdkInit.phase1` for
     *     validation + config/state init.
     *   * SDK config + Keychain auth-storage install.
     *   * `emitSDKInitStarted` / `emitSDKInitCompleted` event emission.
     *
     * On failure the state is rolled back so a second call to [initialize]
     * with corrected inputs can succeed cleanly.
     */
    private fun performCoreInit(params: SDKInitParams, startBackgroundServices: Boolean) {
        synchronized(lock) {
            lifetimeGate.requireInitializationAllowed()
            if (_isInitialized) {
                logger.info("SDK already initialized")
                return
            }

            val initStartTime = System.currentTimeMillis()

            try {
                // Set environment + params first so logging boots with the
                // correct configuration and downstream queries can read the
                // persisted envelope.
                _currentEnvironment = params.environment
                _initParams = params

                // Apply default log level for this environment. Mirrors Swift's
                // `Logging.shared.applyEnvironmentConfiguration(params.environment)`.
                Logging.applyEnvironmentConfiguration(params.environment)

                // Hand off to the platform bridge, which loads native libs,
                // registers the platform adapter, runs CppBridgeSdkInit.phase1
                // (rac_sdk_init_phase1_proto — validation + config/state init),
                // and emits SDKInitStarted / SDKInitCompleted events.
                initializePlatformBridge(
                    environment = params.environment,
                    apiKey = params.apiKey,
                )

                CppBridgeSDKEvents.emitSDKInitStarted()

                CppBridgeAuth.initialize()
                CppBridgeFileManager.register()
                val baseDir = CppBridgeModelPaths.getBaseDirectory()
                logger.debug("Model storage base directory materialized: $baseDir")

                val phase1Result =
                    CppBridgeSdkInit.phase1(
                        environment = params.environment,
                        apiKey = params.apiKey,
                        baseURL = params.baseURL,
                        deviceId = CppBridgeDevice.getDeviceIdCallback(),
                    )
                logger.debug("SDK config initialized: linkedModels=${phase1Result.linked_models_count}")

                // SDK config (rac_sdk_init). Idempotent state re-init is
                // harmless; this call also wires up version/platform metadata
                // that the Phase 1 proto does not touch.
                CppBridgeState.initialize(
                    environment = params.environment,
                    apiKey = params.apiKey,
                    baseURL = params.baseURL,
                    deviceId = CppBridgeDevice.getDeviceIdCallback(),
                )

                _isInitialized = true

                val initDurationMs = System.currentTimeMillis() - initStartTime
                CppBridgeSDKEvents.emitSDKInitCompleted(initDurationMs.toDouble())
                logger.info("Phase 1 complete in ${initDurationMs}ms (${params.environment.wireString})")

                if (startBackgroundServices) {
                    // Spawn Phase 2 in the background. Mirrors Swift's
                    // `Task.detached(priority: .userInitiated) { try await completeServicesInitialization() }`.
                    logger.debug("Starting Phase 2 (services) in background...")
                    servicesInitJob =
                        initScope.launch {
                            try {
                                completeServicesInitializationInternal()
                                logger.debug("Phase 2 complete (background)")
                            } catch (error: Throwable) {
                                logger.warn("Phase 2 failed (non-critical): ${error.message}")
                            } finally {
                                synchronized(lock) {
                                    servicesInitJob = null
                                }
                            }
                        }
                }
            } catch (error: Throwable) {
                logger.error("Initialization failed: ${error.message}")
                CppBridgeSDKEvents.emitSDKInitFailed(SDKException.from(error))
                // Roll back state on failure so a corrected retry can succeed.
                _initParams = null
                _currentEnvironment = null
                _isInitialized = false
                _areServicesReady = false
                _hasCompletedHTTPSetup = false
                _httpSetupApplicable = true
                lastHttpRetryAtNs = 0L
                servicesInitJob = null
                try {
                    rollbackPlatformBridgeInitialization()
                } catch (rollbackFailure: Throwable) {
                    logger.error("Initialization rollback failed; reset is required")
                    lifetimeGate.latchResetRequired(rollbackFailure)
                    throw rollbackFailure
                }
                throw error
            }
        }
    }

    // Phase 2: services initialization (async)

    /**
     * Complete services initialization (Phase 2). Safe to call multiple times;
     * concurrent callers share the same Mutex so the step list runs at most
     * once. Mirrors Swift's `completeServicesInitialization()` (the
     * `_servicesInitTask` + `_servicesInitLock.sync { ... }` fan-in).
     *
     * Kotlin first wires the OkHttp transport and platform callbacks via
     * [initializePlatformBridgeServices]. Then `CppBridgeSdkInit.phase2`
     * drives the commons-owned step list: auth/refresh, device registration,
     * assignment fetch, telemetry flush, and downloaded-model discovery.
     *
     * The generated `SdkInitResult` drives [_hasCompletedHTTPSetup] so a later
     * [ensureServicesReady] call can retry HTTP/auth through
     * `CppBridgeSdkInit.retryHTTP` without re-running the rest of the bootstrap.
     */
    @Deprecated(
        "initialize() now runs Phase 2 in the background; this call is no longer needed.",
        ReplaceWith("initialize()"),
    )
    suspend fun completeServicesInitialization() {
        completeServicesInitializationInternal()
    }

    private suspend fun completeServicesInitializationInternal() {
        synchronized(lock) {
            lifetimeGate.requireInitializationAllowed()
        }

        // Fast path: already completed.
        if (_areServicesReady) {
            return
        }

        servicesMutex.withLock {
            val params =
                synchronized(lock) {
                    lifetimeGate.requireInitializationAllowed()
                    if (!_isInitialized) {
                        throw SDKException.notInitialized("RunAnywhere")
                    }
                    _initParams
                        ?: throw SDKException.notInitialized(
                            "SDK init params missing — call RunAnywhere.initialize() first",
                        )
                }

            if (_areServicesReady) {
                return
            }

            logger.debug("Initializing services for ${params.environment.wireString} mode")

            try {
                // Configure/register platform adapters first; commons uses
                // those callbacks and the registered OkHttp transport during
                // Phase 2.
                initializePlatformBridgeServices()

                // forceRefreshAssignments/flushTelemetry/discoverDownloadedModels/
                // rescanLocalModels are deleted outright from
                // SdkInitPhase2Request (idl/sdk_init.proto): the deterministic
                // step list now runs unconditionally in commons with no
                // per-call opt-out.
                val phase2Result = CppBridgeSdkInit.phase2(buildToken = null)

                // Decouple "services ready" from "HTTP/auth complete" so
                // offline/local-only Phase 2 still leaves
                // `_hasCompletedHTTPSetup = false`. That keeps the recovery
                // branch in [ensureServicesReady] reachable for the next
                // online call (auth, device registration, telemetry flush,
                // remote catalog/device paths).
                //
                // Record whether HTTP/auth is even applicable: commons owns this
                // decision so all SDKs share the same retry gate. When there is no
                // usable external config (local-only / dev without a backend),
                // `_hasCompletedHTTPSetup` can never flip, so [ensureServicesReady]
                // must not keep retrying on every API call. A transient offline
                // failure (config present, network down) stays applicable.
                _httpSetupApplicable = phase2Result.http_applicable
                // `http_configured` is deleted outright (idl/sdk_init.proto);
                // `has_completed_http_setup` is the sole surviving latch.
                _hasCompletedHTTPSetup = phase2Result.has_completed_http_setup
                _areServicesReady = true

                if (phase2Result.warning.isNotEmpty()) {
                    logger.info("Phase 2 warning: ${phase2Result.warning}")
                }
                if (phase2Result.linked_models_count > 0) {
                    logger.info("Phase 2 linked ${phase2Result.linked_models_count} assigned models")
                }

                if (_hasCompletedHTTPSetup) {
                    logger.info("Services initialized for ${params.environment.wireString} mode")
                } else {
                    logger.info(
                        "Services initialized for ${params.environment.wireString} mode " +
                            "(HTTP/auth deferred — will retry on next online call)",
                    )
                }
            } catch (e: Throwable) {
                logger.error("Services initialization failed: ${e.message}")
                throw e
            }
        }
    }

    /**
     * Ensure services are ready before API calls (internal guard).
     *
     * Mirrors Swift `RunAnywhere.ensureServicesReady()`:
     *  - Fast path: services ready, and HTTP either done or not applicable →
     *    return (O(1)).
     *  - Recovery path: services ready, HTTP applicable but not yet completed
     *    (offline init with a backend configured) → retry HTTP/auth via
     *    [retryHTTPSetup]. This uses the idempotent commons retry path and is
     *    gated on [_httpSetupApplicable] to avoid retrying on every call in
     *    local-only mode where HTTP can never complete.
     *  - Cold start path: services not ready → kick off
     *    [completeServicesInitialization].
     *
     * Called by every public feature entry so commonMain consumers do not need
     * to await Phase 2 explicitly. The Mutex guard inside
     * [completeServicesInitialization] serializes concurrent first-callers.
     *
     * @throws SDKException if Phase 1 ([initialize]) has not run.
     */
    internal suspend fun ensureServicesReady() {
        val recovery =
            synchronized(lock) {
                lifetimeGate.requireInitializationAllowed()
                val generation = lifetimeGate.currentGeneration()
                if (!_areServicesReady) {
                    ServicesRecoverySnapshot(
                        servicesReady = false,
                        generation = generation,
                        retryWork = null,
                    )
                } else {
                    ServicesRecoverySnapshot(
                        servicesReady = true,
                        generation = generation,
                        retryWork = retryWorkForCurrentLifetimeLocked(generation),
                    )
                }
            }

        if (recovery.servicesReady) {
            recovery.retryWork?.await()
            synchronized(lock) {
                if (!lifetimeGate.isCurrent(recovery.generation) ||
                    !_isInitialized ||
                    !_areServicesReady
                ) {
                    throw SDKException.invalidState("SDK lifetime changed while preparing services")
                }
            }
            return
        }

        // Cold start path — Phase 1 must already be complete.
        requireInitialized()
        completeServicesInitializationInternal()
    }

    /** Called with [lock] held; concurrent callers share one lazy retry. */
    private fun retryWorkForCurrentLifetimeLocked(generation: Long): Deferred<Unit>? {
        if (_hasCompletedHTTPSetup || !_httpSetupApplicable) return null

        val existing = lifetimeGate.currentRetryWork(generation)
        if (existing != null) return existing

        val nowNs = System.nanoTime()
        val lastNs = lastHttpRetryAtNs
        if (lastNs != 0L && nowNs - lastNs < HTTP_RETRY_MIN_INTERVAL_NS) return null

        lateinit var candidate: Deferred<Unit>
        candidate =
            initScope.async(Dispatchers.IO, start = CoroutineStart.LAZY) {
                try {
                    retryHTTPSetup(generation)
                } finally {
                    synchronized(lock) {
                        lifetimeGate.clearRetryWork(generation, candidate)
                    }
                }
            }

        val installed = lifetimeGate.installRetryWork(generation, candidate)
        if (installed == null) {
            candidate.cancel()
            throw SDKException.invalidState("SDK lifetime changed before HTTP retry started")
        }
        if (installed !== candidate) {
            candidate.cancel()
            return installed
        }

        lastHttpRetryAtNs = nowNs
        candidate.start()
        return candidate
    }

    /**
     * Retry HTTP/auth after an offline initialization. Mirrors Swift's
     * private `retryHTTPSetup()`.
     *
     * Tries the idempotent commons fast-path
     * `CppBridgeSdkInit.retryHTTP()` (`rac_sdk_retry_http_proto`) first: when
     * commons reports `has_completed_http_setup` (the sole surviving latch;
     * `http_configured` is deleted outright, idl/sdk_init.proto), the
     * retry has converged. Otherwise the SDK remains in offline-friendly mode
     * and will try again on the next guarded call.
     */
    private suspend fun retryHTTPSetup(generation: Long) {
        val params =
            synchronized(lock) {
                if (!lifetimeGate.isCurrent(generation) || !_isInitialized) return
                _initParams ?: return
            }
        logger.debug("Retrying HTTP/auth setup for ${params.environment.wireString}...")

        try {
            currentCoroutineContext().ensureActive()
            val retryResult = CppBridgeSdkInit.retryHTTP()
            currentCoroutineContext().ensureActive()
            val completed = retryResult.has_completed_http_setup
            val committed =
                synchronized(lock) {
                    if (!lifetimeGate.isCurrent(generation) || !_isInitialized) {
                        false
                    } else {
                        _httpSetupApplicable = retryResult.http_applicable
                        _hasCompletedHTTPSetup = completed
                        true
                    }
                }
            if (!committed) return

            if (retryResult.warning.isNotEmpty()) {
                logger.debug("HTTP retry completed with a warning")
            }
            if (completed) {
                logger.info("HTTP/Auth already configured (idempotent fast-path)")
                return
            }

            logger.debug("HTTP/Auth retry still incomplete; will retry on next call")
        } catch (error: CancellationException) {
            throw error
        } catch (_: Throwable) {
            logger.debug("HTTP/Auth retry failed; SDK remains offline")
        }
    }

    /**
     * Ensure SDK is initialized (throws if not)
     */
    internal fun requireInitialized() {
        if (!_isInitialized) {
            throw SDKException.notInitialized("RunAnywhere")
        }
    }

    // SDK reset

    /**
     * Tear the SDK down: unload models, close sessions, and clear all state.
     *
     * @throws SDKException when native teardown fails and a retry is required.
     */
    suspend fun reset() {
        logger.info("Resetting SDK state...")

        val (operation, servicesJob) =
            synchronized(lock) {
                val resetOperation = lifetimeGate.beginOrJoinReset()
                if (!resetOperation.isOwner) {
                    return@synchronized resetOperation to null
                }

                // Close the public facade immediately. The native lifetime is
                // released only after Phase 2 has stopped below.
                val activeServicesJob = servicesInitJob
                _isInitialized = false
                _areServicesReady = false
                _hasCompletedHTTPSetup = false
                _httpSetupApplicable = true
                lastHttpRetryAtNs = 0L
                _currentEnvironment = null
                _initParams = null
                resetOperation to activeServicesJob
            }

        if (!operation.isOwner) {
            operation.completion.await()
            logger.info("SDK state reset completed")
            return
        }

        var failure: Throwable? = null
        withContext(NonCancellable) {
            try {
                // Signal every lifetime-owned task before waiting. A native
                // retry may be inside a blocking JNI call, so join is the
                // barrier that prevents it from overlapping native teardown.
                operation.retiringRetryWork?.cancel()
                servicesJob?.cancel()
                operation.retiringRetryWork?.join()
                servicesJob?.join()

                // Also wait for a caller-driven Phase 2 invocation that did
                // not originate from the background servicesInitJob.
                servicesMutex.withLock {
                    // The platform shutdown suspends while component actors are
                    // destroyed, so never hold the RunAnywhere monitor here.
                    shutdownPlatformBridgeSuspending()

                    synchronized(lock) {
                        servicesInitJob = null

                        _isInitialized = false
                        _areServicesReady = false
                        _hasCompletedHTTPSetup = false
                        _httpSetupApplicable = true
                        lastHttpRetryAtNs = 0L
                        _currentEnvironment = null
                        _initParams = null
                    }
                }
            } catch (error: Throwable) {
                failure = error
            } finally {
                synchronized(lock) {
                    val resetFailure = failure
                    if (!lifetimeGate.finishReset(operation.completion, resetFailure)) {
                        val gateFailure = IllegalStateException("SDK reset completion was replaced")
                        failure = resetFailure ?: gateFailure
                        operation.completion.completeExceptionally(gateFailure)
                    }
                }
            }
        }

        failure?.let { throw it }

        logger.info("SDK state reset completed")
    }
}

// Platform-specific bridge functions and auth/device state accessors.

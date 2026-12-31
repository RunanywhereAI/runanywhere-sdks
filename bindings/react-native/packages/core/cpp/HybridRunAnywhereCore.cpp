/**
 * HybridRunAnywhereCore.cpp
 *
 * Domain implementation for HybridRunAnywhereCore.
 */
#include "HybridRunAnywhereCore+Common.hpp"
#include "bridges/ExternalConfigGuard.hpp"
#include "rac/core/rac_error_proto.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/http/rac_http_client.h"
#include "rac/core/rac_logger.h"

#include <cstdlib>
#include <stdexcept>
#include <utility>

// =============================================================================
// Platform HTTP transport registration
//
// On iOS, rn_register_urlsession_transport() installs a URLSession-backed
// rac_http_transport_ops vtable so subsequent rac_http_request_* calls route
// through Apple's URL loading system (system trust store, proxies, HTTP/2,
// ATS) instead of the bundled libcurl.
//
// On Android, registration happens from Kotlin
// (RNHttpTransportBridge.racHttpTransportRegisterOkHttp()) BEFORE the first
// HTTP call. C++ side is a no-op.
//
// Both registrations are idempotent.
// =============================================================================
#if defined(__APPLE__)
extern "C" void rn_register_urlsession_transport(void);
#endif

namespace margelo::nitro::runanywhere {

using namespace ::runanywhere::bridges;

// Constructor / Destructor
// ============================================================================
// Constructor / Destructor
// ============================================================================

HybridRunAnywhereCore::HybridRunAnywhereCore() : HybridObject(TAG) {
    LOGI("HybridRunAnywhereCore constructor - core module");
}

HybridRunAnywhereCore::~HybridRunAnywhereCore() {
    LOGI("HybridRunAnywhereCore destructor");

    // Nitro may create short-lived HybridObject wrappers while the SDK process
    // remains initialized. Shared bridge state is owned by initialize()/destroy(),
    // not by an individual wrapper's C++ destructor.
}

// SDK Lifecycle
// ============================================================================
// SDK Lifecycle
// ============================================================================

std::shared_ptr<Promise<bool>> HybridRunAnywhereCore::initialize(
    const std::string& configJson) {
    return Promise<bool>::async([this, configJson]() {
        std::lock_guard<std::mutex> lock(initMutex_);

        LOGI("Initializing Core SDK...");

        // 0. Register the platform HTTP transport (URLSession on iOS) BEFORE
        // any rac_http_request_* call fires. This makes HTTP go through the
        // system trust store / proxies / HTTP/2 instead of libcurl.
        //
        // Idempotent: subsequent calls are no-ops. Android's OkHttp transport
        // is registered separately from Kotlin's RNHttpTransportBridge.
        //
#if defined(__APPLE__)
        rn_register_urlsession_transport();
#endif

        // Parse config
        std::string apiKey = config::trim(extractStringValue(configJson, "apiKey"));
        // Empty means "no URL given": commons fills in the baked development URL.
        std::string baseURL = config::trim(extractStringValue(configJson, "baseURL"));
        std::string envStr = extractStringValue(configJson, "environment", "production");
        std::string sdkVersionFromConfig = extractStringValue(configJson, "sdkVersion", "0.2.0");
        std::string platformFromConfig = extractStringValue(configJson, "platform", defaultNativePlatform());
        std::string buildToken = extractStringValue(configJson, "buildToken", "");
        bool forceRefreshAssignments = extractBoolValue(configJson, "forceRefreshAssignments", false);
        bool flushTelemetry = extractBoolValue(configJson, "flushTelemetry", true);
        bool discoverDownloadedModels = extractBoolValue(configJson, "discoverDownloadedModels", true);
        bool rescanLocalModels = extractBoolValue(configJson, "rescanLocalModels", true);

        // Product surface: development | production only.
        rac_environment_t env = RAC_ENV_PRODUCTION;
        if (envStr == "development" || envStr == "dev") {
            env = RAC_ENV_DEVELOPMENT;
        } else if (envStr == "production" || envStr == "prod") {
            env = RAC_ENV_PRODUCTION;
        } else {
            setLastError("Invalid environment '" + envStr +
                         "' (expected development or production)");
            throw std::invalid_argument("Invalid SDK environment: " + envStr);
        }

        InitBridge::shared().setSdkVersion(sdkVersionFromConfig);

        // 1. Initialize core (platform adapter + state)
        rac_result_t result = InitBridge::shared().initialize(
            env, apiKey, baseURL, platformFromConfig, sdkVersionFromConfig,
            buildToken, forceRefreshAssignments, flushTelemetry,
            discoverDownloadedModels, rescanLocalModels);
        if (result != RAC_SUCCESS) {
            setLastError("Failed to initialize SDK core: " + std::to_string(result));
            throw std::runtime_error("RAC_RESULT=" + std::to_string(result) +
                                     " initialize");
        }

        // 2. Set base directory for model paths before model registry/download
        // setup. Match Swift SDK: native Documents on iOS, app filesDir on
        // Android, without relying on a JS-provided documentsPath.
        std::string modelBaseDirectory = config::trim(InitBridge::shared().getDefaultModelBaseDirectory());

        if (!modelBaseDirectory.empty()) {
            result = InitBridge::shared().setBaseDirectory(modelBaseDirectory);
            if (result != RAC_SUCCESS) {
                LOGE("Failed to set base directory: %d", result);
                // Continue - not fatal, but model paths may not work correctly
            }
        } else {
            LOGE("Unable to resolve model base directory - model paths may not work correctly!");
        }

        // 3. Initialize model registry
        result = ModelRegistryBridge::shared().initialize();
        if (result != RAC_SUCCESS) {
            LOGE("Failed to initialize model registry: %d", result);
            // Continue - not fatal
        }

        // 4. Initialize file manager bridge (POSIX-based I/O for C++ business logic)
        FileManagerBridge::shared().initialize();
        FileManagerBridge::shared().createDirectoryStructure();

        // 4b. Initialize storage analyzer with platform file callbacks.
        // Storage aggregation stays in commons; RN only supplies filesystem
        // primitives through the C++ FileManagerBridge.
        {
            StoragePlatformCallbacks storageCallbacks;
            storageCallbacks.calculateDirSize = [](const std::string& path) -> int64_t {
                return FileManagerBridge::shared().calculateDirectorySize(path);
            };
            storageCallbacks.getFileSize = [](const std::string& path) -> int64_t {
                const auto* callbacks = FileManagerBridge::shared().getCallbacks();
                if (!callbacks || !callbacks->get_file_size) return -1;
                return callbacks->get_file_size(path.c_str(), callbacks->user_data);
            };
            storageCallbacks.pathExists = [](const std::string& path) -> std::pair<bool, bool> {
                const auto* callbacks = FileManagerBridge::shared().getCallbacks();
                if (!callbacks || !callbacks->path_exists) return {false, false};
                rac_bool_t isDirectory = RAC_FALSE;
                bool exists = callbacks->path_exists(
                    path.c_str(),
                    &isDirectory,
                    callbacks->user_data) == RAC_TRUE;
                return {exists, isDirectory == RAC_TRUE};
            };
            storageCallbacks.getAvailableSpace = []() -> int64_t {
                const auto* callbacks = FileManagerBridge::shared().getCallbacks();
                if (!callbacks || !callbacks->get_available_space) return 0;
                return callbacks->get_available_space(callbacks->user_data);
            };
            storageCallbacks.getTotalSpace = []() -> int64_t {
                const auto* callbacks = FileManagerBridge::shared().getCallbacks();
                if (!callbacks || !callbacks->get_total_space) return 0;
                return callbacks->get_total_space(callbacks->user_data);
            };
            StorageBridge::shared().setPlatformCallbacks(storageCallbacks);
        }

        result = StorageBridge::shared().initialize();
        if (result != RAC_SUCCESS) {
            LOGE("Failed to initialize storage analyzer: %d", result);
            // Continue - not fatal
        }

        // 5. Initialize telemetry (matches Swift's CppBridge.Telemetry.initialize)
        // This creates the C++ telemetry manager and registers HTTP callback
        {
          std::string persistentDeviceId;
          rac_result_t deviceIdResult =
              InitBridge::shared().getPersistentDeviceUUID(persistentDeviceId);
          std::string deviceModel = InitBridge::shared().getDeviceModel();
          std::string osVersion = InitBridge::shared().getOSVersion();

          if (deviceIdResult == RAC_SUCCESS) {
            TelemetryBridge::shared().initialize(
                env, persistentDeviceId, deviceModel, osVersion,
                platformFromConfig,
                sdkVersionFromConfig // Use version from config
            );

            // Register analytics events callback to route events to telemetry
            TelemetryBridge::shared().registerEventsCallback();
          } else {
            LOGE("Cannot initialize telemetry: device ID resolution failed: %d",
                 deviceIdResult);
          }
        }

        // Commons fetches model assignments itself through the registered HTTP
        // transport, with its own URL, key and access token.

        LOGI("Core SDK initialized successfully");
        return true;
    });
}

std::shared_ptr<Promise<std::shared_ptr<ArrayBuffer>>>
HybridRunAnywhereCore::completeServicesInitialization() {
    return Promise<std::shared_ptr<ArrayBuffer>>::async([this]() -> std::shared_ptr<ArrayBuffer> {
        std::lock_guard<std::mutex> lock(initMutex_);

        LOGI("Completing native services initialization...");
        std::vector<uint8_t> resultBytes;
        rac_result_t result = InitBridge::shared().completeServicesInitialization(resultBytes);
        if (result != RAC_SUCCESS) {
            setLastError("Failed to complete services initialization: " + std::to_string(result));
            throw std::runtime_error("RAC_RESULT=" + std::to_string(result) +
                                     " phase2");
        }

        // Serialized RASdkInitResult; empty when Phase 2 ran in deferred mode.
        if (resultBytes.empty()) {
            return ArrayBuffer::allocate(0);
        }
        return ArrayBuffer::copy(resultBytes.data(), resultBytes.size());
    });
}

std::shared_ptr<Promise<std::shared_ptr<ArrayBuffer>>>
HybridRunAnywhereCore::retryHTTPSetupProto() {
  return Promise<std::shared_ptr<ArrayBuffer>>::async(
      [this]() -> std::shared_ptr<ArrayBuffer> {
        std::lock_guard<std::mutex> lock(initMutex_);

        std::vector<uint8_t> resultBytes;
        rac_result_t result = InitBridge::shared().retryHTTPSetup(resultBytes);
        if (result != RAC_SUCCESS) {
          setLastError("HTTP retry failed: " + std::to_string(result));
          throw std::runtime_error("RAC_RESULT=" + std::to_string(result) +
                                   " retry_http");
        }
        // Serialized RASdkInitResult; empty when no retry result is produced.
        if (resultBytes.empty()) {
          return ArrayBuffer::allocate(0);
        }
        return ArrayBuffer::copy(resultBytes.data(), resultBytes.size());
      });
}

// Canonical rac_result_t -> serialized SDKError mapping. Mirrors Swift
// RASDKError.from(rcResult:) over commons rac_result_to_proto_error.
std::shared_ptr<Promise<std::shared_ptr<ArrayBuffer>>>
HybridRunAnywhereCore::resultToProtoErrorProto(double code) {
    return Promise<std::shared_ptr<ArrayBuffer>>::async([code]() -> std::shared_ptr<ArrayBuffer> {
        const auto rc = static_cast<rac_result_t>(static_cast<int32_t>(code));
        if (rc == RAC_SUCCESS) {
            return ArrayBuffer::allocate(0);
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        rac_result_t status = rac_result_to_proto_error(rc, &out);
        std::shared_ptr<ArrayBuffer> buffer;
        if (status == RAC_SUCCESS && out.data && out.size > 0) {
            buffer = ArrayBuffer::copy(out.data, out.size);
        } else {
            buffer = ArrayBuffer::allocate(0);
        }
        rac_proto_buffer_free(&out);
        return buffer;
    });
}

// Process-wide Hugging Face token → commons rac_http_hf_token_set. Auth is
// applied in the C++ dispatch layer (https HF hosts only, caller
// Authorization wins), shared by every SDK. Empty string clears the token
// and disables the HF_TOKEN env fallback.
std::shared_ptr<Promise<void>>
HybridRunAnywhereCore::setHfToken(const std::string &token) {
  return Promise<void>::async(
      [token]() { rac_http_hf_token_set(token.c_str()); });
}

std::shared_ptr<Promise<void>> HybridRunAnywhereCore::destroy() {
  return Promise<void>::async([this]() {
    std::lock_guard<std::mutex> lock(initMutex_);

    LOGI("Destroying Core SDK...");

    // Tear down voice/component globals + the
    // commons lifecycle registry FIRST so any in-flight component
    // callbacks/streams stop referencing soon-to-be-destroyed bridges.
    // Defined in HybridRunAnywhereCore+Voice.cpp.
    resetAllGlobalComponentHandles();

    // Quiesce non-telemetry bridges before the canonical Commons shutdown.
    FileManagerBridge::shared().shutdown();
    StorageBridge::shared().shutdown();
    ModelRegistryBridge::shared().shutdown();

    // Publish the terminal lifecycle event while telemetry, HTTP, and the
    // platform adapter remain alive. Telemetry shutdown then flushes that
    // event before RN-owned credentials and callback storage are released.
    InitBridge::shared().shutdownCommons();
    TelemetryBridge::shared().shutdown();
    InitBridge::shared().releasePlatformState();

    LOGI("Core SDK destroyed");
  });
}

std::shared_ptr<Promise<bool>> HybridRunAnywhereCore::isInitialized() {
  return Promise<bool>::async(
      []() { return InitBridge::shared().isInitialized(); });
}

// ============================================================================
// Logging
// ============================================================================

std::shared_ptr<Promise<void>>
HybridRunAnywhereCore::loggerSetMinLevel(double level) {
  return Promise<void>::async([level]() {
    rac_logger_set_min_level(
        static_cast<rac_log_level_t>(static_cast<int>(level)));
  });
}

std::shared_ptr<Promise<double>>
HybridRunAnywhereCore::loggerGetMinLevel() {
  return Promise<double>::async([]() {
    return static_cast<double>(rac_logger_get_min_level());
  });
}


// ============================================================================
// Helper Methods
// ============================================================================

void HybridRunAnywhereCore::setLastError(const std::string& error) {
    {
        std::lock_guard<std::mutex> lock(errorMutex_);
        lastError_ = error;
    }
    LOGE("%s", error.c_str());
}

} // namespace margelo::nitro::runanywhere

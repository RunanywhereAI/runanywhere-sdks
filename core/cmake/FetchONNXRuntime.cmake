# FetchONNXRuntime.cmake
# Downloads and configures ONNX Runtime pre-built binaries

include(FetchContent)

# Load versions from centralized VERSIONS file (SINGLE SOURCE OF TRUTH)
# All versions are defined in VERSIONS file - no hardcoded fallbacks needed
include(LoadVersions)

if(TARGET onnxruntime)
    message(STATUS "ONNX Runtime target already configured — reusing existing imported target.")
    return()
endif()

# Validate required versions are loaded
if(NOT DEFINED RAC_ONNX_VERSION_IOS OR "${RAC_ONNX_VERSION_IOS}" STREQUAL "")
    message(FATAL_ERROR "RAC_ONNX_VERSION_IOS not defined by LoadVersions")
endif()
if(NOT DEFINED RAC_ONNX_VERSION_MACOS OR "${RAC_ONNX_VERSION_MACOS}" STREQUAL "")
    message(FATAL_ERROR "RAC_ONNX_VERSION_MACOS not defined by LoadVersions")
endif()
if(NOT DEFINED RAC_ONNX_VERSION_LINUX OR "${RAC_ONNX_VERSION_LINUX}" STREQUAL "")
    message(FATAL_ERROR "RAC_ONNX_VERSION_LINUX not defined by LoadVersions")
endif()

message(STATUS "ONNX Runtime versions: iOS=${RAC_ONNX_VERSION_IOS}, Android=${RAC_ONNX_VERSION_ANDROID}, macOS=${RAC_ONNX_VERSION_MACOS}, Linux=${RAC_ONNX_VERSION_LINUX}")

include(RacFetchArchive)
include(RacONNXRegistry)

# Vendored ONNX and Sherpa artifacts live under core/third_party.
# Anchor all local lookups on this module path so the single-root CMake build no
# longer needs a repo-root third_party symlink.
set(RAC_COMMONS_THIRD_PARTY_DIR "${CMAKE_CURRENT_LIST_DIR}/../third_party")

if(EMSCRIPTEN)
    # ==========================================================================
    # Emscripten/WASM: Prefer the vendored static archive if present.
    # When core/third_party/onnxruntime-wasm/lib/libonnxruntime.a
    # is staged, create a STATIC IMPORTED target so
    # engines/onnx and engines/sherpa link against it. Otherwise fall back to
    # an INTERFACE-only target so builds that don't enable ONNX still work —
    # sherpa-onnx's build tree has historically supplied the headers.
    #
    # Override with -DRAC_ONNX_WASM_RUNTIME_DIR=.../onnxruntime-wasm-webgpu for
    # the speech WebGPU twin (Asyncify + ORT WebGPU EP archive).
    # ==========================================================================
    if(DEFINED RAC_ONNX_WASM_RUNTIME_DIR AND NOT RAC_ONNX_WASM_RUNTIME_DIR STREQUAL "")
        set(ONNX_WASM_ROOT "${RAC_ONNX_WASM_RUNTIME_DIR}")
    else()
        set(ONNX_WASM_ROOT "${RAC_COMMONS_THIRD_PARTY_DIR}/onnxruntime-wasm")
    endif()
    set(ONNX_WASM_LIB "${ONNX_WASM_ROOT}/lib/libonnxruntime.a")
    set(ONNX_WASM_HEADERS "${ONNX_WASM_ROOT}/include")

    if(EXISTS "${ONNX_WASM_LIB}")
        message(STATUS "ONNX Runtime WASM: static archive at ${ONNX_WASM_LIB}")

        add_library(onnxruntime STATIC IMPORTED GLOBAL)
        set_target_properties(onnxruntime PROPERTIES
            IMPORTED_LOCATION "${ONNX_WASM_LIB}"
        )
        if(EXISTS "${ONNX_WASM_HEADERS}")
            set_target_properties(onnxruntime PROPERTIES
                INTERFACE_INCLUDE_DIRECTORIES "${ONNX_WASM_HEADERS}"
            )
            message(STATUS "ONNX Runtime WASM headers: ${ONNX_WASM_HEADERS}")
        endif()
    else()
        message(STATUS "ONNX Runtime: Creating INTERFACE-only target for "
                       "Emscripten/WASM (no vendored static archive)")

        add_library(onnxruntime INTERFACE)

        if(EXISTS "${ONNX_WASM_HEADERS}")
            target_include_directories(onnxruntime INTERFACE "${ONNX_WASM_HEADERS}")
            message(STATUS "ONNX Runtime WASM headers: ${ONNX_WASM_HEADERS}")
        else()
            # Headers will come from sherpa-onnx build tree
            message(STATUS "ONNX Runtime WASM: no local headers (expected from sherpa-onnx)")
        endif()
    endif()

elseif(IOS OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    # iOS: Use local ONNX Runtime xcframework from third_party
    # Downloaded by: core/scripts/ios/download-onnx.sh
    # NOTE: Version must match what sherpa-onnx was built against

    set(ONNX_IOS_VERSION "${RAC_ONNX_VERSION_IOS}")

    # third_party is inside runanywhere-commons
    set(ONNX_LOCAL_PATH "${RAC_COMMONS_THIRD_PARTY_DIR}/onnxruntime-ios")

    message(STATUS "Using local ONNX Runtime iOS xcframework v${ONNX_IOS_VERSION}")
    message(STATUS "ONNX Runtime path: ${ONNX_LOCAL_PATH}")

    # Verify the xcframework exists
    if(NOT EXISTS "${ONNX_LOCAL_PATH}/onnxruntime.xcframework")
        message(FATAL_ERROR "ONNX Runtime xcframework not found at ${ONNX_LOCAL_PATH}/onnxruntime.xcframework. "
                           "Run core/scripts/ios/download-onnx.sh to download and verify it.")
    endif()

    # Set onnxruntime_SOURCE_DIR to point to our local copy
    set(onnxruntime_SOURCE_DIR "${ONNX_LOCAL_PATH}")

    # Create imported target for the static framework
    add_library(onnxruntime STATIC IMPORTED GLOBAL)

    # Determine architecture-specific library path
    # Check both CMAKE_OSX_SYSROOT (case-insensitive) and IOS_PLATFORM from ios.toolchain.cmake
    string(TOLOWER "${CMAKE_OSX_SYSROOT}" _sysroot_lower)
    if(_sysroot_lower MATCHES "simulator" OR (DEFINED IOS_PLATFORM AND IOS_PLATFORM MATCHES "SIMULATOR"))
        set(ONNX_FRAMEWORK_ARCH "ios-arm64_x86_64-simulator")
    else()
        set(ONNX_FRAMEWORK_ARCH "ios-arm64")
    endif()

    set(ONNX_XCFRAMEWORK_DIR "${onnxruntime_SOURCE_DIR}/onnxruntime.xcframework")
    set(ONNX_ARCH_DIR "${ONNX_XCFRAMEWORK_DIR}/${ONNX_FRAMEWORK_ARCH}")

    # The xcframework may have different structures:
    # 1. Static lib directly in arch folder: ios-arm64/libonnxruntime.a
    # 2. Inside framework folder: ios-arm64/onnxruntime.framework/onnxruntime
    if(EXISTS "${ONNX_ARCH_DIR}/libonnxruntime.a")
        set(ONNX_LIB_PATH "${ONNX_ARCH_DIR}/libonnxruntime.a")
    elseif(EXISTS "${ONNX_ARCH_DIR}/onnxruntime.a")
        set(ONNX_LIB_PATH "${ONNX_ARCH_DIR}/onnxruntime.a")
    elseif(EXISTS "${ONNX_ARCH_DIR}/onnxruntime.framework/onnxruntime")
        set(ONNX_LIB_PATH "${ONNX_ARCH_DIR}/onnxruntime.framework/onnxruntime")
    else()
        message(FATAL_ERROR "Could not find ONNX Runtime library in ${ONNX_ARCH_DIR}")
    endif()

    # Headers can be at xcframework root, arch folder, or in the local path
    set(ONNX_HEADER_DIRS "")
    if(EXISTS "${ONNX_XCFRAMEWORK_DIR}/Headers")
        list(APPEND ONNX_HEADER_DIRS "${ONNX_XCFRAMEWORK_DIR}/Headers")
    endif()
    if(EXISTS "${ONNX_LOCAL_PATH}/Headers")
        list(APPEND ONNX_HEADER_DIRS "${ONNX_LOCAL_PATH}/Headers")
    endif()
    if(EXISTS "${ONNX_ARCH_DIR}/onnxruntime.framework/Headers")
        list(APPEND ONNX_HEADER_DIRS "${ONNX_ARCH_DIR}/onnxruntime.framework/Headers")
    endif()

    set_target_properties(onnxruntime PROPERTIES
        IMPORTED_LOCATION "${ONNX_LIB_PATH}"
        INTERFACE_INCLUDE_DIRECTORIES "${ONNX_HEADER_DIRS}"
    )

    # Also set linker flags for the framework
    set_target_properties(onnxruntime PROPERTIES
        INTERFACE_LINK_LIBRARIES "-framework Foundation;-framework CoreML"
    )

    message(STATUS "ONNX Runtime iOS arch dir: ${ONNX_ARCH_DIR}")
    message(STATUS "ONNX Runtime static library: ${ONNX_LIB_PATH}")
    message(STATUS "ONNX Runtime headers: ${ONNX_HEADER_DIRS}")

elseif(ANDROID)
    # Android: Use ONNX Runtime from Sherpa-ONNX (16KB aligned in v1.12.20+)
    # Sherpa-ONNX version is loaded from the canonical VERSIONS file.
    # Sherpa-ONNX bundles a compatible version of ONNX Runtime
    # Downloaded by: core/scripts/android/download-sherpa-onnx.sh
    # Anchor on this module's location so the lookup is stable under the
    # single-root CMake layout, where CMAKE_SOURCE_DIR is the repo
    # root but download-sherpa-onnx.sh populates core/third_party/.
    set(SHERPA_ONNX_DIR "${CMAKE_CURRENT_LIST_DIR}/../third_party/sherpa-onnx-android")

    # Check if Sherpa-ONNX libraries exist
    if(EXISTS "${SHERPA_ONNX_DIR}/jniLibs/${ANDROID_ABI}/libonnxruntime.so")
        message(STATUS "Using ONNX Runtime from Sherpa-ONNX (16KB aligned)")

        set(ONNX_LIB_PATH "${SHERPA_ONNX_DIR}/jniLibs/${ANDROID_ABI}/libonnxruntime.so")
        set(ONNX_HEADER_PATH "${SHERPA_ONNX_DIR}/include")

        add_library(onnxruntime SHARED IMPORTED GLOBAL)
        set_target_properties(onnxruntime PROPERTIES
            IMPORTED_LOCATION "${ONNX_LIB_PATH}"
        )
        target_include_directories(onnxruntime INTERFACE "${ONNX_HEADER_PATH}")

        # Sherpa-ONNX Android prebuilts only ship the C API header. Use the
        # matching, SHA-256-pinned Maven AAR when C++ headers were not staged
        # by download-sherpa-onnx.sh.
        if(NOT EXISTS "${ONNX_HEADER_PATH}/onnxruntime_cxx_api.h")
            if(NOT DEFINED RAC_ONNX_ANDROID_AAR_SHA256 OR "${RAC_ONNX_ANDROID_AAR_SHA256}" STREQUAL "")
                message(FATAL_ERROR "RAC_ONNX_ANDROID_AAR_SHA256 is required for verified Android headers")
            endif()
            rac_onnx_stage_android_headers(ONNX_CXX_HEADER_DIR
                "${RAC_ONNX_VERSION_ANDROID}" "${RAC_ONNX_ANDROID_AAR_SHA256}")
            target_include_directories(onnxruntime INTERFACE "${ONNX_CXX_HEADER_DIR}")
            message(STATUS "ONNX Runtime C++ headers: ${ONNX_CXX_HEADER_DIR}")
        endif()

        message(STATUS "ONNX Runtime Android library: ${ONNX_LIB_PATH}")
        message(STATUS "ONNX Runtime Android headers: ${ONNX_HEADER_PATH}")
    else()
        message(FATAL_ERROR
            "Sherpa-ONNX not found. Please run, from the repo root: "
            "bash core/scripts/android/download-sherpa-onnx.sh")
    endif()

elseif(APPLE)
    # macOS: Prefer the pinned static ONNX Runtime built with Sherpa-ONNX. This
    # is the release path: the archive is folded into RABackendONNX.xcframework
    # so SwiftPM consumers never need an unshipped dylib at runtime.
    #
    # Developer builds may still use the separately downloaded dylib when the
    # static inventory is absent. Release callers set
    # RAC_REQUIRE_STATIC_ONNXRT=ON, which converts that fallback into a hard
    # failure.

    set(ONNX_MACOS_VERSION "${RAC_ONNX_VERSION_MACOS}")
    set(ONNX_MACOS_DIR "${RAC_COMMONS_THIRD_PARTY_DIR}/onnxruntime-macos")
    set(ONNX_MACOS_STATIC_DIR "${RAC_COMMONS_THIRD_PARTY_DIR}/sherpa-onnx-macos")

    if(EXISTS "${ONNX_MACOS_STATIC_DIR}/lib/libonnxruntime.a" AND
       EXISTS "${ONNX_MACOS_STATIC_DIR}/include/onnxruntime_c_api.h" AND
       EXISTS "${ONNX_MACOS_STATIC_DIR}/include/onnxruntime_cxx_api.h")
        message(STATUS "Using pinned static ONNX Runtime macOS inventory from ${ONNX_MACOS_STATIC_DIR}")

        add_library(onnxruntime STATIC IMPORTED GLOBAL)
        set_target_properties(onnxruntime PROPERTIES
            IMPORTED_LOCATION "${ONNX_MACOS_STATIC_DIR}/lib/libonnxruntime.a"
            INTERFACE_INCLUDE_DIRECTORIES "${ONNX_MACOS_STATIC_DIR}/include"
            INTERFACE_LINK_LIBRARIES "-framework Foundation;-framework CoreML"
        )
    elseif(RAC_REQUIRE_STATIC_ONNXRT)
        message(FATAL_ERROR
            "RAC_REQUIRE_STATIC_ONNXRT=ON, but the complete macOS static ONNX Runtime inventory is missing under ${ONNX_MACOS_STATIC_DIR}. "
            "Run core/scripts/macos/download-sherpa-onnx.sh first.")
    elseif(EXISTS "${ONNX_MACOS_DIR}/lib/libonnxruntime.dylib")
        # Use local ONNX Runtime
        message(STATUS "Using local ONNX Runtime macOS from ${ONNX_MACOS_DIR}")

        set(onnxruntime_SOURCE_DIR "${ONNX_MACOS_DIR}")

        add_library(onnxruntime SHARED IMPORTED GLOBAL)

        # Get the versioned dylib name for proper linking
        file(GLOB ONNX_DYLIB_FILES "${ONNX_MACOS_DIR}/lib/libonnxruntime*.dylib")
        list(GET ONNX_DYLIB_FILES 0 ONNX_DYLIB_PATH)

        set_target_properties(onnxruntime PROPERTIES
            IMPORTED_LOCATION "${ONNX_MACOS_DIR}/lib/libonnxruntime.dylib"
        )

        target_include_directories(onnxruntime INTERFACE
            "${ONNX_MACOS_DIR}/include"
        )

        # Add rpath for finding the dylib at runtime
        set_target_properties(onnxruntime PROPERTIES
            INTERFACE_LINK_LIBRARIES "-Wl,-rpath,@executable_path/../Frameworks"
        )

        message(STATUS "ONNX Runtime macOS library: ${ONNX_MACOS_DIR}/lib/libonnxruntime.dylib")
        message(STATUS "ONNX Runtime macOS headers: ${ONNX_MACOS_DIR}/include")
    else()
        # Download ONNX Runtime if not present.
        # ORT v1.24+ ships per-arch tarballs only (no more osx-universal2).
        # Select the right artifact based on the host architecture.
        message(STATUS "Local ONNX Runtime not found, downloading...")
        if(CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "arm64" OR CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "aarch64")
            set(ONNX_MACOS_ARCH "arm64")
            set(ONNX_NUGET_RID "osx-arm64")
        else()
            set(ONNX_MACOS_ARCH "x86_64")
            set(ONNX_NUGET_RID "osx-x64")
        endif()
        set(ONNX_URL "https://github.com/microsoft/onnxruntime/releases/download/v${ONNX_MACOS_VERSION}/onnxruntime-osx-${ONNX_MACOS_ARCH}-${ONNX_MACOS_VERSION}.tgz")
        message(STATUS "ONNX Runtime macOS URL: ${ONNX_URL}")

        rac_onnx_fetch_release_or_nuget(onnxruntime_SOURCE_DIR "${ONNX_URL}"
            "${ONNX_NUGET_RID}" "${ONNX_MACOS_VERSION}" "${RAC_ONNX_NUGET_SHA256}")

        add_library(onnxruntime SHARED IMPORTED GLOBAL)

        set_target_properties(onnxruntime PROPERTIES
            IMPORTED_LOCATION "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.dylib"
        )

        target_include_directories(onnxruntime INTERFACE
            "${onnxruntime_SOURCE_DIR}/include"
        )

        message(STATUS "ONNX Runtime macOS library: ${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.dylib")
    endif()

elseif(UNIX)
    # Linux: Download Linux binaries
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        set(ONNX_URL "https://github.com/microsoft/onnxruntime/releases/download/v${RAC_ONNX_VERSION_LINUX}/onnxruntime-linux-aarch64-${RAC_ONNX_VERSION_LINUX}.tgz")
        set(ONNX_NUGET_RID "linux-arm64")
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64)$")
        set(ONNX_URL "https://github.com/microsoft/onnxruntime/releases/download/v${RAC_ONNX_VERSION_LINUX}/onnxruntime-linux-x64-${RAC_ONNX_VERSION_LINUX}.tgz")
        set(ONNX_NUGET_RID "linux-x64")
    elseif(NOT FETCHCONTENT_SOURCE_DIR_ONNXRUNTIME)
        message(FATAL_ERROR "Unsupported Linux architecture for ONNX Runtime: ${CMAKE_SYSTEM_PROCESSOR}")
    endif()

    # Other architectures reach this only with their own source tree, so the URL
    # and package id stay empty and unused.
    rac_onnx_fetch_release_or_nuget(onnxruntime_SOURCE_DIR "${ONNX_URL}"
        "${ONNX_NUGET_RID}" "${RAC_ONNX_VERSION_LINUX}" "${RAC_ONNX_NUGET_SHA256}")

    add_library(onnxruntime SHARED IMPORTED GLOBAL)

    set_target_properties(onnxruntime PROPERTIES
        IMPORTED_LOCATION "${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so"
    )

    target_include_directories(onnxruntime INTERFACE
        "${onnxruntime_SOURCE_DIR}/include"
    )

    message(STATUS "ONNX Runtime Linux library: ${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so")

elseif(WIN32)
    # Windows: Download Windows binaries
    if(NOT DEFINED RAC_ONNX_VERSION_WINDOWS OR "${RAC_ONNX_VERSION_WINDOWS}" STREQUAL "")
        message(FATAL_ERROR "RAC_ONNX_VERSION_WINDOWS not defined by LoadVersions")
    endif()

    # Pick the package from the build target. CMAKE_SYSTEM_PROCESSOR reports the
    # ARM64 host even for an x64 build on an ARM64 machine, so it comes last.
    # CMAKE_VS_PLATFORM_NAME is -A without any ",version=" suffix.
    if(CMAKE_VS_PLATFORM_NAME)
        set(_onnx_win_arch "${CMAKE_VS_PLATFORM_NAME}")
    elseif(CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
        set(_onnx_win_arch "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
    else()
        set(_onnx_win_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    if(_onnx_win_arch MATCHES "^([Aa][Rr][Mm]64|aarch64|AARCH64)$")
        set(ONNX_URL "https://github.com/microsoft/onnxruntime/releases/download/v${RAC_ONNX_VERSION_WINDOWS}/onnxruntime-win-arm64-${RAC_ONNX_VERSION_WINDOWS}.zip")
        set(ONNX_NUGET_RID "win-arm64")
    elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(ONNX_URL "https://github.com/microsoft/onnxruntime/releases/download/v${RAC_ONNX_VERSION_WINDOWS}/onnxruntime-win-x64-${RAC_ONNX_VERSION_WINDOWS}.zip")
        set(ONNX_NUGET_RID "win-x64")
    else()
        set(ONNX_URL "https://github.com/microsoft/onnxruntime/releases/download/v${RAC_ONNX_VERSION_WINDOWS}/onnxruntime-win-x86-${RAC_ONNX_VERSION_WINDOWS}.zip")
        set(ONNX_NUGET_RID "win-x86")
    endif()

    rac_onnx_fetch_release_or_nuget(onnxruntime_SOURCE_DIR "${ONNX_URL}"
        "${ONNX_NUGET_RID}" "${RAC_ONNX_VERSION_WINDOWS}" "${RAC_ONNX_NUGET_SHA256}")

    add_library(onnxruntime SHARED IMPORTED GLOBAL)

    set_target_properties(onnxruntime PROPERTIES
        IMPORTED_IMPLIB "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.lib"
        IMPORTED_LOCATION "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll"
    )

    target_include_directories(onnxruntime INTERFACE
        "${onnxruntime_SOURCE_DIR}/include"
    )

    message(STATUS "ONNX Runtime Windows library: ${onnxruntime_SOURCE_DIR}/lib/onnxruntime.lib")

else()
    message(FATAL_ERROR "Unsupported platform for ONNX Runtime")
endif()

#!/bin/bash
# Download the pinned ONNX Runtime iOS xcframework from Microsoft's NuGet package.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ONNX_DIR="${ROOT_DIR}/third_party/onnxruntime-ios"

# Load versions from centralized VERSIONS file (SINGLE SOURCE OF TRUTH)
source "${SCRIPT_DIR}/../load-versions.sh"

# Use version from VERSIONS file - no hardcoded fallbacks
if [ -z "${ONNX_VERSION_IOS:-}" ]; then
    echo "ERROR: ONNX_VERSION_IOS not loaded from VERSIONS file" >&2
    exit 1
fi
if [ -z "${ONNX_NUGET_SHA256:-}" ] || [ -z "${ONNX_NUGET_IOS_SHA256:-}" ]; then
    echo "ERROR: ONNX Runtime NuGet checksums not loaded from VERSIONS file" >&2
    exit 1
fi
ONNX_VERSION="${ONNX_VERSION_IOS}"
DOWNLOAD_URL="https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${ONNX_VERSION}/microsoft.ml.onnxruntime.${ONNX_VERSION}.nupkg"

echo "Downloading ONNX Runtime iOS xcframework v${ONNX_VERSION}..."

# Create temp directory for download
TEMP_DIR=$(mktemp -d)
trap 'rm -rf "${TEMP_DIR}"' EXIT
TEMP_NUPKG="${TEMP_DIR}/onnxruntime.nupkg"
TEMP_ZIP="${TEMP_DIR}/onnxruntime.zip"

verify_sha256() {
    local file="$1" expected="$2" label="$3" actual
    actual="$(shasum -a 256 "${file}" | awk '{print $1}')"
    if [ "${actual}" != "${expected}" ]; then
        echo "ERROR: ${label} checksum mismatch" >&2
        echo "  expected: ${expected}" >&2
        echo "  actual:   ${actual}" >&2
        exit 1
    fi
}

echo "Downloading from ${DOWNLOAD_URL}..."
curl -fSL --retry 3 --connect-timeout 30 --max-time 600 --retry-max-time 900 --progress-bar \
    -o "${TEMP_NUPKG}" "${DOWNLOAD_URL}"
verify_sha256 "${TEMP_NUPKG}" "${ONNX_NUGET_SHA256}" "ONNX Runtime NuGet package"
unzip -p "${TEMP_NUPKG}" runtimes/ios/native/onnxruntime.xcframework.zip > "${TEMP_ZIP}"
verify_sha256 "${TEMP_ZIP}" "${ONNX_NUGET_IOS_SHA256}" "ONNX Runtime NuGet XCFramework"

echo "Download complete. Size: $(du -h "${TEMP_ZIP}" | cut -f1)"

# Extract and validate before replacing an existing copy.
echo "Extracting xcframework..."

# Unzip to temp directory first
unzip -q "${TEMP_ZIP}" -d "${TEMP_DIR}/extracted"

# Find and copy the xcframework
XCFRAMEWORK=$(find "${TEMP_DIR}/extracted" -name "onnxruntime.xcframework" -type d | head -1)
if [ -z "${XCFRAMEWORK}" ]; then
    echo "Error: onnxruntime.xcframework not found in archive"
    ls -R "${TEMP_DIR}/extracted"
    exit 1
fi

if [ ! -f "${XCFRAMEWORK}/ios-arm64/onnxruntime.framework/onnxruntime" ] || \
   [ ! -f "${XCFRAMEWORK}/ios-arm64/onnxruntime.framework/Headers/onnxruntime_c_api.h" ] || \
   [ ! -f "${XCFRAMEWORK}/ios-arm64_x86_64-simulator/onnxruntime.framework/onnxruntime" ]; then
    echo "Error: verified ONNX Runtime XCFramework is missing a required iOS slice or header" >&2
    exit 1
fi

STAGED_DIR="${TEMP_DIR}/staged"
mkdir -p "${STAGED_DIR}"
cp -R "${XCFRAMEWORK}" "${STAGED_DIR}/"

# FetchONNXRuntime.cmake reads headers from ${ONNX_DIR}/Headers; this package only
# has them inside the framework.
cp -R "${XCFRAMEWORK}/ios-arm64/onnxruntime.framework/Headers" "${STAGED_DIR}/"

mkdir -p "$(dirname "${ONNX_DIR}")"
rm -rf "${ONNX_DIR}"
mv "${STAGED_DIR}" "${ONNX_DIR}"

echo ""
echo "✅ ONNX Runtime xcframework downloaded to ${ONNX_DIR}/onnxruntime.xcframework"
echo ""
echo "Contents:"
ls -lh "${ONNX_DIR}/onnxruntime.xcframework"

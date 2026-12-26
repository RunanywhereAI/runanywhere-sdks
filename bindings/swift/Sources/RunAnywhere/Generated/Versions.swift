// =============================================================================
// Centralized version constants for the Swift SDK.
// =============================================================================
//
// Do not hand-edit; run scripts/release/sync-versions.sh to refresh.
//
// These constants are the single source of truth for:
//   * the SDK version string emitted in telemetry events / release
//     XCFramework URLs in Package.swift,
//   * the swift-tools-version pinned in the Package.swift files (root,
//     bindings/swift, bindings/swift/example),
//   * the version floors used in the `.upToNextMinor(from:)` constraints for
//     each SPM dependency,
//   * native dependency versions exposed by Swift runtime modules.
//
// The Package.swift files cannot `import` this module (SwiftPM manifests run
// in a sandbox without access to the package's own sources), so when these
// values change the version literals embedded in Package.swift must be
// updated in lock-step. `scripts/release/sync-versions.sh` (T4.3 follow-up) reads
// this file with `swift run` or a Mint-pinned `swift-format` and rewrites the
// Package.swift literals so they cannot drift.
// =============================================================================

/// Centralized version constants for the Swift SDK. Do not hand-edit;
/// run scripts/release/sync-versions.sh to refresh.
public enum RAVersions {
    public static let sdkVersion = "0.20.37"
    public static let swiftToolsVersion = "6.2"
    // Pinned SPM dep version floors (must match Package.swift) — bumped in T5.4.
    public static let swiftProtobuf = "1.38.0"
    // Unused: the SDK no longer depends on DeviceKit. Kept so apps that read it still compile.
    public static let deviceKit = "5.8.0"
    public static let swiftCrypto = "3.15.1"
    public static let files = "4.3.0"
    // Mirrors core/VERSIONS::ONNX_VERSION_IOS.
    public static let onnxRuntimeIOS = "1.28.0"
}

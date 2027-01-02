require "json"

package = JSON.parse(File.read(File.join(__dir__, "package.json")))

Pod::Spec.new do |s|
  s.name         = "RunAnywhereCore"
  s.module_name  = "RunAnywhereCore"
  s.version      = package["version"]
  s.summary      = package["description"]
  s.homepage     = "https://runanywhere.ai"
  s.license      = { type: "RunAnywhere License", file: "LICENSE" }
  s.authors      = "RunAnywhere AI"

  s.platforms    = { :ios => "17.5" }
  # The Swift code of this pod does not compile in Swift 6 mode, which "6.2" stands for.
  s.swift_version = "5.0"
  # TEMP: the source tag is pinned to the last release that was actually
  # tagged, not to s.version. s.version tracks package.json and leads the
  # published release whenever a release republishes only some packages, and
  # a tag built from s.version then resolves to one that was never pushed, so
  # `pod install` fails outright. Mirrors asset_version in the Flutter
  # podspecs. Bump back in step with the SwiftPM pin once a matching release
  # exists; check_release_version_coherence.sh enforces that they agree.
  source_tag_version = '0.21.2'
  s.source       = { :git => "https://github.com/RunanywhereAI/runanywhere-sdks.git", :tag => "v#{source_tag_version}" }

  # =============================================================================
  # Core SDK - RACommons xcframework is bundled in npm package
  # No downloads needed - framework is included in ios/Binaries/
  # RAG pipeline is compiled directly into RACommons.
  # =============================================================================
  puts "[RunAnywhereCore] Using bundled xcframeworks from npm package"
  s.vendored_frameworks = [
    "ios/Binaries/RACommons.xcframework",
  ]

  # Source files
  # flutter-core-012: ios/URLSessionHttpTransport.mm is now a thin wrapper
  # that `#include`s the canonical implementation at
  # ../../../shared-apple/URLSessionHttpTransport/URLSessionHttpTransportImpl.inc.mm
  # (shared with the Flutter plugin) via a path RELATIVE to the .mm file on
  # disk, so no additional HEADER_SEARCH_PATHS entry is needed. The .inc.mm
  # itself is NOT compiled directly — it is brought in via the wrapper's
  # `#include` line.
  s.source_files = [
    "ios/**/*.{swift}",
    "ios/**/*.{h,m,mm}",
    "cpp/AudioCaptureLevel.cpp",
    "cpp/AudioCaptureLevel.hpp",
    "cpp/HybridLLM.cpp",
    "cpp/HybridLLM.hpp",
    "cpp/HybridRunAnywhereCore.cpp",
    "cpp/HybridRunAnywhereCore+*.cpp",
    "cpp/HybridRunAnywhereCore+Common.hpp",
    "cpp/HybridRunAnywhereCore.hpp",
    "cpp/HybridVoiceAgent.cpp",
    "cpp/HybridVoiceAgent.hpp",
    "cpp/bridges/**/*.{cpp,hpp}",
  ]
  # HybridAudioCapture.swift calls this class. add_nitrogen_files below names the public headers,
  # and a header that is not public is missing in the pod's module, so Swift does not see it.
  s.public_header_files = ["ios/AudioCaptureLevel.h"]
  s.preserve_paths = [
    "ios/URLSessionHttpTransport/URLSessionHttpTransportImpl.inc.mm",
  ]
  # Keep one privacy declaration at the SDK boundary. This file is an exact
  # copy of the canonical Swift SDK manifest and is validated during npm pack.
  s.resource_bundles = {
    "RunAnywhereCorePrivacy" => ["ios/PrivacyInfo.xcprivacy"],
  }

  # The .inc.mm is an include-only implementation fragment: it is guarded by an
  # `#error` unless the wrapper (ios/URLSessionHttpTransport.mm) defines
  # RAC_URLS_C_PREFIX/RAC_URLS_OBJC_PREFIX before `#include`-ing it. The broad
  # `ios/**/*.{h,m,mm}` source glob above would otherwise compile it as its own
  # translation unit and trip that guard — CocoaPods compiles every .mm matched
  # by source_files, and preserve_paths does NOT remove a file from compilation.
  # Exclude it from compiled sources: it still ships on disk via preserve_paths
  # and is pulled in through the wrapper's `#include`. Mirrors the Flutter plugin,
  # which keeps the shared .inc.mm outside its Classes/ source glob for the same
  # reason.
  s.exclude_files = [
    "ios/**/*.inc.mm",
  ]

  # Build header search paths: include the Headers root (for qualified includes
  # like "rac/core/rac_types.h") plus every subdirectory (for flat includes
  # like "rac_types.h").  Computed dynamically so new xcframework subdirectories
  # are picked up automatically.
  rac_headers_root = "ios/Binaries/RACommons.xcframework/ios-arm64/Headers"
  rac_header_dirs = Dir.glob(File.join(__dir__, rac_headers_root, "**", "*.h"))
                       .map { |f| File.dirname(f) }
                       .uniq
                       .map { |d| "$(PODS_TARGET_SRCROOT)/" + d.sub(__dir__ + "/", "") }

  s.pod_target_xcconfig = {
    "CLANG_CXX_LANGUAGE_STANDARD" => "c++17",
    "HEADER_SEARCH_PATHS" => ([
      "$(PODS_TARGET_SRCROOT)/cpp",
      "$(PODS_TARGET_SRCROOT)/cpp/bridges",
      "$(PODS_ROOT)/Headers/Public",
    ] + rac_header_dirs).join(" "),
    "GCC_PREPROCESSOR_DEFINITIONS" => "$(inherited) HAS_RACOMMONS=1 RAC_HAS_HTTP_TRANSPORT=1",
    "DEFINES_MODULE" => "YES",
    "SWIFT_OBJC_INTEROP_MODE" => "objcxx",
  }

  # ---------------------------------------------------------------------------
  # user_target_xcconfig — flags that must reach the HOSTING APP target so the
  # commons proto ABIs survive into the final RunAnywhereAI dylib.
  #
  # Why: the RN C++ bridge resolves the VLM/STT/TTS/diffusion proto entry points
  # (e.g. cpp/HybridRunAnywhereCore+Voice.cpp → dlsym(RTLD_DEFAULT,
  # "rac_vlm_stream_proto")) PURELY at runtime via dlsym — there is no link-time
  # reference. CocoaPods links the vendored static archive with a plain
  # `-l"rac_commons"`, which only pulls archive members that satisfy an
  # *undefined* symbol, so the linker dead-strips every dlsym-only proto object
  # (rac_vlm_*/rac_stt_*/rac_tts_*/diffusion). rac_llm_*/structured_output_*
  # survive only because they ARE referenced at link time. This mirrors how the
  # Flutter plugin keeps its FFI symbols (runanywhere.podspec user_target_xcconfig
  # uses -all_load + DEAD_CODE_STRIPPING=NO).
  #
  #   -force_load .../librac_commons.a  link EVERY object in the commons archive
  #        regardless of whether a symbol is referenced (targeted: only commons,
  #        not the whole app like -all_load). CocoaPods stages the vendored
  #        xcframework slice into ${PODS_XCFRAMEWORKS_BUILD_DIR}/RunAnywhereCore
  #        and the binary is librac_commons.a (linked as -l"rac_commons").
  #   -Wl,-export_dynamic  keep the force-loaded symbols in the dynamic symbol
  #        table so dlsym(RTLD_DEFAULT, ...) can still find them at runtime.
  #   DEAD_CODE_STRIPPING=NO  belt-and-suspenders: don't let the app target drop
  #        the now-linked-but-unreferenced proto objects.
  #   _DISCOVER_COMMAND_LINE_LINKER_INPUTS=NO  Xcode takes the path behind
  #        -force_load as a build input and stops with "Build input file cannot
  #        be found", because CocoaPods declares RACommons.framework as the
  #        output of its copy phase and not librac_commons.a
  #        (https://github.com/CocoaPods/CocoaPods/issues/12090).
  # ---------------------------------------------------------------------------
  s.user_target_xcconfig = {
    "OTHER_LDFLAGS" => '$(inherited) -force_load "${PODS_XCFRAMEWORKS_BUILD_DIR}/RunAnywhereCore/librac_commons.a" -Wl,-export_dynamic',
    "DEAD_CODE_STRIPPING" => "NO",
    "_DISCOVER_COMMAND_LINE_LINKER_INPUTS" => "NO",
  }

  s.libraries = "c++", "archive", "bz2", "z"
  s.frameworks = "Accelerate", "Foundation", "CoreML", "AudioToolbox", "CFNetwork", "Security", "SystemConfiguration"

  s.dependency 'React-jsi'
  s.dependency 'React-callinvoker'

  load 'nitrogen/generated/ios/RunAnywhereCore+autolinking.rb'
  add_nitrogen_files(s)

  install_modules_dependencies(s)
end

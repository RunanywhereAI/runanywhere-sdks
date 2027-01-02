# Changelog

All notable changes to the RunAnywhere Flutter SDK will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.21.2] - 2027-01-02

### Fixed

- Android: the app no longer closes with an error when it is left with the Back button and opened again. Android keeps the process after the activity has ended, and the native core still called into the Dart code that was gone.
- Log lines of the native core arrive with their own text. Under load one text could be shown under several others' categories.

## [0.21.1] - 2027-01-01

- Version bump to keep the SDK in lockstep with the React Native fix release. No change in this package.

## [0.21.0] - 2026-12-31

### Added

- RAG: BM25, reciprocal rank fusion and vector store settings on query options.
- `StructuredOutput` takes a `mode`: `constrained`, `validationOnly` or `repair`. Only llama.cpp enforces `constrained`.
- Segmentation returns confidence masks.

### Fixed

- Without an API key, usage telemetry is sent to the RunAnywhere backend without an account. It went to a host that does not exist.
- A telemetry batch that failed is sent again, also when answers arrive out of order.
- A start without an API key stays anonymous after an earlier start with one.
- A start with another API key or backend signs in again. It used the stored account of the earlier one. After this update every app with a key signs in once.
- An access token that has run out is renewed before the model catalog is refreshed.
- An API key of more than 255 characters is no longer cut off.
- A sign-out while the access token is being renewed is no longer undone by the late answer.
- Telemetry that an earlier account could not send is dropped at a start with another API key or backend. It was sent without an account.
- A model catalog refresh stops when the app signs out or starts with another API key or backend. It could send the old access token to the new backend.
- The model assignments of one account are not given to the next one that starts in the same process.
- An isolate no longer renews or uses the access token of an account that another isolate signed in to.
- A device registration that is answered after a start with another account no longer counts for that one.
- A device that was registered for one account is registered for the next one as well.
- A start that the SDK refused is no longer reported to the backend for the account that starts next.
- A backend that is busy or down no longer ends the stored sign-in.
- When two isolates start the SDK with different accounts, a start that finishes late no longer resets the sign-in of the other one.
- The last telemetry batch at shutdown is sent with the account it belongs to.
- A device registration that a renewed sign-in asks for is sent. One that fails while the SDK shuts down is repeated at the next start.
- iOS: when the backend redirects a request, the API key is not sent on to the new host.
- The package on pub.dev contains the generated Dart and Kotlin code.
- Minified Android apps keep the HTTP transport classes.
- Tools work with LFM2 models on llama.cpp. The call came back as text and the tool never ran.
- Speech to text converts float audio to the 16-bit samples the engines read. It returned noise or nothing.
- `tts.voices()` returns the voices of the loaded model. It failed on every call.
- `lora.register` and `lora.download` accept a model without metadata, and `lora.apply` finds an adapter that `lora.download` fetched. All three threw an error.
- Live speech to text goes on after a pause and returns the last sentence. It ended at the first pause, and a sentence that ended with the recording was lost. A failure is a `TranscriptionFailed` event; its message came as a transcript.
- An OCR model registered by a direct file URL keeps its category. It was loaded as a language model.
- Log level settings reach the native logger.
- The caller's system prompt is kept during structured generation.
- An explicit zero for `topP` is passed to the engine in text generation without tools. llama.cpp applies it; MLX treats zero as no top-p filter.
- An incomplete directory listing is an error instead of an empty list.

## [0.20.40] - 2026-10-17

- Version bump to keep the backend package in lockstep with the SDK release.

## [0.20.39] - 2026-10-09

- Text decisions for D1 3B, D1 Omni 600M, and GLiNER 2.5 Decide.

## [0.20.37] - 2026-09-22

### Fixed

- A plugin that is not for this host (`RAC_ERROR_CAPABILITY_UNSUPPORTED`, for example
  MLX on a C++-only build) is logged at DEBUG. A genuine load failure still warns.
- The local OpenAI-compatible server forwards context length, thread count, and GPU
  intent into llama.cpp, and keeps tool-call conversations intact for a coding harness.
- Llama.cpp streaming reports the decode-loop token count, so a generation that hits
  the max-token cap is finished as `length` instead of looking like a normal stop.

## [0.20.36] - 2026-09-02

### Added

- **OCR is a first-class modality, not just a reachable primitive.** 0.20.35 shipped
  `RAC_PRIMITIVE_OCR`, the `ocr_ops` slot and a NeuRT driver behind it — reachable from C
  and from nothing else, because every platform SDK reaches a modality through the
  lifecycle proto ABI and OCR had no component. This release adds the rest of the stack:
  `MODEL_CATEGORY_OCR` (wire 13) and `SDK_COMPONENT_OCR` (wire 14), `idl/ocr.proto`,
  `ocr_ops` on the lifecycle's loaded-model record, `rac_ocr_read_page_lifecycle_proto`,
  and Swift's `RunAnywhere.ocr` namespace with `readPage` / `recognizeLine`.
- **Regions carry a four-corner quad, not a rect.** Detectors in this family emit rotated
  boxes; flattening to an axis-aligned rectangle at the boundary throws the angle away
  before a caller can use it. `OCRRegion.boundingBox` computes the hull for callers that
  only want a rect.
- **RGBA8 and BGRA8 pages are accepted** and narrowed to packed RGB8 inside commons.
  Platform image decoders hand back four channels (CGImage gives BGRA, a canvas gives
  RGBA), and stripping alpha in each SDK is exactly the per-platform logic that belongs
  one layer down.
- **KNOWN LIMITATION — OCR transcripts are not yet correct.** The plumbing in this
  release is verified end to end on the Neural Engine: a model loads through the
  lifecycle by category, `read_page` returns regions, and their quads are in
  source-image pixels. The RECOGNIZER's text output is not right yet — on
  nvidia/nemotron-ocr-v1's own example image it returns single characters at high
  confidence. Region geometry is usable; the transcript is not. No shipping surface
  (app screen, CLI verb, catalog entry) exposes OCR in this release for that reason.

- **`recognizeLine` refuses rather than guesses.** The OCR models here are
  detector-coupled: their recognizer consumes a grid-sampled crop of the detector's
  feature map, not pixels, so there is no standalone line form. It returns
  `notSupported`, and `OCRPageResult.supportsLineRecognition` tells a caller which kind of
  model is loaded before they try.

### Fixed

- **`OCRResult.processing_time_ms` reported 0 on every read.** The C ABI leaves that field
  to the engine and the one engine filling `ocr_ops` never wrote it, so the value was
  forwarded as a confident zero. Commons owns the call boundary and now measures it there.
- **A comment in `model_lifecycle_translation.cpp` asserted `ModelCategory` has no
  `MODEL_CATEGORY_RERANK` member "by design".** It has had one since #605. Rerank genuinely
  has no component so its absence from that switch is still correct, but the stated reason
  was false — and following it is what nearly left OCR in the same state.

## [0.20.35] - 2026-09-02

### Added

- **ABI v11: `RAC_PRIMITIVE_OCR`.** NeuRT now serves nine of the vtable's ten primitive slots.
  OCR is a detector+recognizer PAIR, so `read_page` is the required verb and `recognize`
  returns `NOT_SUPPORTED` — this family's recognizer consumes a grid-sampled crop of the
  detector's feature map, not a line image. Not yet surfaced in Flutter.

## [0.20.34] - 2026-09-02

### Fixed

- NeuRT's TTS now emits **float32** PCM, matching every other engine. It emitted int16
  under the same `AUDIO_FORMAT_PCM` enum — which names a container and carries no bit
  depth — so consumers reading the documented float32 got half the samples and a
  saturated waveform, with no error anywhere.

## [0.20.33] - 2026-09-01

### Changed

- No Flutter-facing API change. The native core fills NeuRT's last null primitive
  slot: `tts_ops`, backed by Kokoro-82M across three Core ML graphs and two host
  seams. Flutter does not surface it yet. This bump keeps versions in lockstep.

## [0.20.32] - 2026-08-31

### Changed

- No Flutter-facing API change. The native core moves to plugin ABI v10, which
  promotes the reserved slot 3 to a typed `image_embedding_ops` and adds the
  `EMBED_IMAGE` primitive; Flutter does not surface it yet. This bump keeps
  versions in lockstep.

## [0.20.31] - 2026-08-27

### Changed

- No Flutter-facing API change. QHexRT's `HostOpFailed` regression on
  `qwen3.8-27b-1bit-npu` fixed (see the `runanywhere_qhexrt` changelog);
  this bump keeps versions in lockstep.

## [0.20.30] - 2026-08-27

### Changed

- No Flutter-facing API change. Electron and RCLI's QHexRT Windows packaging fixed
  (see the `runanywhere_qhexrt` changelog); this bump keeps versions in lockstep.

## [0.20.29] - 2026-08-26

### Changed

- Re-pinned NeuRT and QHexRT engine archives to neurun v0.20.29. QHexRT win-arm64
  now ships with the Bonsai fully-on-NPU 1-bit decoder (`qwen38_generate`)
  enabled, intended to address `PlanStepFailed` when running
  `qwen3.8-27b-1bit-npu` -- Windows ARM64 device validation of this exact
  pin is in progress.

## [0.20.28] - 2026-08-24

### Added

- The C++ desktop kit is now a first-class release artifact (`macos-arm64`,
  `windows-x64`, and a thin `windows-arm64` OSS kit). NeuRT and QHexRT ship as
  optional private overlays, never inside the public GitHub Release.

### Changed

- No Flutter-facing API change.

## [0.20.27] - 2026-08-24

### Changed

- The Apple Neural Engine (NeuRT) and Hexagon NPU (QHexRT) engines now ship from
  pinned, prebuilt archives published by the private engine repository rather
  than being compiled from source. Each archive is verified by SHA-256 and by a
  build receipt naming the plugin ABI version it was built against.
- The Hexagon engine's QAIRT/QNN runtime dependency is now pinned and fetched
  the same way — as a private, checksum-verified artifact from the engine
  repository, paired against the engine's own build identity so the two can
  never silently drift apart.
- No Flutter-facing API change.

## [0.20.26] - 2026-08-23

### Changed

- The Apple Neural Engine (NeuRT) and Hexagon NPU (QHexRT) engines now ship from
  pinned, prebuilt archives published by the engine repository rather than being
  compiled from private source. Each archive is verified by SHA-256 and by a build
  receipt naming the plugin ABI version it was built against, so an engine built
  against a different ABI is refused at download time instead of relinking cleanly
  and corrupting dispatch at runtime.
- No Flutter-facing API change. The effect is on provenance: the Apple xcframework
  and the Android `arm64-v8a` payload this package depends on are now traceable to a
  published artifact and its checksum.

## [0.20.25] - 2026-08-21

### Changed

- Version-train bump only; no Flutter-facing changes. This release folds the
  Electron binding's native build/package pipeline into the SDK's shared
  release workflow (`release.yml`) for the first time — no effect on
  Flutter.

## [0.20.24] - 2026-08-16

### Changed

- Reissued the 0.20.23 runtime and model-catalog train from the corrected,
  immutable release manifest after repairing Linux WebGPU packaging.

## [0.20.23] - 2026-08-16

### Changed

- Aligned the native runtime train on ONNX Runtime 1.28.0, Sherpa-ONNX 1.13.5,
  the maintained RunAnywhere llama.cpp fork, and the compatible MLX Swift line.
- Added current model catalog support and release-coherence validation across
  the SDK packages and example applications.

## [0.20.22] - 2026-08-15

### Changed

- Version bump only. This release exists so the Electron packages can be
  republished with their Windows native staging fixed: `0.20.21` shipped the
  ONNX and Sherpa backends without the vendor runtimes they link, so those two
  engines could not load on Windows x64. The Dart/Flutter surface is unchanged
  from 0.20.19 and no 0.20.22 native artifacts are produced for it.

## [0.20.21] - 2026-08-14

### Changed

- Version bump only. This release exists so the Electron packages can be
  republished carrying Windows x64 and Windows ARM64 natives; the Dart/Flutter
  surface is unchanged from 0.20.19 and no 0.20.21 native artifacts are
  published.

## [0.20.20] - 2026-08-14

### Changed

- Version bump only. This release exists so the Electron packages can be
  republished with the staging telemetry URL baked in; the Dart/Flutter surface
  is unchanged from 0.20.19 and no 0.20.20 native artifacts are published.

## [0.20.19] - 2026-08-14

- Commons: `is_model_loaded` now answers from the lifecycle store's READY state
  rather than matching on `model_id` alone, so a model whose load FAILED is no
  longer reported as loaded and no longer becomes undeletable.
- Commons: `rac_model_registry_update_download_status` allocates the replacement
  download path before mutating the registry, so a failed allocation preserves
  the existing path instead of losing it.
- Commons: streaming results report `RAC_ERROR_OUT_OF_MEMORY` on a failed string
  allocation instead of returning success with a null field.

## [0.20.18] - 2026-08-12

- Commons: backend registration failures are isolated. An engine that cannot
  register is recorded as unavailable instead of aborting SDK initialization,
  so the remaining backends keep serving.
- Suite version bump. This release also rebuilds the Electron backend plugin
  natives; that part does not affect this package.

## [0.20.17] - 2026-08-11

- Electron QHexRT backend and its commons platform-capability changes.
- Swift package is now consumable by version (`from:`) rather than only by git revision.

## [0.20.15] - 2026-08-11

- Suite version bump.

## [0.20.14] - 2026-08-09

- Suite version bump.

## [0.20.13] - 2026-08-08

- Suite version bump.

## [0.20.12] - 2026-07-28

- Suite version bump; Kotlin/QHexRT Maven release.

## [0.20.11] - 2026-07-16

- Version-aligned release with benchmark aggregation, variance reporting, and updated model catalogs.

## [0.20.10] - 2026-07-13

- CoreML diffusion enablement + macOS backend slice fixes (see SDK release notes).

## [0.20.9] - 2026-07-13

### Changed
- Version-aligned 0.20.9 release across all RunAnywhere SDKs; dev-analytics config baked into the native core at build time.

## [0.20.0] - 2026-07-12

### Changed
- Adopted the canonical 0.20 API contracts and release-native packaging.

### Removed
- Removed deprecated compatibility configuration APIs.

## [0.19.15] - 2026-07-11

### Changed
- Added request-scoped native cancellation for voice-agent turn streams and aligned generated validation with the canonical IDL.

## [0.19.13] - 2026-05-18

### Removed (BREAKING)
- **VAD callback API**: Removed `RunAnywhereVAD.activityStream`,
  `setSpeechActivityCallback`, `setAudioBufferCallback`, and
  `setStatisticsCallback`. Subscribe to `RunAnywhere.vad.streamVAD(audio)`
  instead. This brings the Flutter VAD surface in line with the Swift
  capability (`RunAnywhere+VAD.swift`).

### Changed
- **v2 architecture**: All public capability surfaces (`RunAnywhere.llm`,
  `.stt`, `.tts`, `.vad`, `.vlm`, `.voice`, `.embeddings`, `.tools`, `.rag`,
  `.models`, `.modelLifecycle`, `.downloads`, `.hardware`, `.solutions`,
  `.lora`) are now namespaced accessors on the `RunAnywhere` static entry
  point, mirroring the Swift/Kotlin/RN/Web SDKs.
- **Lifecycle-owned LLM/STT/TTS/VLM loads**: Model loading now routes
  through commons model lifecycle via the generated proto ABIs
  (`rac_*_lifecycle_proto`). Per-component handle ownership has moved
  into C++.
- **Public Voice `eventStream()`**: Voice agent surface now exposes a
  proto-typed `eventStream` mirroring Swift's `RunAnywhere.voice.events`.
- **Tool-calling session ABIs**: Tool-calling now uses session-based proto
  requests (`rac_tool_calling_*_proto`) for parity with Swift/Kotlin.
- **Plugin loader capability**: New `RunAnywherePluginLoader` surface for
  registering backend plugins (LlamaCpp/ONNX/QHexRT) from Dart.
- **Model lifecycle / registry split**: `RunAnywhereModels` (registry) and
  `RunAnywhereModelLifecycle` (load/unload/current) are now separate
  capability classes.
- **Convenience codegen**: Added generated `*.defaults()` factories
  (`VADConfiguration.defaults()`, `LLMOptions.defaults()`, etc.) so callers
  no longer hand-construct proto messages with magic defaults.

## [0.17.0] - 2026-03-09

### Added
- **QHexRT NPU Backend**: Added NPU framework enum support for Qualcomm Hexagon bundles
- **RAG Types**: Extended RAG type definitions for enhanced retrieval-augmented generation

### Changed
- Updated model type definitions to support NPU framework registration

## [0.16.0] - 2026-02-14

### Added
- **API Configuration**: Custom API configuration management for flexible backend routing
- **Keychain Store**: Secure credential storage capabilities via platform keychain
- **Dev Mode**: Development configuration support for local testing and debugging

### Fixed
- **Parameter Piping**: Fixed parameter propagation through SDK layers (#340)
- **Network Layer**: Resolved authentication and dev config networking issues
- **Simulator Scripts**: Fixed build scripts for iOS simulator targets
- **Android Models**: Updated model support handling for Android platform

### Changed
- Updated native binaries (RACommons, RABackendLLAMACPP, RABackendONNX) to latest builds
- Addressed PR #309 review feedback with critical fixes

## [0.15.11] - 2025-01-11

### Fixed
- **iOS**: Updated RACommons.xcframework to v0.1.5 with correct symbol visibility
  - The v0.1.4 xcframework had symbols that became local during linking
  - v0.1.5 xcframework properly exports all symbols as global
  - Combined with `DynamicLibrary.executable()` from 0.15.10, iOS now works correctly

## [0.15.10] - 2025-01-11

### Fixed
- **iOS**: Fixed symbol lookup by using `DynamicLibrary.executable()` instead of `DynamicLibrary.process()`
  - `process()` uses `dlsym(RTLD_DEFAULT)` which only finds GLOBAL symbols
  - `executable()` can find both global and LOCAL symbols in the main binary
  - With static linkage, xcframework symbols become local - this is the correct fix

## [0.15.9] - 2025-01-11

### Fixed
- **iOS**: Added linker flags (partial fix, superseded by 0.15.10)

### Important
- **iOS Podfile Configuration Required**: Users must configure their Podfile with `use_frameworks! :linkage => :static` for the SDK to work correctly. See README.md for complete setup instructions.

## [0.15.8] - 2025-01-10

### Added
- Initial public release on pub.dev
- Core SDK infrastructure with modular backend support
- Event bus for component communication
- Service container for dependency injection
- Native FFI bridge for on-device AI inference
- Audio capture and playback management
- Model download and management system
- Voice session management
- Structured output handling for LLM responses

### Features
- Speech-to-Text (STT) interface
- Text-to-Speech (TTS) interface with system TTS fallback
- Voice Activity Detection (VAD) interface
- LLM text generation interface with streaming support
- Voice agent orchestration
- Secure storage for API keys and credentials

### Platforms
- iOS 13.0+ support
- Android API 24+ support

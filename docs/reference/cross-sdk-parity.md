# Cross-SDK parity reference

Linked from `AGENTS.md`. A side-by-side comparison of how each SDK implements the same
cross-cutting concerns — useful when porting a fix from one SDK to another or auditing
that all five stayed in sync after a change.

| Concern | iOS Swift | Kotlin (Android) | Flutter | React Native | Web |
|---------|-----------|------------------|---------|-------------|-----|
| Entry point | `enum RunAnywhere` | `object RunAnywhere` | `RunAnywhere` (final class, static members) | `RunAnywhere` object | `RunAnywhere` object |
| Bridge layer | `CppBridge` enum + extensions | `CppBridge` object + extensions | `DartBridge` + `DartBridge*.dart` | `HybridRunAnywhereCore` (Nitro) | `LlamaCppBridge` + `SherpaONNXBridge` |
| Streaming | `AsyncStream` | `Flow` | `Stream` (`StreamController`) | `AsyncIterable` (manual iteration) | `AsyncIterable` |
| Events | `EventBus` (Combine) | `EventBus` (SharedFlow) | `EventBus` (broadcast `StreamController`) | `EventBus` (NativeEventEmitter) | `EventBus` (custom pub/sub) |
| Secure storage | Keychain | Android Keystore | Keychain (iOS) / Keystore + atomic no-backup files (Android) | Keychain (iOS) / Keystore (Android) | localStorage — **not secure**, no secrets belong here |
| HTTP transport | URLSession | OkHttp | OkHttp (Android) / URLSession (iOS) | OkHttp (Android) / URLSession (iOS) | `emscripten_fetch` / `fetch()` |

## Model-registry refresh

The public refresh operation reconciles commons' model registry with local artifacts. The
defaults and best-effort failure behavior follow Swift's `models.refresh` implementation.

| SDK | Public entry point | Defaults (`rescanLocal`, `includeRemoteCatalog`, `pruneOrphans`) | Completion and failures |
|-----|--------------------|-----------------------------------------------|-------------------------|
| Swift | `RunAnywhere.models.refresh(...)` | `true`, `false`, `false` | `async`, returns `Void`; no-op before initialization and logs/contains refresh errors. |
| Kotlin | `RunAnywhere.models.refresh(...)` | `true`, `false`, `false` | `suspend`, returns `Unit`; best-effort. |
| Flutter | `RunAnywhere.models.refresh(...)` | `true`, `false`, `false` | `Future<void>`; best-effort. |
| React Native | `RunAnywhere.models.refresh(...)` | `true`, `false`, `false` | `Promise<void>`; best-effort. |
| Web | `RunAnywhere.models.refresh(options?)` | `true`, `false`, `false` | `Promise<void>`; no-op before initialization and logs/contains adapter failures. |
| Electron | `RunAnywhere.models.refresh(options?)` | `true`, `false`, `false` | `Promise<void>`; logs/contains refresh failures. |
| Python | `runanywhere.models.refresh(options?)` / `arefresh(options?)` | `true`, `false`, `false` | `None`; no-op before initialization and logs/contains operational failures. A native extension missing the refresh ABI raises `NOT_IMPLEMENTED`. Protobuf-backed refresh requires the optional `runanywhere[rag]` extra. |

All SDKs call `rac_model_registry_refresh_proto` with serialized
`ModelRegistryRefreshRequest` bytes. Some bindings use generated protobuf codecs; React Native
hand-encodes the request and decodes result warnings from the wire because its native bridge does
not link the protobuf runtime. None should return the refreshed model rows as the result of this
operation.

`ModelRegistryRefreshResult` carries repeated `warnings` plus an optional `error`. Commons uses
warnings for diagnostic conditions such as missing platform filesystem callbacks for a requested
stage, deferred orphan pruning, or platform-owned `catalog_uri` transport that was not executed.
The public refresh verbs return `Void`/`Unit`/`None` and do not expose the native result;
bindings log decoded native warnings at warning level: Swift (`SDKLogger` in
`CppBridge.ModelRegistry.refresh`), Kotlin (`SDKLogger` through the CppBridge log path), Flutter
(`SDKLogger` in the Dart registry bridge), React Native (the SDK-controlled warning logger after
decoding the result before releasing it), Web (adapter logger), Electron (`console.warn`), and
Python (`logging.warning` when the optional protobuf dependency is installed). Internal bridge
refresh methods vary: Swift, Kotlin, and Electron return the decoded native result, while
Flutter, React Native, Web, and Python return only a success status or no value. Refresh errors
remain binding-specific: adapters may log or contain operational failures, result-level `error`
is not surfaced by the Swift/Kotlin public verbs, and Kotlin native proto failures can propagate
as `SDKException`.

With `prune_orphans`, commons clears download state for models whose recorded path no longer
exists, or still exists but holds no finished artifact or fails the completeness check (never
deleting files), and returns a warning when the platform adapter lacks `file_exists`; Web forces
it off because native probes see only MEMFS, not OPFS. Refreshes with `prune_orphans` defer
pruning while model artifacts or registry state change concurrently and return a warning when any
prune is deferred. Python's local catalog remains process-local; refresh reconciles the shared
native registry and does not rebuild that catalog.

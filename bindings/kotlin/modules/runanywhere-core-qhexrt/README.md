# runanywhere-qhexrt-android

**Optional Qualcomm Hexagon NPU backend for the RunAnywhere Kotlin SDK** — on-device LLM, VLM, STT, TTS, embeddings, and diffusion routed to Snapdragon Hexagon V75/V79/V81 NPUs. Android `arm64-v8a` only.

The AAR is binary-only: it bundles the QHexRT engine, JNI bridge, redistributable Qualcomm QAIRT/QNN host libraries, and Hexagon DSP skels. Model conversion / CoreML / forge tooling is not included. Register the dedicated model URL supplied by the model publisher through the core SDK.

---

## Installation

Requires the core SDK. Add both to your app module's `build.gradle.kts`:

```kotlin
dependencies {
    implementation("io.github.sanchitmonga22:runanywhere-sdk:0.20.27")
    implementation("io.github.sanchitmonga22:runanywhere-qhexrt-android:0.20.19")
}
```

The examples below target this source tree (SDK `0.20.37`). For changes not yet
released, use local SDK packages and Commons native libraries built from the same
checkout. The private QHexRT native payload is not in this repository: supply it
separately from a compatible authorized build. A matching version number alone
does not include unreleased changes. `QHexRT.register()` logs a failure rather
than throwing. This source tree also has a public `QHexRT.isRegistered` to check
the result; it is private in the published `runanywhere-qhexrt-android:0.20.19`,
so the example below does not use it.

For local Kotlin builds, stage the private engine payload under
`engines/qhexrt/prebuilt/`, preserving its `versions/` layout and `current`
selection. With the matching QAIRT/QNN runtime available and `ANDROID_NDK_HOME`
configured, run from the repository root:

```bash
./scripts/build/build-core-android.sh arm64-v8a
```

If no private QHexRT prebuilt is selected, the script can complete successfully
with QHexRT disabled. A successful build alone does not confirm that the private
engine is included.

The script validates the selected prebuilt and passes its resolved directory to
CMake as `QHEXRT_ROOT`. It stages the backend libraries into
`bindings/kotlin/modules/runanywhere-core-qhexrt/src/main/jniLibs/arm64-v8a/`
and DSP skels into the module's
`src/main/assets/runanywhere/qhexrt/skels/arm64-v8a/`. To package those staged
files as a local Maven bundle, run from the repository root:

```bash
./bindings/kotlin/scripts/package-qhexrt.sh
```

---

## Usage

Probe capability, register once at startup, then use standard RunAnywhere APIs — the SDK routes supported models to the NPU:

```kotlin
import com.runanywhere.sdk.npu.qhexrt.QHexRT
import com.runanywhere.sdk.public.RunAnywhere
import com.runanywhere.sdk.public.api.ModelRegistration
import com.runanywhere.sdk.public.api.models
import ai.runanywhere.proto.v1.InferenceFramework
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.launch

lifecycleScope.launch {
    RunAnywhere.initialize(context = this@MainActivity)

    val npu = QHexRT.probeNpu() // safe on any device
    if (npu.supported) {
        QHexRT.register() // also installs DSP skels from AAR assets
        // register() does not throw when it fails: see the note below.
        RunAnywhere.models.register(
            ModelRegistration.url(
                id = "my-qhexrt-model",
                name = "My QHexRT Model",
                url = "https://huggingface.co/organization/dedicated-qhexrt-model/model.json",
                framework = InferenceFramework.INFERENCE_FRAMEWORK_QHEXRT,
            ),
        )
        // Download, load, and infer via core APIs.
    }
}
```

`QHexRT.register()` can fail on a supported device without throwing. The
published `0.20.19` artifact does not expose `isRegistered`, so app code can't
check the result at runtime: check the `QHexRT` logger output on each target
device during bring-up. Keyless `RunAnywhere.initialize(context)`, as above, runs
in the development environment, which prints that output. With an API key or base
URL, the default is the production environment, which logs only warnings and above
and turns console logging off, so none of these lines reach the console. In that
case, turn both on after `RunAnywhere.initialize` and before `QHexRT.register()`:

```kotlin
import ai.runanywhere.proto.v1.LogLevel
import com.runanywhere.sdk.public.extensions.setLocalLoggingEnabled
import com.runanywhere.sdk.public.extensions.setLogLevel

RunAnywhere.setLocalLoggingEnabled(true)
RunAnywhere.setLogLevel(LogLevel.LOG_LEVEL_INFO)
```

On the first call, only
`QHexRT backend registered successfully …` means the backend is registered.
Anything else (`QHexRT not registered: …`,
`QHexRT native library unavailable; skipping backend registration` or
`QHexRT registration failed with code: <code>`) means it is not, and the model
must not be registered or run on that device. In this source tree, guard on the
result instead:

```kotlin
QHexRT.register()
if (QHexRT.isRegistered) {
    // RunAnywhere.models.register(...) as above
}
```

See the [Kotlin SDK README](../../README.md) for full setup.

The URL above is a logical bundle reference: Commons selects the device's architecture folder and registers the manifest with its companion files. A direct `/resolve/main/model.json` URL registers only that file. Explicitly pinned bundle references must match the device architecture.

---

## Explicit bundle registration

When registering a bundle URL through the core model-registration API with the QHexRT backend registered, Commons selects the device's architecture folder for logical references such as `https://huggingface.co/organization/model-repository/model.json` and includes the manifest's companion files.

A known architecture pin in the first repository folder, such as `/v79` or `/v79/model.json`, is checked before network resolution or registry changes. A mismatched pin returns `RAC_ERROR_INVALID_ARGUMENT` with a message naming the bundle and device architectures; a matching pin is kept unchanged. Probe failures and unsupported devices return the same errors as logical references.

Direct `/resolve/` or `/blob/` URLs register a single file and do not receive this bundle-folder check.

Catalog eligibility and any required HF-auth preflight remain application-owned.

---

## Modalities

| Primitive | Examples |
|-----------|----------|
| LLM text generation | LFM2.5, Cosmos3-Edge text |
| VLM | Cosmos3-Edge VLM |
| STT / ASR | Whisper, Parakeet, Canary, Moonshine |
| TTS | Magpie, Kokoro, Kitten, Melo |
| Embeddings | Nemotron Embed, EmbeddingGemma |
| Diffusion | Cosmos3-Edge / LaMa inpaint |

QHexRT does not seed or select models. Register the exact model URL intended for the target device. Use `QHexRT.probeNpu()` as an optional preflight when your UI needs to report device support before registration.

---

## Requirements

- Android `arm64-v8a` only (no `armeabi-v7a` / `x86_64` package)
- Qualcomm Snapdragon device with Hexagon **V75**, **V79**, or **V81** NPU
- Matching model manifests for the device Hexagon arch (a V81-only bundle will not run on V75)
- Core artifact `runanywhere-sdk` 0.20.19 to 0.20.31 for QHexRT 0.20.19. That
  release uses plugin ABI 9, and cores from 0.20.32 on reject it at registration.

---

## What's inside the AAR

- `librac_backend_qhexrt.so` + `librac_backend_qhexrt_jni.so`
- Redistributable QAIRT host libs (`libQnnHtp*.so`, `libQnnSystem.so`, …)
- DSP skels for V75/V79/V81 (extracted at runtime by `QHexRTSkelInstaller`)
- `META-INF/THIRD-PARTY-NOTICES-QAIRT.txt` (Qualcomm redistributable notice)
- `META-INF/LICENSE.runanywhere-qhexrt.txt`

---

## Support

- [Kotlin SDK documentation](../../README.md)
- [Discord](https://discord.gg/N359FBbDVd)
- [founders@runanywhere.ai](mailto:founders@runanywhere.ai)

---

## License

Proprietary RunAnywhere License for the engine binaries — see [LICENSE](../../../../LICENSE).
Qualcomm QAIRT runtime libraries remain under Qualcomm's SDK redistribution terms — see `META-INF/THIRD-PARTY-NOTICES-QAIRT.txt` inside the AAR.

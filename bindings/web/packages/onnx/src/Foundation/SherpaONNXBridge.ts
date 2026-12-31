/**
 * SherpaONNXBridge - V2 canonical ONNX backend bridge.
 *
 * STT/TTS/VAD inference flows entirely through the RACommons proto-byte
 * C ABI (`_rac_stt_component_*_proto`, `_rac_tts_component_*_proto`,
 * `_rac_vad_component_*_proto`) exported by this bridge's dedicated
 * `racommons-onnx-sherpa.wasm` artifact.
 *
 * Responsibilities:
 *  1. Always load this package's own `racommons-onnx-sherpa.{js,wasm}`
 *     artifact as an independent Emscripten module. The bridge does not
 *     piggy-back on any other package's WASM module — the ONNX and
 *     Sherpa backend registration entry points
 *     (`_rac_backend_onnx_register` / `_rac_backend_sherpa_register`) are
 *     only exported by this artifact, so each ONNX bridge instance owns
 *     its own dedicated module.
 *  2. Install the shared browser `PlatformAdapter`, call `rac_init()`, and
 *     claim the speech/embedding/RAG capabilities on the per-capability
 *     registry so the core proto-byte adapters can resolve this module.
 *  3. Call `_rac_backend_onnx_register()` and
 *     `_rac_backend_sherpa_register()` to register the ONNX runtime and
 *     Sherpa speech vtables with the C++ plugin registry. After this, all
 *     proto-byte STT/TTS/VAD calls in core route through the registered
 *     backend.
 *
 * Backend availability requirement:
 *   The `racommons-onnx-sherpa.wasm` artifact MUST be built with ONNX
 *   Runtime WASM and Sherpa-ONNX WASM static archives linked, so
 *   `_rac_backend_onnx_register` and `_rac_backend_sherpa_register` are
 *   exported. Without both, `register()` reports a typed
 *   `BackendNotAvailable` error and STT/TTS/VAD calls stay unavailable.
 */

import {
  RAC_ERROR_MODULE_ALREADY_REGISTERED,
  RAC_ERROR_MODULE_NOT_FOUND,
  RAC_ERROR_PLUGIN_BUSY,
  PlatformAdapter,
  SDKException,
  SDKLogger,
  completeNativePhase1ForModule,
  missingSpeechBackendExports,
  registerRAGProvider,
  registerVoiceAgentProvider,
  registerWasmModule,
  speechBackendRequirementMessage,
  unregisterWasmModule,
  redactResourceURL,
} from '@runanywhere/web/backend';
import type {
  EmscriptenRunanywhereModule,
  PlatformAdapterModule,
  WasmCapability,
} from '@runanywhere/web/backend';

const logger = new SDKLogger('SherpaONNXBridge');

function logTimedStep(step: string, startedAt: number): void {
  logger.info(`${step} completed in ${Date.now() - startedAt}ms`);
}

/**
 * Subset of the Emscripten module surface touched directly by the ONNX bridge.
 * The shared `PlatformAdapter` consumes the rest through
 * `PlatformAdapterModule`.
 */
interface CommonsModule extends EmscriptenRunanywhereModule {
  ccall?: (
    fname: string,
    returnType: string | null,
    argTypes: string[],
    args: unknown[],
    opts?: { async?: boolean },
  ) => unknown;
  _rac_wasm_ping?(): number;
  _rac_wasm_sizeof_config?(): number;
  /** Offsets within `rac_config_t`. Optional — see _initCommons. */
  _rac_wasm_offsetof_config_platform_adapter?(): number;
  _rac_wasm_offsetof_config_log_level?(): number;
  _rac_init?(configPtr: number): number;
  _rac_shutdown?(): void;
  _rac_model_paths_set_base_dir?(basePtr: number): number;
  _rac_backend_onnx_register?(): number;
  _rac_backend_onnx_unregister?(): number;
  _rac_backend_sherpa_register?(): number;
  _rac_backend_sherpa_unregister?(): number;
}

/**
 * Module factory exposed by the `racommons-onnx-sherpa.js` glue file.
 * Emscripten builds it with `MODULARIZE=1` so the default export is a
 * factory that returns a Promise of the module.
 */
type CommonsModuleFactory = (overrides?: Record<string, unknown>) => Promise<CommonsModule>;

export interface SherpaONNXBridgeLoadOptions {
  /**
   * Override URL to the `racommons-onnx-sherpa.js` glue file. When omitted,
   * the bridge resolves it via `import.meta.url` so bundlers (Vite/webpack)
   * can rewrite the asset path correctly.
   */
  wasmUrl?: string;
}

/**
 * Singleton orchestrator for the ONNX backend. The TS surface is a thin
 * shell — all real STT/TTS/VAD work happens in C++ via the proto-byte
 * adapters in `@runanywhere/web` core.
 */
export class SherpaONNXBridge {
  private static _instance: SherpaONNXBridge | null = null;

  private _module: CommonsModule | null = null;
  private _onnxBackendRegistered = false;
  private _sherpaBackendRegistered = false;
  private _loaded = false;
  private _loading: Promise<void> | null = null;
  /**
   * Bumped by every teardown that finishes. A pending `_doLoad` compares it
   * after each awaited phase and abandons its own module once it is stale.
   */
  private _loadGeneration = 0;
  /**
   * Shared browser adapter retained for the entire lifetime of this WASM
   * module. RACommons stores its struct pointer during `rac_init`, so the
   * callback table and allocation must remain alive until after
   * `_rac_shutdown` completes.
   */
  private _platformAdapter: PlatformAdapter | null = null;
  /**
   * `true` when this bridge has loaded the dedicated
   * `racommons-onnx-sherpa` WASM and called `_rac_init` on it (i.e.
   * `_doLoad` ran to completion). When ownership is held, `unregister()`
   * mirrors LlamaCppBridge teardown and calls `_rac_shutdown` plus
   * cleans up the shared platform adapter before dropping the module from the
   * capability registry.
   */
  private _bridgeOwnedInit = false;

  /** Override URL to `racommons-onnx-sherpa.js`. Set before `register()`. */
  wasmUrl: string | null = null;

  static get shared(): SherpaONNXBridge {
    if (!SherpaONNXBridge._instance) {
      SherpaONNXBridge._instance = new SherpaONNXBridge();
    }
    return SherpaONNXBridge._instance;
  }

  get isLoaded(): boolean {
    return this._loaded;
  }

  /**
   * `true` while at least one of the native vtables this bridge installed is
   * still registered. A teardown refused with `RAC_ERROR_PLUGIN_BUSY` can
   * release one backend while the leased one stays registered, so this is an
   * OR, not an AND: the bridge must not report itself fully gone.
   */
  get isBackendRegistered(): boolean {
    return this._onnxBackendRegistered || this._sherpaBackendRegistered;
  }

  /**
   * Acquire/load the commons module and register the ONNX backend vtable.
   * On a module kept alive by a refused teardown, only re-register its vtables.
   */
  async ensureLoaded(options?: SherpaONNXBridgeLoadOptions): Promise<void> {
    if (this._loaded && this._onnxBackendRegistered && this._sherpaBackendRegistered) return;
    if (this._loading) {
      await this._loading;
      return;
    }
    const loading = this._loaded && this._module
      ? this._registerBackends(this._module)
      : this._doLoad(options);
    this._loading = loading;
    try {
      await loading;
    } finally {
      // An unregister() may have let a newer load start meanwhile; leave that one alone.
      if (this._loading === loading) this._loading = null;
    }
  }

  /**
   * Unregister the ONNX/Sherpa backend vtables. Idempotent.
   *
   * Mirrors LlamaCppBridge teardown: drops the module from the
   * capability registry (releasing only the slots it owned —
   * STT/TTS/VAD/voice-agent), leaving siblings (commons, llamacpp) intact.
   * If this bridge held the module install, calls `_rac_shutdown` to
   * unwind C++ state too.
   *
   * @returns `true` when every backend this bridge owned is now unregistered.
   *          `false` when the native registry kept one registered because a
   *          loaded model still leases the plugin (`RAC_ERROR_PLUGIN_BUSY`).
   *          That case is retryable: nothing is torn down, so calling
   *          `unregister()` again after the model is unloaded completes it.
   */
  unregister(): boolean {
    return this._teardown();
  }

  /**
   * Release backend registrations, native state, and JS callbacks in order.
   *
   * Every local resource is cleared only after the native unregister reports
   * success (or the backend was never registered natively). A
   * `RAC_ERROR_PLUGIN_BUSY` leaves the module, platform adapter, capability
   * slots and local flags intact so a later retry can finish the teardown.
   * A teardown that finishes also invalidates any pending `_doLoad`, which
   * then releases only its own module.
   */
  private _teardown(): boolean {
    const module = this._module;

    const sherpaReleased =
      !module || !this._sherpaBackendRegistered
        ? true
        : this._unregisterBackend(module, 'sherpa');
    const onnxReleased =
      !module || !this._onnxBackendRegistered
        ? true
        : this._unregisterBackend(module, 'onnx');

    if (!sherpaReleased || !onnxReleased) {
      logger.warning(
        'ONNX/Sherpa backend is still registered; unload the leased model and retry unregister()',
      );
      return false;
    }

    ++this._loadGeneration;
    this._releaseNative(module, this._platformAdapter, this._bridgeOwnedInit);

    this._module = null;
    this._platformAdapter = null;
    this._onnxBackendRegistered = false;
    this._sherpaBackendRegistered = false;
    this._bridgeOwnedInit = false;
    this._loaded = false;
    this._loading = null;
    return true;
  }

  /**
   * Release a module whose load failed or was superseded by a finished teardown.
   * No model can lease its plugins before loading completes; backend unregister
   * results are only logged.
   */
  private _disposeModule(
    module: CommonsModule,
    platformAdapter: PlatformAdapter | null,
    bridgeOwnedInit: boolean,
    onnxBackendRegistered: boolean,
    sherpaBackendRegistered: boolean,
    published: boolean,
  ): void {
    if (sherpaBackendRegistered) this._callBackendUnregister(module, 'sherpa');
    if (onnxBackendRegistered) this._callBackendUnregister(module, 'onnx');
    // An unpublished module owns no registry slot, so skip the unregister that
    // would otherwise re-elect lifecycle/registry defaults away from a live one.
    this._releaseNative(module, platformAdapter, bridgeOwnedInit, published);
  }

  /** Shut down native state, then the adapter, then drop the capability slots. */
  private _releaseNative(
    module: CommonsModule | null,
    platformAdapter: PlatformAdapter | null,
    bridgeOwnedInit: boolean,
    unregisterFromRegistry = true,
  ): void {
    if (module && bridgeOwnedInit) {
      try {
        module._rac_shutdown?.();
      } catch (err) {
        logger.warning(
          `rac_shutdown threw: ${err instanceof Error ? err.message : String(err)}`,
        );
      }
    }

    // Keep the adapter alive through backend unregister + rac_shutdown because
    // both paths may log or perform platform I/O through its callbacks.
    if (platformAdapter) {
      try {
        platformAdapter.cleanup();
      } catch (err) {
        logger.warning(
          `PlatformAdapter cleanup threw: ${err instanceof Error ? err.message : String(err)}`,
        );
      }
    }

    if (module && unregisterFromRegistry) {
      try {
        unregisterWasmModule(module);
      } catch (err) {
        logger.warning(
          `unregisterWasmModule threw: ${err instanceof Error ? err.message : String(err)}`,
        );
      }
    }
  }

  /**
   * Unregister one native backend and update its local flag only on a
   * definitive result. `MODULE_NOT_FOUND` means the backend was already gone,
   * so local state is clearable; `PLUGIN_BUSY` means it is still registered
   * and owned by a leased model, so the flag must stay `true`.
   */
  private _unregisterBackend(
    module: CommonsModule,
    backend: 'onnx' | 'sherpa',
  ): boolean {
    if (!this._callBackendUnregister(module, backend)) return false;
    if (backend === 'onnx') {
      this._onnxBackendRegistered = false;
    } else {
      this._sherpaBackendRegistered = false;
    }
    return true;
  }

  /**
   * Call one native backend unregister. Returns `true` on success or
   * `MODULE_NOT_FOUND`; logs and returns `false` for anything else.
   */
  private _callBackendUnregister(
    module: CommonsModule,
    backend: 'onnx' | 'sherpa',
  ): boolean {
    const fn =
      backend === 'onnx'
        ? module._rac_backend_onnx_unregister
        : module._rac_backend_sherpa_unregister;
    if (typeof fn !== 'function') {
      logger.warning(
        `racommons-onnx-sherpa WASM module is missing _rac_backend_${backend}_unregister`,
      );
      return false;
    }

    let rc: number;
    try {
      rc = fn();
    } catch (err) {
      logger.warning(
        `rac_backend_${backend}_unregister threw: ${err instanceof Error ? err.message : String(err)}`,
      );
      return false;
    }

    if (rc === 0 || rc === RAC_ERROR_MODULE_NOT_FOUND) return true;
    if (rc === RAC_ERROR_PLUGIN_BUSY) {
      logger.warning(
        `rac_backend_${backend}_unregister reported PLUGIN_BUSY: a loaded model still leases the plugin; unload it and retry`,
      );
    } else {
      logger.warning(`rac_backend_${backend}_unregister returned ${rc}`);
    }
    return false;
  }

  // -------------------------------------------------------------------------
  // Internals
  // -------------------------------------------------------------------------

  private async _doLoad(options?: SherpaONNXBridgeLoadOptions): Promise<void> {
    const generation = this._loadGeneration;
    logger.info('Loading ONNX/Sherpa backend (dedicated racommons-onnx-sherpa WASM)...');

    // Phase 1: Always load the dedicated ONNX+Sherpa WASM. Each per-package
    // WASM is a self-contained Emscripten module — the llamacpp WASM
    // (potentially already installed by a sibling LlamaCPP.register()) does
    // not export `_rac_backend_onnx_register` or `_rac_backend_sherpa_register`,
    // so we cannot reuse a sibling module. Each bridge owns its own module.
    // Pending loads own their resources locally; teardown can invalidate them
    // without freeing an adapter that an awaited native call still uses.
    const module = await this._loadCommonsModule(options);
    let platformAdapter: PlatformAdapter | null = null;
    let bridgeOwnedInit = false;
    let published = false;
    let onnxBackendRegistered = false;
    let sherpaBackendRegistered = false;
    try {
      if (generation !== this._loadGeneration) return;

      // Use the same fully-populated browser adapter as LlamaCppBridge. The
      // adapter must be retained until teardown because RACommons stores its
      // struct pointer rather than copying the callbacks.
      platformAdapter = new PlatformAdapter(
        module as unknown as PlatformAdapterModule,
      );
      platformAdapter.register();

      // Initialize the commons code linked into this artifact, then register
      // for the speech capabilities ONLY (STT/TTS/VAD/voice-agent). The
      // commons module — installed by `CommonsModule.shared.ensureLoaded()`
      // during `RunAnywhere.initialize()` — owns the 'commons' capability;
      // the per-capability registry keeps siblings (LLM via llamacpp) safe
      // from being overwritten.
      await this._initCommons(module, platformAdapter.getAdapterPtr());
      bridgeOwnedInit = true;
      if (generation !== this._loadGeneration) return;
      await completeNativePhase1ForModule(module);
      if (generation !== this._loadGeneration) return;

      // Phase 2: Register the ONNX + Sherpa backend vtables. Generic speech
      // component/proto exports are not enough for real STT/TTS/VAD inference.
      const missing = missingSpeechBackendExports(module);
      if (missing.length > 0) {
        throw SDKException.backendNotAvailable(
          'ONNX.register',
          speechBackendRequirementMessage(missing),
        );
      }

      await this._registerBackend(module, 'rac_backend_onnx_register');
      onnxBackendRegistered = true;
      if (generation !== this._loadGeneration) return;

      await this._registerBackend(module, 'rac_backend_sherpa_register');
      sherpaBackendRegistered = true;
      if (generation !== this._loadGeneration) return;

      // Claim speech + embedding + semantic segmentation + RAG. The dedicated racommons-onnx-sherpa
      // artifact exports `_rac_embeddings_embed_batch_lifecycle_proto` (in the BASE
      // export list — see `RAC_EXPORTED_FUNCTIONS_BASE` in
      // bindings/web/wasm/CMakeLists.txt) and the 6 `_rac_rag_*_proto`
      // symbols (gated by `RAC_BACKEND_RAG=ON`, which is the default — see
      // the `_onnx_exports` block around CMakeLists.txt line 1300). Claiming
      // both capabilities here makes `RAGProtoAdapter.tryDefault()` and the
      // embeddings adapter route to the only Web engine with embedding ops.
      // LlamaCPP intentionally does not claim either slot, so an acceleration
      // reload cannot redirect lifecycle embeddings into the wrong WASM heap.
      const capabilities: WasmCapability[] = [
        'stt',
        'tts',
        'vad',
        'voice-agent',
        'embedding',
        'segmentation',
        'diarization',
        'rag',
      ];
      // Publish only after every awaited phase belongs to the current generation.
      // Registration may throw after claiming slots, so cleanup must already be enabled.
      published = true;
      registerWasmModule(capabilities, module, ['onnx', 'sherpa'], {
        backend: 'onnx-sherpa',
        acceleration: 'cpu',
      });
      // Cross-WASM composition is installed only through this explicit
      // backend hook once both sibling capability sets are available.
      registerRAGProvider();
      registerVoiceAgentProvider();

      this._module = module;
      this._platformAdapter = platformAdapter;
      this._bridgeOwnedInit = bridgeOwnedInit;
      this._onnxBackendRegistered = onnxBackendRegistered;
      this._sherpaBackendRegistered = sherpaBackendRegistered;
      this._loaded = true;
      logger.info('ONNX + Sherpa backends registered (STT/TTS/VAD vtables installed)');
    } finally {
      // Covers a failed phase and a load abandoned by teardown: release only
      // this load's resources, never a successor's.
      if (this._module !== module) {
        this._disposeModule(
          module, platformAdapter, bridgeOwnedInit,
          onnxBackendRegistered, sherpaBackendRegistered, published,
        );
      }
    }
  }

  /**
   * Re-register both backend vtables on a module kept alive by a refused
   * teardown. Safe to repeat: a vtable that is still installed reports
   * `MODULE_ALREADY_REGISTERED`, which is success.
   */
  private async _registerBackends(module: CommonsModule): Promise<void> {
    await this._registerBackend(module, 'rac_backend_onnx_register');
    this._throwIfReleased(module);
    this._onnxBackendRegistered = true;
    await this._registerBackend(module, 'rac_backend_sherpa_register');
    this._throwIfReleased(module);
    this._sherpaBackendRegistered = true;
    logger.info('ONNX + Sherpa backends registered (STT/TTS/VAD vtables installed)');
  }

  /** Throws when `unregister()` released `module`, so a finished teardown is never undone. */
  private _throwIfReleased(module: CommonsModule): void {
    if (this._module !== module) {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'the ONNX backend was unregistered while it was registering.',
      );
    }
  }

  /** Register one native backend vtable; throws on a non-success result. */
  private async _registerBackend(
    module: CommonsModule,
    name: 'rac_backend_onnx_register' | 'rac_backend_sherpa_register',
  ): Promise<void> {
    const startedAt = Date.now();
    const rc = await this._callMaybeAsync(module, name);
    logTimedStep(name, startedAt);
    if (!this._isRegistrationSuccess(rc)) {
      throw SDKException.backendNotAvailable('ONNX.register', `${name} returned ${rc}.`);
    }
  }

  /**
   * Build the ordered list of candidate URLs from which to import the
   * `racommons-onnx-sherpa.js` Emscripten glue. The dedicated ONNX/Sherpa
   * artifact lives in this package's own `wasm/` folder, so we do not
   * need to probe sibling-package paths.
   */
  private _collectCommonsModuleCandidates(
    options?: SherpaONNXBridgeLoadOptions,
  ): string[] {
    const candidates: string[] = [];
    const explicit = options?.wasmUrl ?? this.wasmUrl;
    if (explicit) candidates.push(explicit);

    if (candidates.length === 0) {
      // Package-relative path — works in both monorepo dev (TS source
      // import.meta.url) and published-package layout (compiled dist/).
      try {
        candidates.push(
          new URL('../../wasm/racommons-onnx-sherpa.js', import.meta.url).href,
        );
      } catch {
        // import.meta.url not a base URL (rare) — skip.
      }
    }

    return candidates;
  }

  private async _loadCommonsModule(
    options?: SherpaONNXBridgeLoadOptions,
  ): Promise<CommonsModule> {
    const candidates = this._collectCommonsModuleCandidates(options);

    let moduleUrl: string | undefined;
    let factory: CommonsModuleFactory | undefined;
    let lastError: string = 'no candidate URLs were resolvable';
    for (const candidate of candidates) {
      try {
        const imported = (await import(/* @vite-ignore */ candidate)) as {
          default: CommonsModuleFactory;
        };
        factory = imported.default;
        moduleUrl = candidate;
        break;
      } catch (err) {
        const safeCandidate = redactResourceURL(candidate);
        const rawError = err instanceof Error ? err.message : String(err);
        lastError = rawError.replaceAll(candidate, safeCandidate);
        logger.debug(
          `RACommons ONNX glue not resolvable at ${safeCandidate}: ${lastError}`,
        );
      }
    }

    if (!factory || !moduleUrl) {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'Failed to import racommons-onnx-sherpa glue. ' +
        'Ensure `@runanywhere/web-onnx` is installed with its `wasm/` directory ' +
        'staged (run `npm run build:wasm -- --onnx` from bindings/web), ' +
        'or pass `{ wasmUrl }` to `ONNX.register()`. Last error: ' + lastError,
      );
    }

    this.wasmUrl = moduleUrl;
    logger.info(
      `Loading RACommons ONNX/Sherpa WASM glue from ${redactResourceURL(moduleUrl)}`,
    );

    const baseUrl = moduleUrl.substring(0, moduleUrl.lastIndexOf('/') + 1);

    let module: CommonsModule;
    try {
      const factoryStartedAt = Date.now();
      module = await factory({
        // Commons writes every diagnostic to stderr, so `printErr` carries
        // INFO chatter as well as real faults; routing the whole stream to
        // `logger.error` typed "Diffusion model registry initialized" as a
        // page error and buried the genuine ones. `native()` reads the level
        // out of the line's own `[RAC][LEVEL]` prefix and falls back to the
        // stream for anything ONNX Runtime wrote itself.
        print: (text: string) => logger.native(text, 'out'),
        printErr: (text: string) => logger.native(text, 'err'),
        locateFile: (path: string) => baseUrl + path,
      });
      logTimedStep('racommons-onnx-sherpa factory()', factoryStartedAt);
    } catch (err) {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        `Failed to instantiate racommons-onnx-sherpa WASM: ${
          err instanceof Error ? err.message : String(err)
        }`,
      );
    }

    if (typeof module._rac_wasm_ping === 'function') {
      const ping = module._rac_wasm_ping();
      if (ping !== 42) {
        throw SDKException.backendNotAvailable(
          'ONNX.register',
          `racommons-onnx-sherpa WASM ping check failed (expected 42, got ${ping})`,
        );
      }
    }

    return module;
  }

  /** Call `rac_init()` with the shared browser platform adapter. */
  private async _initCommons(module: CommonsModule, adapterPtr: number): Promise<void> {
    if (typeof module._rac_init !== 'function' || typeof module._malloc !== 'function') {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'racommons-onnx-sherpa WASM module is missing _rac_init or _malloc.',
      );
    }

    const sizeofConfig = module._rac_wasm_sizeof_config?.() ?? 0;
    if (sizeofConfig === 0) {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'racommons-onnx-sherpa WASM module is missing _rac_wasm_sizeof_config.',
      );
    }
    if (adapterPtr === 0) {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'Shared browser PlatformAdapter returned a null adapter pointer.',
      );
    }

    if (typeof module._rac_wasm_offsetof_config_platform_adapter !== 'function') {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'racommons-onnx-sherpa WASM module is missing _rac_wasm_offsetof_config_platform_adapter export; rebuild racommons-onnx-sherpa.wasm.',
      );
    }
    const adapterOffset = module._rac_wasm_offsetof_config_platform_adapter();
    const configPtr = module._malloc(sizeofConfig);
    if (configPtr === 0) {
      throw SDKException.backendNotAvailable(
        'ONNX.register',
        'Failed to allocate rac_config_t for racommons-onnx-sherpa.',
      );
    }
    try {
      for (let i = 0; i < sizeofConfig; i++) {
        module.setValue(configPtr + i, 0, 'i8');
      }
      module.setValue(configPtr + adapterOffset, adapterPtr, '*');

      // Match LlamaCppBridge's INFO default when the current WASM exports the
      // runtime config offset. Older compatible artifacts can omit it.
      if (typeof module._rac_wasm_offsetof_config_log_level === 'function') {
        const logLevelOffset = module._rac_wasm_offsetof_config_log_level();
        module.setValue(configPtr + logLevelOffset, 2, 'i32');
      }

      const racInitStartedAt = Date.now();
      const rc = await this._callMaybeAsync(module, 'rac_init', ['number'], [configPtr]);
      logTimedStep('rac_init', racInitStartedAt);
      if (!this._isRegistrationSuccess(rc)) {
        throw SDKException.backendNotAvailable(
          'ONNX.register',
          `rac_init returned ${rc}.`,
        );
      }
      // Match LlamaCppBridge / CommonsModule: C++ registry reconcile and the
      // download orchestrator require a non-empty model-paths base dir.
      this._setModelPathsBaseDir(module, '/opfs');
    } finally {
      module._free(configPtr);
    }
    logger.info('RACommons initialized (rac_init returned 0)');
  }

  private _setModelPathsBaseDir(module: CommonsModule, base: string): void {
    const setFn = module._rac_model_paths_set_base_dir;
    if (typeof setFn !== 'function' || typeof module._malloc !== 'function') {
      logger.warning(
        'WASM module missing _rac_model_paths_set_base_dir; C++ model-path reconcile may skip downloads.',
      );
      return;
    }
    const len = module.lengthBytesUTF8(base) + 1;
    const ptr = module._malloc(len);
    if (!ptr) return;
    try {
      module.stringToUTF8(base, ptr, len);
      const rc = setFn(ptr);
      if (rc !== 0) {
        logger.warning(`rac_model_paths_set_base_dir('${base}') returned ${rc}`);
      } else {
        logger.info(`Model paths base dir set to synthetic prefix '${base}'`);
      }
    } finally {
      module._free?.(ptr);
    }
  }

  private _isRegistrationSuccess(rc: number): boolean {
    return rc === 0 || rc === RAC_ERROR_MODULE_ALREADY_REGISTERED;
  }

  /**
   * Invoke an exported C function via `ccall`, awaiting a Promise when the
   * module was built with ASYNCIFY/JSPI.
   */
  private async _callMaybeAsync(
    module: CommonsModule,
    name: string,
    argTypes: string[] = [],
    args: unknown[] = [],
  ): Promise<number> {
    const ccall = module.ccall;
    if (typeof ccall !== 'function') {
      const fn = (module as unknown as Record<string, unknown>)[`_${name}`] as
        | ((...rest: number[]) => number)
        | undefined;
      if (typeof fn !== 'function') {
        throw SDKException.backendNotAvailable(
          'ONNX.register',
          `racommons-onnx-sherpa WASM module is missing _${name}.`,
        );
      }
      return fn(...(args as number[])) ?? 0;
    }
    const result = ccall(name, 'number', argTypes, args, { async: true });
    if (result instanceof Promise) {
      return (await result) as number;
    }
    return (result as number) ?? 0;
  }
}

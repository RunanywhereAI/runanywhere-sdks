import { afterEach, describe, expect, it, vi } from 'vitest';
import { SolutionConfig } from '@runanywhere/proto-ts/solutions';

import { ModelRegistryAdapter } from '../../../src/Adapters/ModelRegistryAdapter';
import { ModalityProtoAdapter } from '../../../src/Adapters/ModalityProtoAdapter';
import { ModelLifecycleAdapter } from '../../../src/Adapters/ModelLifecycleAdapter';
import { SolutionAdapter } from '../../../src/Adapters/SolutionAdapter';
import {
  clearRunanywhereModule,
  getAllRegisteredModules,
  getCapabilityOwnerModules,
  getModuleForCapability,
  getWasmModuleRecordForCapability,
  registerWasmModule,
  type EmscriptenRunanywhereModule,
  unregisterWasmModule,
} from '../../../src/runtime/EmscriptenModule';

interface SolutionCallCounters {
  creates: number;
  starts: number;
  destroys: number;
}

function fakeModule(counters?: SolutionCallCounters): EmscriptenRunanywhereModule {
  const heap = new ArrayBuffer(1024);
  const heapU8 = new Uint8Array(heap);
  const heapU32 = new Uint32Array(heap);
  let nextPtr = 8;
  return {
    HEAPU8: heapU8,
    HEAP32: new Int32Array(heap),
    HEAPU32: heapU32,
    getValue: () => 0,
    setValue: () => undefined,
    addFunction: () => 1,
    removeFunction: () => undefined,
    _malloc(size: number): number {
      const ptr = nextPtr;
      nextPtr += Math.ceil(Math.max(size, 4) / 4) * 4;
      return ptr;
    },
    _free: () => undefined,
    UTF8ToString: (ptr: number) => {
      let end = ptr;
      while (heapU8[end] !== 0) end += 1;
      return new TextDecoder().decode(heapU8.subarray(ptr, end));
    },
    stringToUTF8(str: string, ptr: number, maxBytesToWrite: number): number {
      const bytes = new TextEncoder().encode(str);
      heapU8.set(bytes.subarray(0, maxBytesToWrite - 1), ptr);
      heapU8[ptr + Math.min(bytes.length, maxBytesToWrite - 1)] = 0;
      return bytes.length;
    },
    lengthBytesUTF8: (str: string) => new TextEncoder().encode(str).length,
    _rac_voice_agent_set_proto_callback: () => 0,
    _rac_llm_set_stream_proto_callback: () => 0,
    _rac_llm_unset_stream_proto_callback: () => 0,
    _rac_proto_buffer_init: () => undefined,
    _rac_proto_buffer_free: () => undefined,
    _rac_wasm_sizeof_proto_buffer: () => 16,
    _rac_wasm_offsetof_proto_buffer_data: () => 0,
    _rac_wasm_offsetof_proto_buffer_size: () => 4,
    _rac_wasm_offsetof_proto_buffer_status: () => 8,
    _rac_wasm_offsetof_proto_buffer_error_message: () => 12,
    _rac_get_model_registry: () => 1,
    _rac_model_registry_refresh_proto: () => 0,
    _rac_model_registry_register_proto: () => 0,
    _rac_model_registry_update_proto: () => 0,
    _rac_model_registry_update_download_status: () => 0,
    _rac_model_registry_get_proto: () => 0,
    _rac_model_registry_list_proto: () => 0,
    _rac_model_registry_query_proto: () => 0,
    _rac_model_registry_list_downloaded_proto: () => 0,
    _rac_model_registry_remove_proto: () => 0,
    _rac_model_registry_import_proto: () => 0,
    _rac_model_registry_proto_free: () => undefined,
    _rac_solution_create_from_proto: (_bytesPtr, _bytesLen, outHandlePtr) => {
      if (counters) counters.creates += 1;
      heapU32[outHandlePtr >>> 2] = 123;
      return 0;
    },
    _rac_solution_classify_yaml: (_yamlPtr, outKindPtr) => {
      heapU32[outKindPtr >>> 2] = 1;
      return 0;
    },
    _rac_solution_create_from_yaml: (_yamlPtr, outHandlePtr) => {
      if (counters) counters.creates += 1;
      heapU32[outHandlePtr >>> 2] = 456;
      return 0;
    },
    _rac_solution_start: () => {
      if (counters) counters.starts += 1;
      return 0;
    },
    _rac_solution_stop: () => 0,
    _rac_solution_cancel: () => 0,
    _rac_solution_feed: () => 0,
    _rac_solution_close_input: () => 0,
    _rac_solution_destroy: () => {
      if (counters) counters.destroys += 1;
    },
  };
}

describe('Emscripten module capability wiring', () => {
  afterEach(() => {
    clearRunanywhereModule();
    ModelRegistryAdapter.clearDefaultModule();
  });

  it('allows SolutionAdapter to use the registered commons module', () => {
    registerWasmModule(['commons'], fakeModule());
    const handle = SolutionAdapter.run({ yaml: 'operators: []\nmetadata:\n  rag: ignored' });
    expect(handle.isAlive).toBe(true);
    handle.destroy();
    expect(handle.isAlive).toBe(false);
  });

  it('frees the classifier buffer and skips creation on a native parse error', () => {
    const commons = fakeModule();
    const free = vi.spyOn(commons, '_free');
    const create = vi.spyOn(commons, '_rac_solution_create_from_yaml');
    commons._rac_solution_classify_yaml = () => -1;
    registerWasmModule(['commons'], commons);
    expect(() => SolutionAdapter.run({ yaml: 'operators: invalid' })).toThrow(/classify_yaml/);
    expect(free).toHaveBeenCalledOnce();
    expect(create).not.toHaveBeenCalled();
  });

  it.each([0, 1])('stops when YAML allocation %i fails', (successfulAllocations) => {
    const commons = fakeModule();
    registerWasmModule(['commons'], commons);
    const allocate = commons._malloc;
    const free = vi.spyOn(commons, '_free');
    const create = vi.spyOn(commons, '_rac_solution_create_from_yaml');
    let remaining = successfulAllocations;
    commons._malloc = (size) => remaining-- > 0 ? allocate(size) : 0;
    expect(() => SolutionAdapter.run({ yaml: 'operators: []' })).toThrow(/allocate solution YAML/);
    expect(free).toHaveBeenCalledTimes(successfulAllocations);
    expect(create).not.toHaveBeenCalled();
  });

  it('pins RAG and voice handles to their own hosts after classification in commons', () => {
    const commonsCalls: SolutionCallCounters = { creates: 0, starts: 0, destroys: 0 };
    const ragCalls: SolutionCallCounters = { creates: 0, starts: 0, destroys: 0 };
    const commonsModule = fakeModule(commonsCalls);
    const llamaModule = fakeModule();
    const ragModule = fakeModule(ragCalls);
    ragModule._rac_rag_session_create_proto = () => 0;
    ragModule._rac_rag_query_proto = () => 0;

    registerWasmModule(['commons'], commonsModule);
    // Registry replay is unrelated to this routing contract and the minimal
    // fake modules intentionally omit model-registry proto exports.
    ModelRegistryAdapter.clearDefaultModule();
    registerWasmModule(['llm'], llamaModule, ['llamacpp']);
    registerWasmModule(
      ['rag', 'embedding', 'stt', 'tts', 'vad'],
      ragModule,
      ['onnx'],
    );

    const ragYaml = "'rag':\n  embed_model_id: minilm\noperators: []";
    const voiceYaml = 'rag:metadata: x\nvoice_agent:\n  llm_model_id: qwen';
    const voiceModule = fakeModule();
    registerWasmModule(['voice-agent'], voiceModule);
    commonsModule._rac_solution_classify_yaml = (yamlPtr, outKindPtr) => {
      const yaml = commonsModule.UTF8ToString(yamlPtr);
      expect([ragYaml, voiceYaml]).toContain(yaml);
      commonsModule.HEAPU32![outKindPtr >>> 2] = yaml === ragYaml ? 2 : 3;
      return 0;
    };
    const ragHandle = SolutionAdapter.run({ yaml: ragYaml });
    ragHandle.start();
    ragHandle.destroy();

    const ragConfig = SolutionConfig.fromPartial({ rag: { embedModelId: 'minilm' } });
    const typedHandle = SolutionAdapter.run({ config: ragConfig });
    typedHandle.start();
    typedHandle.destroy();

    const bytesHandle = SolutionAdapter.run({
      configBytes: SolutionConfig.encode(ragConfig).finish(),
    });
    bytesHandle.start();
    bytesHandle.destroy();

    expect(ragCalls).toEqual({ creates: 3, starts: 3, destroys: 3 });
    expect(commonsCalls).toEqual({ creates: 0, starts: 0, destroys: 0 });

    const createVoice = vi.spyOn(voiceModule, '_rac_solution_create_from_yaml');
    const voiceHandle = SolutionAdapter.run({ yaml: voiceYaml });
    expect(createVoice).toHaveBeenCalledOnce();
    voiceHandle.start();
    voiceHandle.destroy();

    expect(commonsCalls).toEqual({ creates: 0, starts: 0, destroys: 0 });
    expect(ragCalls).toEqual({ creates: 3, starts: 3, destroys: 3 });
  });

  it('fails every RAG input form honestly when no module has RAG exports', () => {
    const commons = fakeModule();
    commons._rac_solution_classify_yaml = (_yamlPtr, outKindPtr) => {
      commons.HEAPU32![outKindPtr >>> 2] = 2;
      return 0;
    };
    registerWasmModule(['commons'], commons);
    expect(() => SolutionAdapter.run({ yaml: "'rag':\n  embed_model_id: minilm" }))
      .toThrow(/Backend not available for: Solutions\.rag/);
    const ragConfig = SolutionConfig.fromPartial({ rag: { embedModelId: 'minilm' } });
    expect(() => SolutionAdapter.run({ config: ragConfig }))
      .toThrow(/Backend not available for: Solutions\.rag/);
    expect(() => SolutionAdapter.run({
      configBytes: SolutionConfig.encode(ragConfig).finish(),
    })).toThrow(/Backend not available for: Solutions\.rag/);
  });

  it('clears ModelRegistryAdapter default module', () => {
    ModelRegistryAdapter.setDefaultModule(fakeModule());
    expect(ModelRegistryAdapter.tryDefault()).not.toBeNull();
    ModelRegistryAdapter.clearDefaultModule();
    expect(ModelRegistryAdapter.tryDefault()).toBeNull();
  });

  it('re-elects live registry and lifecycle adapters after backend teardown', () => {
    const commons = fakeModule();
    const backendA = fakeModule();
    const backendB = fakeModule();
    const resetCommons = vi.fn();
    const resetA = vi.fn();
    const resetB = vi.fn();
    commons._rac_model_lifecycle_reset = resetCommons;
    backendA._rac_model_lifecycle_reset = resetA;
    backendB._rac_model_lifecycle_reset = resetB;

    registerWasmModule(['commons'], commons);
    registerWasmModule(['llm'], backendA, ['llamacpp']);
    registerWasmModule(['stt'], backendB, ['sherpa']);

    unregisterWasmModule(backendB);

    expect(ModelRegistryAdapter.tryDefault()).not.toBeNull();
    expect(ModelLifecycleAdapter.tryDefault()?.reset()).toBe(true);
    expect(resetA).toHaveBeenCalledOnce();
    expect(resetB).not.toHaveBeenCalled();

    unregisterWasmModule(backendA);

    expect(ModelRegistryAdapter.tryDefault()).not.toBeNull();
    expect(ModelLifecycleAdapter.tryDefault()?.reset()).toBe(true);
    expect(resetCommons).toHaveBeenCalledOnce();
    expect(resetA).toHaveBeenCalledOnce();
    expect(resetB).not.toHaveBeenCalled();
  });

  it('keeps a modality default when the survivor only owns a lower-priority slot', () => {
    const llmBackend = fakeModule();
    const ragBackend = fakeModule();

    registerWasmModule(['llm'], llmBackend, ['llamacpp']);
    registerWasmModule(['rag'], ragBackend, ['onnx']);
    expect(ModalityProtoAdapter.tryDefault()).not.toBeNull();

    unregisterWasmModule(llmBackend);

    // `rag` is still claimed, so the aggregate default must fall back to it
    // rather than going null.
    expect(ModalityProtoAdapter.tryDefault()).not.toBeNull();
  });

  it.each([
    ['llamacpp then onnx', ['llamacpp', 'onnx'] as const],
    ['onnx then llamacpp', ['onnx', 'llamacpp'] as const],
  ])('routes sibling capabilities regardless of registration order: %s', (_name, order) => {
    const llama = fakeModule();
    const onnx = fakeModule();
    for (const backend of order) {
      if (backend === 'llamacpp') {
        registerWasmModule(['llm', 'vlm'], llama, ['llamacpp'], {
          backend: 'llamacpp',
          acceleration: 'cpu',
        });
      } else {
        registerWasmModule(['stt', 'tts', 'embedding'], onnx, ['onnx', 'sherpa'], {
          backend: 'onnx-sherpa',
          acceleration: 'cpu',
        });
      }
    }
    expect(getModuleForCapability('llm')).toBe(llama);
    expect(getModuleForCapability('embedding')).toBe(onnx);
    expect(getWasmModuleRecordForCapability('llm')).toMatchObject({
      backend: 'llamacpp',
      acceleration: 'cpu',
      readiness: 'ready',
    });
  });

  it('does not let an acceleration reload steal sibling capabilities', () => {
    const onnx = fakeModule();
    const llamaCpu = fakeModule();
    const llamaWebGpu = fakeModule();
    registerWasmModule(['stt', 'tts', 'embedding'], onnx, ['onnx'], {
      backend: 'onnx-sherpa',
      acceleration: 'cpu',
    });
    registerWasmModule(['llm', 'vlm'], llamaCpu, ['llamacpp'], {
      backend: 'llamacpp',
      acceleration: 'cpu',
    });
    unregisterWasmModule(llamaCpu);
    registerWasmModule(['llm', 'vlm'], llamaWebGpu, ['llamacpp'], {
      backend: 'llamacpp',
      acceleration: 'webgpu',
    });

    expect(getModuleForCapability('llm')).toBe(llamaWebGpu);
    expect(getModuleForCapability('embedding')).toBe(onnx);
    expect(getWasmModuleRecordForCapability('embedding')?.generation).toBeGreaterThan(0);
  });

  it('lists a module demoted by later registrations, but not as a capability owner', () => {
    const demoted = fakeModule();
    const onnx = fakeModule();
    const llama = fakeModule();
    registerWasmModule(['llm', 'embedding'], demoted);
    registerWasmModule(['stt', 'embedding'], onnx);
    registerWasmModule(['llm'], llama);

    expect(getModuleForCapability('llm')).toBe(llama);
    expect(getModuleForCapability('embedding')).toBe(onnx);
    expect(getAllRegisteredModules()).toEqual([demoted, onnx, llama]);
    const owners = getCapabilityOwnerModules();
    expect(owners).toHaveLength(2);
    expect(owners).toEqual(expect.arrayContaining([llama, onnx]));

    unregisterWasmModule(demoted);
    expect(getAllRegisteredModules()).toEqual([onnx, llama]);
  });
});

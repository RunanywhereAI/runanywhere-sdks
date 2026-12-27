/**
 * RunAnywhere+TextGeneration.ts
 *
 * Text generation namespace — mirrors Swift's `RunAnywhere+TextGeneration.swift`.
 * Provides `RunAnywhere.textGeneration.*` capability surface (generate / generateStream / chat).
 * Also exposes the canonical §3 verbs `generateStructuredStream` and
 * `extractStructuredOutput` as flat top-level functions for use by RunAnywhere.ts.
 *
 * All paths go through proto-byte adapters — there is no JS provider routing.
 */

import {
  LLMStreamEventKind,
  type LLMGenerateRequest,
  type LLMStreamEvent,
} from '@runanywhere/proto-ts/llm_service';
import { ChatMessage as ChatMessageMessage, MessageRole, type ChatMessage } from '@runanywhere/proto-ts/chat';
import {
  LLMGenerationOptions as LLMGenerationOptionsMessage,
  type LLMGenerationOptions,
  type LLMGenerationResult,
} from '@runanywhere/proto-ts/llm_options';
import { FinishReason } from '@runanywhere/proto-ts/finish_reason';
import { lLMGenerationOptionsDefaults } from '@runanywhere/proto-ts/convenience/llm_options_convenience';
import type { ToolCall } from '@runanywhere/proto-ts/tool_calling';
import { TokenUsage } from '@runanywhere/proto-ts/token_usage';
import type {
  StructuredOutputOptions,
  StructuredOutputResult,
} from '@runanywhere/proto-ts/structured_output';
import type { LLMStreamingResult } from '../../types/index.js';
import { AsyncQueue } from '@runanywhere/proto-ts/streams/push';
import { SDKException } from '../../Foundation/SDKException.js';
import { LLMProtoAdapter, StructuredOutputProtoAdapter } from '../../Adapters/ModalityProtoAdapter.js';
import {
  getLlamaBackendWorkerDeadReason,
  mustUseLlamaBackendWorker,
} from '../../runtime/BackendWorkerModelOwnership.js';

export type { LLMGenerationOptions, LLMGenerationResult };
export type { LLMStreamingResult };
export type { StructuredOutputResult };

/**
 * A discriminated structured-output stream event. `StructuredOutputStreamEvent`
 * and `StructuredOutputStreamEventKind` were deleted outright from
 * idl/structured_output.proto (API-realignment so-p2) — structured
 * generation now rides the ordinary LLM stream
 * (`LLMGenerationOptions.structuredOutput`), so this is a Web-local type
 * describing the token/completed events `generateStructuredStream` yields.
 */
export type StructuredOutputStreamEvent =
  | { kind: 'token'; token: string }
  | { kind: 'completed'; result: StructuredOutputResult };

export type TextGenerationOptions = Partial<LLMGenerationOptions> & {
  prompt: string;
  /** Alternating user/assistant entries retained for conversational turns. */
  history?: ChatMessage[];
  /** Stable conversation identifier for backends that maintain a prompt cache. */
  conversationId?: string;
};

// ---------------------------------------------------------------------------
// Schema type accepted by the canonical structured-output verbs.
// ---------------------------------------------------------------------------

/** Minimal JSON Schema descriptor accepted by structured-output methods. */
export interface JSONSchemaDescriptor {
  jsonSchema: string;
  parse?: (text: string) => unknown;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

function buildLLMGenerateRequest(
  prompt: string,
  options: Omit<TextGenerationOptions, 'prompt'> = {},
): LLMGenerateRequest {
  const { history, conversationId, ...generationOptions } = options;
  const canonicalOptions = LLMGenerationOptionsMessage.fromPartial({
    ...lLMGenerationOptionsDefaults(),
    ...generationOptions,
  });
  const messages: ChatMessage[] = [
    ...(history ?? []),
    ChatMessageMessage.fromPartial({ role: MessageRole.MESSAGE_ROLE_USER, content: prompt }),
  ];
  return {
    requestId: '',
    modelId: '',
    conversationId: conversationId ?? '',
    messages,
    options: canonicalOptions,
  };
}

function isLLMGenerateRequest(
  value: LLMGenerateRequest | TextGenerationOptions,
): value is LLMGenerateRequest {
  // `requestId` is a required proto field on LLMGenerateRequest and does not
  // exist on LLMGenerationOptions, so its presence identifies the
  // request-shaped overload argument.
  return 'requestId' in value;
}

function normalizeLLMGenerateRequest(
  requestOrOptions: LLMGenerateRequest | TextGenerationOptions,
): LLMGenerateRequest {
  if (isLLMGenerateRequest(requestOrOptions)) {
    return {
      ...requestOrOptions,
      options: LLMGenerationOptionsMessage.fromPartial({
        ...lLMGenerationOptionsDefaults(),
        ...requestOrOptions.options,
      }),
    };
  }
  return buildLLMGenerateRequest(requestOrOptions.prompt, requestOrOptions);
}

function structuredOutputOptionsFromSchema(
  schema: JSONSchemaDescriptor,
): StructuredOutputOptions {
  return {
    includeSchemaInPrompt: true,
    schema: schema.jsonSchema,
  };
}

function streamingResultFromEvents(
  events: AsyncIterable<LLMStreamEvent>,
  cancelNative: () => void,
): LLMStreamingResult {
  const queue = new AsyncQueue<string>();
  const eventQueue = new AsyncQueue<LLMStreamEvent>();
  let started = false;
  let cancelled = false;
  let fullText = '';
  let finalEvent: LLMStreamEvent | undefined;
  // pass2-syn-010-followup-web: surface LLMStreamEvent.toolCall (proto field 18)
  // on the final LLMGenerationResult.toolCalls list so callers driving tool
  // calling through the streaming path see the same shape they would see from
  // the non-streaming `generate()` call. C++ producer emits this field when the
  // backend supports streamed tool-call deltas (libprotobuf-enabled builds);
  // on WASM the field is currently always absent (see syn-010 evidence).
  const accumulatedToolCalls: ToolCall[] = [];
  let startProducer = (): void => {};
  const result = new Promise<LLMGenerationResult>((resolve, reject) => {
    const start = (): void => {
      if (started) return;
      started = true;
      void (async () => {
        try {
          for await (const event of events) {
            finalEvent = event;
            eventQueue.push(event);
            if (event.token) {
              if (event.eventKind !== LLMStreamEventKind.LLM_STREAM_EVENT_KIND_THINKING) {
                fullText += event.token;
                queue.push(event.token);
              }
            }
            if (event.toolCall) {
              accumulatedToolCalls.push(event.toolCall);
            }
            if (event.error) {
              throw new SDKException(event.error);
            }
          }
          queue.complete();
          eventQueue.complete();
          resolve(
            finalLLMResult(
              fullText,
              finalEvent,
              accumulatedToolCalls,
            ),
          );
        } catch (error) {
          const normalized = error instanceof Error ? error : new Error(String(error));
          queue.fail(normalized);
          eventQueue.fail(normalized);
          reject(error);
        }
      })();
    };

    startProducer = start;
    start();
  });

  const stream: AsyncIterable<string> = {
    [Symbol.asyncIterator]() {
      startProducer();
      return queue[Symbol.asyncIterator]();
    },
  };
  // A mid-stream failure already throws from `stream`/`events`, so a caller
  // that leaves its `for await` through that throw may never await `result`.
  // Mark it handled; `await result` still rejects for callers that do.
  void result.catch(() => undefined);

  return {
    events: eventQueue,
    stream,
    result,
    cancel() {
      if (cancelled) return;
      cancelled = true;
      // Fire the native cancel proto. The underlying `events` async iter
      // terminates once the native stream finishes (immediately for sync
      // backends, on next yield for async ones). The producer IIFE above
      // calls `queue.complete()` when the upstream loop exits, so we
      // intentionally do NOT close the queue here — tokens already emitted
      // by the backend remain observable to consumers iterating after the
      // cancel call.
      cancelNative();
    },
  };
}

function finalLLMResult(
  fullText: string,
  finalEvent?: LLMStreamEvent,
  streamedToolCalls: ToolCall[] = [],
): LLMGenerationResult {
  const final = finalEvent?.result;
  const generationTimeMs = final?.generationTimeMs ?? 0;
  // Prefer tool_calls from the final LLMGenerationResult (whole-call snapshot)
  // when present; otherwise fall back to the per-event accumulator so callers
  // still see streamed tool calls on backends that don't emit a final result.
  const toolCalls = final?.toolCalls?.length ? final.toolCalls : streamedToolCalls;
  const thinkingContent = final?.thinkingContent || undefined;
  const answerText = (final?.text ?? fullText).trim();
  return {
    text: answerText,
    thinkingContent,
    modelUsed: '',
    generationTimeMs,
    finishReason: finalEvent?.finishReason
      || final?.finishReason
      || FinishReason.FINISH_REASON_UNSPECIFIED,
    thinkingTokens: final?.thinkingTokens ?? 0,
    responseTokens: final?.responseTokens ?? 0,
    usage: final?.usage ?? TokenUsage.create(),
    error: final?.error ?? finalEvent?.error,
    cachedPromptTokens: 0,
    promptEvalTimeMs: final?.promptEvalTimeMs ?? 0,
    decodeTimeMs: final?.decodeTimeMs ?? 0,
    toolCalls,
    toolResults: final?.toolResults ?? [],
  };
}

function requireProtoLLM(verb: string): NonNullable<ReturnType<typeof LLMProtoAdapter.tryDefault>> {
  const adapter = LLMProtoAdapter.tryDefault();
  if (!adapter || !adapter.supportsProtoLLM()) {
    throw SDKException.backendNotAvailable(
      verb,
      'No Web WASM backend with rac_llm_*_proto exports is registered. ' +
      'Install a backend package and call its register() before generating text.',
    );
  }
  return adapter;
}

// ---------------------------------------------------------------------------
// Core generation verbs
// ---------------------------------------------------------------------------

/**
 * Generate text through the generated-proto C++ LLM service ABI.
 *
 * The request overload mirrors Swift
 * `RunAnywhere.generate(_ request: RALLMGenerateRequest)`
 * (RunAnywhere+TextGeneration.swift:43-58); the options overload mirrors the
 * prompt convenience entry point and assembles the request with the Swift
 * defaults applied.
 */
async function generate(request: LLMGenerateRequest): Promise<LLMGenerationResult>;
async function generate(options: TextGenerationOptions): Promise<LLMGenerationResult>;
async function generate(
  requestOrOptions: LLMGenerateRequest | TextGenerationOptions,
): Promise<LLMGenerationResult> {
  const adapter = requireProtoLLM('TextGeneration.generate');
  const result = await adapter.generate(normalizeLLMGenerateRequest(requestOrOptions));
  if (!result) {
    throw SDKException.backendNotAvailable(
      'TextGeneration.generate',
      'Native LLM proto path returned no result.',
    );
  }
  return result;
}

/**
 * Stream text generation through the generated-proto C++ LLM service ABI.
 *
 * The request overload mirrors Swift
 * `RunAnywhere.generateStream(_ request: RALLMGenerateRequest)`
 * (RunAnywhere+TextGeneration.swift:72-87).
 */
async function generateStream(request: LLMGenerateRequest): Promise<LLMStreamingResult>;
async function generateStream(options: TextGenerationOptions): Promise<LLMStreamingResult>;
async function generateStream(
  requestOrOptions: LLMGenerateRequest | TextGenerationOptions,
): Promise<LLMStreamingResult> {
  const adapter = requireProtoLLM('TextGeneration.generateStream');
  const events = adapter.generateStream(normalizeLLMGenerateRequest(requestOrOptions));
  return streamingResultFromEvents(events, () => {
    adapter.cancel();
  });
}

// ---------------------------------------------------------------------------
// §3 `generateStructuredStream` — canonical flat verb
// ---------------------------------------------------------------------------

/**
 * Streaming structured output (§3 `generateStructuredStream`).
 *
 * Mirrors Swift `RunAnywhere.generateStructuredStream(prompt:schema:options:)`
 * (RunAnywhere+StructuredOutput.swift:58-134): generation runs through the
 * real LLM streaming path with the structured-output options applied to the
 * request; each non-empty token is emitted as a `.token`
 * `StructuredOutputStreamEvent`, and once the producer finishes the
 * accumulated text is parsed via `extractStructuredOutput` and emitted as the
 * terminal `.completed` event carrying the validated `StructuredOutputResult`.
 *
 * In-flight failures (LLM driver errors, parse/validation errors) terminate
 * the iterable with a throw, matching the cross-SDK contract (Swift
 * `AsyncThrowingStream`, Kotlin `Flow` exception propagation).
 *
 * Cancellation parity: the native stream is cancelled only when the consumer
 * abandons iteration while the producer is still live — mirroring Swift's
 * `onTermination` switch (RunAnywhere+StructuredOutput.swift:113-132) that
 * fires `cancelGeneration()` solely on `.cancelled`, never after producer
 * completion.
 */
export async function* generateStructuredStream(
  prompt: string,
  schema: JSONSchemaDescriptor,
  options?: Partial<LLMGenerationOptions>,
): AsyncIterable<StructuredOutputStreamEvent> {
  const streaming = await generateStream({
    ...options,
    prompt,
    structuredOutput: structuredOutputOptionsFromSchema(schema),
  });

  let accumulated = '';
  let nativeStreamDone = false;
  try {
    for await (const token of streaming.stream) {
      if (!token) continue;
      accumulated += token;
      yield { kind: 'token', token };
    }
    nativeStreamDone = true;
    // Surface in-flight generation failures as throws before parsing.
    await streaming.result;
    const result = await extractStructuredOutputAsync(accumulated, schema);
    yield { kind: 'completed', result };
  } catch (error) {
    // Producer self-terminated (stream/result/parse failure) — never fire
    // the native cancel for it. `generateStream` already marks `result`
    // handled, so its duplicate rejection needs no guard here.
    nativeStreamDone = true;
    throw error;
  } finally {
    if (!nativeStreamDone) streaming.cancel();
  }
}

// ---------------------------------------------------------------------------
// §3 `extractStructuredOutput` — canonical flat verb
// ---------------------------------------------------------------------------

/**
 * Extract and validate structured output from already-generated text (§3).
 *
 * Native structured-output extraction is owned by the C++ modality layer.
 */
export function extractStructuredOutput(
  text: string,
  schema: JSONSchemaDescriptor,
): StructuredOutputResult {
  if (!text) {
    throw SDKException.validationFailed({
      fieldPath: 'StructuredOutputParseRequest.text',
      message: 'StructuredOutputParseRequest.text is required',
    });
  }
  // This facade is synchronous, whereas BackendWorker RPC is intentionally
  // asynchronous. Do not invoke the main-thread structured-output ABI when
  // the LLM (and therefore its commons heap) belongs to the Llama worker.
  if (mustUseLlamaBackendWorker()) {
    throw SDKException.backendNotAvailable(
      'extractStructuredOutput',
      getLlamaBackendWorkerDeadReason()
        ?? 'Structured-output parsing requires the Llama BackendWorker, but this synchronous API cannot perform worker RPC. Use a main-thread model or the async worker-aware extractStructuredOutputAsync().',
    );
  }
  const adapter = StructuredOutputProtoAdapter.tryDefault();
  if (!adapter?.supportsProtoParse()) {
    throw SDKException.backendNotAvailable(
      'extractStructuredOutput',
      'This Web WASM build does not export rac_structured_output_parse_proto.',
    );
  }
  const result = adapter.parse({
    requestId: '',
    text,
    options: structuredOutputOptionsFromSchema(schema),
    metadata: {},
  });
  if (!result) {
    throw SDKException.processingFailed('Structured-output parsing returned no result.');
  }
  return result;
}

/**
 * Async, worker-aware variant of `extractStructuredOutput` (§3).
 *
 * Routes `structured.parse` to the Llama BackendWorker when the model is
 * worker-owned, and falls back to the sync path for main-thread models.
 */
export async function extractStructuredOutputAsync(
  text: string,
  schema: JSONSchemaDescriptor,
): Promise<StructuredOutputResult> {
  if (!text) {
    throw SDKException.validationFailed({
      fieldPath: 'StructuredOutputParseRequest.text',
      message: 'StructuredOutputParseRequest.text is required',
    });
  }
  const adapter = StructuredOutputProtoAdapter.tryDefault();
  if (!adapter?.supportsProtoParse()) {
    throw SDKException.backendNotAvailable(
      'extractStructuredOutputAsync',
      'This Web WASM build does not export rac_structured_output_parse_proto.',
    );
  }
  const result = await adapter.parseAsync({
    requestId: '',
    text,
    options: structuredOutputOptionsFromSchema(schema),
    metadata: {},
  });
  if (!result) {
    throw SDKException.processingFailed('Structured-output parsing returned no result.');
  }
  return result;
}

// ---------------------------------------------------------------------------
// TextGeneration namespace object
// ---------------------------------------------------------------------------

export const TextGeneration = {
  /**
   * Returns true when a backend module's `register()` has installed a WASM
   * module that exports the proto-byte LLM ABI (`rac_llm_*_proto` symbols).
   * Mirrors `RunAnywhere.stt.supportsProtoSTT()` for the LLM modality.
   */
  supportsProtoLLM(): boolean {
    return LLMProtoAdapter.tryDefault()?.supportsProtoLLM() ?? false;
  },

  generate,

  generateStream,

  cancelGeneration(): void {
    LLMProtoAdapter.tryDefault()?.cancel();
  },

  async chat(prompt: string, options?: Partial<LLMGenerationOptions>): Promise<string> {
    const result = await TextGeneration.generate({
      ...(options ?? {}),
      prompt,
    });
    return result.text;
  },

  generateStructuredStream,
  extractStructuredOutput,
  extractStructuredOutputAsync,
};

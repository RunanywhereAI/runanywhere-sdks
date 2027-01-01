import { beforeEach, describe, expect, it, vi } from 'vitest';

const llmGenerate = vi.fn();
const supportsProtoParse = vi.fn();
const parseAsync = vi.fn();

vi.mock('../../../../../src/Public/API/Runtime/Prerequisites', () => ({
  ensureReady: vi.fn(async () => undefined),
  ensureModelForCategory: vi.fn(async () => 'm'),
}));
vi.mock('../../../../../src/Public/Extensions/RunAnywhere+ModelLifecycle', () => ({
  WebModelLifecycle: {
    modelInfoForCategory: vi.fn(() => null),
  },
}));
vi.mock('../../../../../src/Adapters/ModalityProtoAdapter', () => ({
  LLMProtoAdapter: {
    tryDefault: () => ({
      supportsProtoLLM: () => true,
      generate: (...args: unknown[]) => llmGenerate(...args),
    }),
  },
  StructuredOutputProtoAdapter: {
    tryDefault: () => ({
      supportsProtoParse: () => supportsProtoParse(),
      parseAsync: (...args: unknown[]) => parseAsync(...args),
    }),
  },
}));

import { llm } from '../../../../../src/Public/API/Namespaces/llm';

const schema = { json: '{"type":"object","properties":{"city":{"type":"string"}}}' };

describe('llm.generateStructured parser and empty-text handling', () => {
  beforeEach(() => {
    llmGenerate.mockReset();
    supportsProtoParse.mockReset();
    parseAsync.mockReset();
    supportsProtoParse.mockReturnValue(true);
  });

  it('passes extracted JSON to the custom parser when model output has surrounding prose', async () => {
    llmGenerate.mockResolvedValue({
      text: 'Here you go: {"city":"Paris"}!',
      thinkingContent: '',
      toolCalls: [],
      finishReason: 1,
      modelUsed: 'test-model',
    });
    parseAsync.mockResolvedValue({
      json: '{"city":"Paris"}',
      rawText: 'Here you go: {"city":"Paris"}!',
      validation: { isValid: true },
    });
    const parse = vi.fn((text: string) => ({ parsed: text }));

    const result = await llm.generateStructured('Where is Paris?', { ...schema, parse });

    expect(parse).toHaveBeenCalledWith('{"city":"Paris"}');
    expect(result.value).toEqual({ parsed: '{"city":"Paris"}' });
    expect(result.valid).toBe(true);
  });

  it('propagates errors thrown by a custom parser', async () => {
    const parserError = new Error('custom parse failed');
    llmGenerate.mockResolvedValue({
      text: 'Answer: {"city":123}',
      thinkingContent: '',
      toolCalls: [],
      finishReason: 1,
      modelUsed: 'test-model',
    });
    parseAsync.mockResolvedValue({
      json: '{"city":123}',
      rawText: 'Answer: {"city":123}',
      validation: { isValid: true },
    });
    const parse = vi.fn(() => {
      throw parserError;
    });

    await expect(
      llm.generateStructured('Where is Paris?', { ...schema, parse }),
    ).rejects.toBe(parserError);
  });

  it('rejects empty generated text with a validation error before missing-export check', async () => {
    llmGenerate.mockResolvedValue({
      text: '',
      thinkingContent: '',
      toolCalls: [],
      finishReason: 1,
      modelUsed: 'test-model',
    });
    supportsProtoParse.mockReturnValue(false);

    await expect(llm.generateStructured('Where is Paris?', schema)).rejects.toMatchObject({
      fieldPath: 'StructuredOutputParseRequest.text',
      message: 'StructuredOutputParseRequest.text is required',
    });
    expect(parseAsync).not.toHaveBeenCalled();
  });

  it('reports missing export only when supportsProtoParse is false', async () => {
    llmGenerate.mockResolvedValue({
      text: '{"city":"Paris"}',
      thinkingContent: '',
      toolCalls: [],
      finishReason: 1,
      modelUsed: 'test-model',
    });
    supportsProtoParse.mockReturnValue(false);

    await expect(llm.generateStructured('Where is Paris?', schema)).rejects.toMatchObject({
      proto: {
        nestedMessage: expect.stringContaining(
          'This Web WASM build does not export rac_structured_output_parse_proto',
        ),
      },
    });
  });
});

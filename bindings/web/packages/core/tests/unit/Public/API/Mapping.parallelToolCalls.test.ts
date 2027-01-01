/**
 * #1660: `llm.generate` could not ask for parallel tool calls because
 * `toProtoLlmOptions` hardcoded `parallelToolCalls: false` and the public
 * `LlmOptions` had no field for it. The lower-level
 * `toolCalling.generateWithTools` already forwarded the proto option.
 */

import { describe, expect, it } from 'vitest';
import { toProtoLlmOptions } from '../../../../src/Public/API/Mapping.js';

describe('toProtoLlmOptions parallelToolCalls forwarding', () => {
  it('defaults to serial tool calls when unset', () => {
    const proto = toProtoLlmOptions({ toolChoice: { kind: 'auto' } });
    expect(proto.toolCalling?.parallelToolCalls).toBe(false);
  });

  it('forwards an explicit parallelToolCalls = true to the toolCalling submessage', () => {
    const proto = toProtoLlmOptions({
      toolChoice: { kind: 'auto' },
      parallelToolCalls: true,
    });
    expect(proto.toolCalling?.parallelToolCalls).toBe(true);
  });

  it('forwards an explicit parallelToolCalls = false unchanged', () => {
    const proto = toProtoLlmOptions({
      toolChoice: { kind: 'auto' },
      parallelToolCalls: false,
    });
    expect(proto.toolCalling?.parallelToolCalls).toBe(false);
  });

  it('parallelToolCalls = true builds a toolCalling submessage from the option alone', () => {
    const proto = toProtoLlmOptions({ parallelToolCalls: true });
    expect(proto.toolCalling).toBeDefined();
    expect(proto.toolCalling?.parallelToolCalls).toBe(true);
  });

  it('parallelToolCalls = false builds a toolCalling submessage from the option alone', () => {
    const proto = toProtoLlmOptions({ parallelToolCalls: false });
    expect(proto.toolCalling).toBeDefined();
    expect(proto.toolCalling?.parallelToolCalls).toBe(false);
  });
});

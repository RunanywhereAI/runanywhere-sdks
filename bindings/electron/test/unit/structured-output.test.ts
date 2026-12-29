import assert from 'node:assert/strict';
import { test } from 'node:test';
import { toProtoOptions } from '../../dist/api/llm-abi';

test('schema prompt defaults on and preserves false', () => {
  const schema = { type: 'object' } as const;
  const defaults = toProtoOptions({ structuredOutput: { schema } });
  const custom = toProtoOptions({ structuredOutput: { schema, includeSchemaInPrompt: false } });
  assert.equal(defaults.structuredOutput?.includeSchemaInPrompt, true);
  assert.equal(custom.structuredOutput?.includeSchemaInPrompt, false);
});

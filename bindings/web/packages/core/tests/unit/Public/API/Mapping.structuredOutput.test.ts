import { expect, it } from 'vitest';
import { toProtoStructuredOutputOptions } from '../../../../src/Public/API/Mapping.js';

it('defaults schema instructions on and preserves false', () => {
  expect(toProtoStructuredOutputOptions('{}').includeSchemaInPrompt).toBe(true);
  expect(toProtoStructuredOutputOptions('{}', 'repair', false).includeSchemaInPrompt).toBe(false);
});

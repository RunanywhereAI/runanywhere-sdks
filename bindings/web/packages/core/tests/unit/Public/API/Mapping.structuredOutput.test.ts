import { expect, it } from 'vitest';
import { toProtoStructuredOutputOptions } from '../../../../src/Public/API/Mapping';

it('defaults schema instructions on and preserves false', () => {
  expect(toProtoStructuredOutputOptions('{}').includeSchemaInPrompt).toBe(true);
  expect(toProtoStructuredOutputOptions('{}', 'repair', false).includeSchemaInPrompt).toBe(false);
});

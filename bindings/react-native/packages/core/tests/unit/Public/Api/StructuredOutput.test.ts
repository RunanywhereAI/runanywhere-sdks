import { toLlmOptions } from '../../../../src/Public/Api/Options';

test('schema prompt defaults on and preserves false', () => {
  const schema = '{}';
  const defaults = toLlmOptions({ structuredOutput: { schema } });
  const custom = toLlmOptions({ structuredOutput: { schema, includeSchemaInPrompt: false } });
  expect(defaults.structuredOutput?.includeSchemaInPrompt).toBe(true);
  expect(custom.structuredOutput?.includeSchemaInPrompt).toBe(false);
});

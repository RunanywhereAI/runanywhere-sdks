import 'package:flutter_test/flutter_test.dart';
import 'package:runanywhere/public/api/types/options.dart';

void main() {
  test('schema prompt defaults on and preserves false', () {
    const defaults = StructuredOutput(schema: '{}');
    const custom = StructuredOutput(schema: '{}', includeSchemaInPrompt: false);
    expect(defaults.toProto().includeSchemaInPrompt, isTrue);
    expect(custom.toProto().hasIncludeSchemaInPrompt(), isTrue);
    expect(custom.toProto().includeSchemaInPrompt, isFalse);
  });
}

import XCTest
@testable import RunAnywhere

final class StructuredOutputOptionsTests: XCTestCase {
    func testSchemaPromptDefaultsOnAndPreservesFalse() {
        XCTAssertTrue(StructuredOutput(schema: "{}").toProto().includeSchemaInPrompt)
        let proto = StructuredOutput(schema: "{}", includeSchemaInPrompt: false).toProto()
        XCTAssertTrue(proto.hasIncludeSchemaInPrompt)
        XCTAssertFalse(proto.includeSchemaInPrompt)
    }
}

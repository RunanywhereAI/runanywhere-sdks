@testable import RunAnywhere
import XCTest

final class StructuredOutputOptionsTests: XCTestCase {
    func testSchemaPromptDefaultsOnAndPreservesFalse() {
        XCTAssertTrue(StructuredOutput(schema: "{}").toProto().includeSchemaInPrompt)
        let proto = StructuredOutput(schema: "{}", includeSchemaInPrompt: false).toProto()
        XCTAssertTrue(proto.hasIncludeSchemaInPrompt)
        XCTAssertFalse(proto.includeSchemaInPrompt)
    }
}

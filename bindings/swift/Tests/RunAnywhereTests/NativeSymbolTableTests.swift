//
//  NativeSymbolTableTests.swift
//  RunAnywhere SDK
//
//  Every C function the SDK looks up by name has to be in the table of
//  CRACommons/native_symbols.c. Otherwise the linker drops it from the app.
//

import CRACommons
import XCTest

final class NativeSymbolTableTests: XCTestCase {
    func testTableListsEveryFunctionTheSDKLooksUp() throws {
        let names = try namesInSources()

        XCTAssertGreaterThan(names.count, 100)
        XCTAssertEqual(names.filter { ra_native_symbol($0) == nil }.sorted(), [])
    }

    func testUnknownNameIsNotFound() {
        XCTAssertNil(ra_native_symbol("rac_no_such_function"))
    }

    /// Every `"rac_…"` literal in the Swift sources of the SDK.
    private func namesInSources() throws -> Set<String> {
        let sources = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .appendingPathComponent("../../Sources/RunAnywhere")
            .standardizedFileURL
        let files = try XCTUnwrap(FileManager.default.enumerator(at: sources, includingPropertiesForKeys: nil))
        var names: Set<String> = []
        for case let file as URL in files where file.pathExtension == "swift" {
            let text = try String(contentsOf: file, encoding: .utf8)
            names.formUnion(text.matches(of: #/"(rac_[a-z0-9_]+)"/#).map { String($0.output.1) })
        }
        return names
    }
}

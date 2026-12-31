//
//  HTTPClientAdapterBuildURLTests.swift
//  RunAnywhere SDK
//
//  Issue #1763: a base URL ending in `/` must not give `//api/...`.
//  `buildURL` joins the same way as the core's `rac_build_url()`.
//

import Foundation
import XCTest

@testable import RunAnywhere

final class HTTPClientAdapterBuildURLTests: XCTestCase {

    private func build(_ base: String, _ path: String) -> String {
        HTTPClientAdapter.buildURL(base: URL(string: base)!, path: path).absoluteString
    }

    func testBaseWithoutTrailingSlash() {
        XCTAssertEqual(build("https://host", "/api/v1/devices"), "https://host/api/v1/devices")
    }

    func testTrailingSlashOnBaseIsNotDoubled() {
        XCTAssertEqual(build("https://host/", "/api/v1/devices"), "https://host/api/v1/devices")
    }

    func testBasePathWithTrailingSlashIsKept() {
        XCTAssertEqual(build("https://host/base/", "/api/v1/devices"), "https://host/base/api/v1/devices")
    }

    func testQueryStringIsKeptWithTrailingSlash() {
        XCTAssertEqual(build("https://host/", "/api/v1/devices?a=1"), "https://host/api/v1/devices?a=1")
    }

    func testAbsolutePathIsReturnedAsIs() {
        XCTAssertEqual(build("https://host/", "https://other/x"), "https://other/x")
    }
}

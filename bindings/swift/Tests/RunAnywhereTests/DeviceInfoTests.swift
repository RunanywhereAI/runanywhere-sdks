//
//  DeviceInfoTests.swift
//  RunAnywhere SDK
//
//  The device description goes out with telemetry, so it must not name a person.
//

import XCTest

@testable import RunAnywhere

final class DeviceInfoTests: XCTestCase {
    #if os(macOS)
    func testDeviceModelIsNotTheNameOfTheComputer() {
        let model = DeviceInfoFactory.current.deviceModel

        XCTAssertFalse(model.isEmpty)
        XCTAssertNotEqual(model, Host.current().localizedName)
        XCTAssertNotEqual(model, ProcessInfo.processInfo.hostName)
    }
    #endif
}

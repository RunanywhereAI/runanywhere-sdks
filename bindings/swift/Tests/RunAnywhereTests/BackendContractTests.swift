//
//  BackendContractTests.swift
//  RunAnywhere SDK
//
//  What the Swift SDK puts on the wire for the backend calls it sends itself
//  (device registration and telemetry): URL, method and headers. The C++ core
//  owns the endpoint paths and sends authenticate, refresh and model
//  assignments; `core/tests/test_backend_contract.cpp` covers those.
//

import CRACommons
import Foundation
import os
import XCTest

@testable import RunAnywhere

final class BackendContractTests: XCTestCase {

    private static let baseURL = "https://backend.example.test"
    private static let apiKey = "contract-test-api-key"
    private static let telemetryPath = "/api/v2/sdk/telemetry/llm"
    private static let registerPath = "/api/v1/devices/register"

    private let sent = OSAllocatedUnfairLock<[URLRequest]>(initialState: [])

    override func setUp() {
        super.setUp()
        rac_auth_reset()
        let sent = self.sent
        StubURLProtocol.responder = { request in
            sent.withLock { $0.append(request) }
            return StubResponse(statusCode: 200, headers: [:], body: Data("{}".utf8))
        }
        let config = URLSessionConfiguration.ephemeral
        config.protocolClasses = [StubURLProtocol.self]
        URLSessionHttpTransport.registerBufferedSessionForTesting(URLSession(configuration: config))
        URLSessionHttpTransport.register()
    }

    override func tearDown() async throws {
        await HTTPClientAdapter.shared.shutdown()
        rac_auth_reset()
        StubURLProtocol.reset()
        URLSessionHttpTransport.unregister()
        try await super.tearDown()
    }

    func testKeylessTelemetryIsPostedWithoutCredentials() async throws {
        await HTTPClientAdapter.shared.configure(baseURL: Self.baseURL, apiKey: "")

        _ = try await HTTPClientAdapter.shared.post(Self.telemetryPath, json: "{}", requiresAuth: false)

        let request = try onlyRequest()
        XCTAssertEqual(request.httpMethod, "POST")
        XCTAssertEqual(request.url?.absoluteString, Self.baseURL + Self.telemetryPath)
        XCTAssertEqual(request.value(forHTTPHeaderField: "Content-Type"), "application/json")
        XCTAssertEqual(request.value(forHTTPHeaderField: "X-Platform"), SDKConstants.platform)
        XCTAssertNotNil(request.value(forHTTPHeaderField: "X-SDK-Client"))
        XCTAssertEqual(request.value(forHTTPHeaderField: "X-SDK-Version"), SDKConstants.version)
        XCTAssertNil(request.value(forHTTPHeaderField: "apikey"))
        XCTAssertNil(request.value(forHTTPHeaderField: "Authorization"))
    }

    func testDeviceRegistrationSendsTheKeyAndTheAccessTokenSeparately() async throws {
        await signIn(with: "jwt-token", lifetime: 3600)
        defer { rac_state_shutdown() }

        _ = try await HTTPClientAdapter.shared.postRaw(Self.registerPath, Data("{}".utf8), requiresAuth: true)

        let request = try onlyRequest()
        XCTAssertEqual(request.httpMethod, "POST")
        XCTAssertEqual(request.url?.absoluteString, Self.baseURL + Self.registerPath)
        XCTAssertEqual(request.value(forHTTPHeaderField: "apikey"), Self.apiKey)
        XCTAssertEqual(request.value(forHTTPHeaderField: "Authorization"), "Bearer jwt-token")
    }

    func testNothingThatNeedsAnAccountIsSentWithoutAToken() async throws {
        await HTTPClientAdapter.shared.configure(baseURL: Self.baseURL, apiKey: Self.apiKey)

        do {
            _ = try await HTTPClientAdapter.shared.post(Self.telemetryPath, json: "{}", requiresAuth: true)
            XCTFail("sent without a token")
        } catch {
            XCTAssertEqual((error as? SDKException)?.code, .unauthorized)
            XCTAssertEqual((error as? SDKException)?.category, .auth)
        }
        XCTAssertTrue(sent.withLock { $0.isEmpty })
    }

    func testAHeldTokenIsUsedWhenThereIsNoCurrentOne() async throws {
        await HTTPClientAdapter.shared.configure(baseURL: Self.baseURL, apiKey: Self.apiKey)

        _ = try await HTTPClientAdapter.shared.post(
            Self.telemetryPath, json: "{}", requiresAuth: true, heldToken: "held-token"
        )

        XCTAssertEqual(try onlyRequest().value(forHTTPHeaderField: "Authorization"), "Bearer held-token")
    }

    func testAnAnonymousBatchCarriesNoHeldToken() async throws {
        await HTTPClientAdapter.shared.configure(baseURL: Self.baseURL, apiKey: "")

        _ = try await HTTPClientAdapter.shared.post(
            Self.telemetryPath, json: "{}", requiresAuth: false, heldToken: "held-token"
        )

        XCTAssertNil(try onlyRequest().value(forHTTPHeaderField: "Authorization"))
    }

    func testARepeatedShutdownKeepsTheHeldToken() async {
        for token in ["held-token", nil, ""] {
            CppBridge.Telemetry.holdToken(token)
            XCTAssertEqual(CppBridge.Telemetry.tokenHeldByShutdown, "held-token")
        }

        await CppBridge.Telemetry.shutdown()

        XCTAssertNil(CppBridge.Telemetry.tokenHeldByShutdown)
    }

    func testACurrentTokenReplacesTheHeldOne() async throws {
        await signIn(with: "jwt-token", lifetime: 3600)
        defer { rac_state_shutdown() }

        _ = try await HTTPClientAdapter.shared.post(
            Self.telemetryPath, json: "{}", requiresAuth: true, heldToken: "held-token"
        )

        XCTAssertEqual(try onlyRequest().value(forHTTPHeaderField: "Authorization"), "Bearer jwt-token")
    }

    /// A renewal can register the device, and that request goes through the adapter too.
    func testATokenRenewalLeavesTheAdapterFree() async throws {
        await signIn(with: "old-token", lifetime: 1)
        defer { rac_state_shutdown() }

        let sent = self.sent
        let renewing = expectation(description: "the renewal is sent")
        let adapterAnswered = DispatchSemaphore(value: 0)
        let wasFree = OSAllocatedUnfairLock(initialState: false)
        StubURLProtocol.responder = { request in
            guard request.url?.path.hasSuffix("/auth/sdk/refresh") == true else {
                sent.withLock { $0.append(request) }
                return StubResponse(statusCode: 200, headers: [:], body: Data("{}".utf8))
            }
            renewing.fulfill()
            let free = adapterAnswered.wait(timeout: .now() + 5) == .success
            wasFree.withLock { $0 = free }
            return StubResponse(statusCode: 200, headers: [:], body: Data(Self.tokenAnswer("new-token", lifetime: 3600).utf8))
        }

        async let posted = HTTPClientAdapter.shared.post(Self.telemetryPath, json: "{}", requiresAuth: true)
        await fulfillment(of: [renewing], timeout: 5)
        _ = await HTTPClientAdapter.shared.isConfigured
        adapterAnswered.signal()
        _ = try await posted

        XCTAssertTrue(wasFree.withLock { $0 })
        XCTAssertEqual(try onlyRequest().value(forHTTPHeaderField: "Authorization"), "Bearer new-token")
    }

    /// Such a token is due again as soon as it arrives.
    func testARenewedTokenIsUsedWhenItLivesForLessThanAMinute() async throws {
        await signIn(with: "old-token", lifetime: 1)
        defer { rac_state_shutdown() }
        let sent = self.sent
        StubURLProtocol.responder = { request in
            guard request.url?.path.hasSuffix("/auth/sdk/refresh") == true else {
                sent.withLock { $0.append(request) }
                return StubResponse(statusCode: 200, headers: [:], body: Data("{}".utf8))
            }
            let answer = Self.tokenAnswer("short-token", lifetime: 30)
            return StubResponse(statusCode: 200, headers: [:], body: Data(answer.utf8))
        }

        _ = try await HTTPClientAdapter.shared.post(Self.telemetryPath, json: "{}", requiresAuth: true)

        XCTAssertEqual(try onlyRequest().value(forHTTPHeaderField: "Authorization"), "Bearer short-token")
    }

    /// The API key that is kept must not bring the account back.
    func testASignOutDuringTheRenewalStaysOne() async throws {
        await signIn(with: "old-token", lifetime: 1)
        defer { rac_state_shutdown() }
        let sent = self.sent
        StubURLProtocol.responder = { request in
            sent.withLock { $0.append(request) }
            _ = rac_auth_clear()
            return StubResponse(statusCode: 200, headers: [:], body: Data(Self.tokenAnswer("new-token", lifetime: 3600).utf8))
        }

        for _ in 1...2 {
            do {
                _ = try await HTTPClientAdapter.shared.post(Self.telemetryPath, json: "{}", requiresAuth: true)
                XCTFail("a request was sent without an account")
            } catch let error as SDKException {
                XCTAssertEqual(error.code, .unauthorized)
            }
        }
        XCTAssertEqual(try onlyRequest().url?.path, "/api/v1/auth/sdk/refresh")
    }

    func testNoKeyAndNoURLMeansKeylessDevelopment() throws {
        for blank in [nil, "", " \n"] {
            let params = try RunAnywhere.resolveInitParams(apiKey: blank, baseUrl: blank, environment: .production)

            XCTAssertEqual(params.environment, .development)
            XCTAssertEqual(params.apiKey, "")
        }
    }

    func testAnExplicitDevelopmentURLIsKept() throws {
        let params = try RunAnywhere.resolveInitParams(
            apiKey: nil,
            baseUrl: "http://192.168.1.20:8000",
            environment: .development
        )

        XCTAssertEqual(params.environment, .development)
        XCTAssertEqual(params.baseURL.absoluteString, "http://192.168.1.20:8000")
    }

    private static func tokenAnswer(_ token: String, lifetime: Int) -> String {
        """
        {"access_token":"\(token)","refresh_token":"refresh","device_id":"device",\
        "organization_id":"org","token_type":"bearer","expires_in":\(lifetime)}
        """
    }

    private func signIn(with token: String, lifetime: Int) async {
        XCTAssertEqual(rac_state_initialize(RAC_ENV_PRODUCTION, Self.apiKey, Self.baseURL, "device"), RAC_SUCCESS)
        XCTAssertEqual(rac_auth_handle_authenticate_response(Self.tokenAnswer(token, lifetime: lifetime)), 0)
        await HTTPClientAdapter.shared.configure(baseURL: Self.baseURL, apiKey: Self.apiKey)
    }

    private func onlyRequest() throws -> URLRequest {
        let requests = sent.withLock { $0 }
        XCTAssertEqual(requests.count, 1)
        return try XCTUnwrap(requests.first)
    }
}

//
//  URLSessionHttpTransport.swift
//  RunAnywhere SDK
//
//  Swift URLSession-backed adapter for the cross-SDK HTTP transport
//  vtable (`rac_http_transport_*`). Registering this adapter routes
//  every `rac_http_request_*` call through Apple's URLSession stack —
//  so iOS/macOS consumers inherit the system trust store, configured
//  proxies, HTTP/2, and App Transport Security for free instead of
//  going through the bundled libcurl.
//
//  The adapter fills `rac_http_response_t` with heap-allocated buffers
//  (malloc + strdup) matching the libcurl default so the C core can
//  free them uniformly via `rac_http_response_free` / `rac_free`.
//

import CRACommons
import Foundation
import os

// MARK: - Adapter

/// URLSession-backed HTTP transport adapter.
///
/// Registers a static `rac_http_transport_ops_t` vtable with the C core
/// so every `rac_http_request_send` / `_stream` / `_resume` call is
/// serviced by `URLSession` on iOS/macOS/tvOS/watchOS. Safe to call
/// `register()` multiple times — subsequent calls are no-ops.
public enum URLSessionHttpTransport {

    private static let logger = SDKLogger(category: "URLSessionHttpTransport")

    /// Registration state guard. `OSAllocatedUnfairLock` is used instead
    /// of `NSLock` per project rules.
    private static let registrationState =
        OSAllocatedUnfairLock<Bool>(initialState: false)

    /// Shared URLSession backing all `request_send` calls. `timeoutIntervalForRequest`
    /// is set to a generous 60 s default; per-request timeouts from
    /// `rac_http_request_t.timeout_ms` override this when > 0.
    ///
    /// `urlCache = nil` because the commons layer owns its own caching
    /// strategy (cache keys land in the model registry, not in URL
    /// responses).
    fileprivate static let sharedSession: URLSession = { // swiftlint:disable:this strict_fileprivate
        let config = URLSessionConfiguration.default
        config.timeoutIntervalForRequest = TimeInterval(RADefaults.Network.requestTimeoutMs) / 1000.0
        config.timeoutIntervalForResource = TimeInterval(RADefaults.Network.resourceTimeoutMs) / 1000.0
        config.urlCache = nil
        config.requestCachePolicy = .reloadIgnoringLocalAndRemoteCacheData
        config.httpAdditionalHeaders = nil
        config.waitsForConnectivity = false
        return URLSession(
            configuration: config,
            delegate: RedirectSanitizingDelegate(),
            delegateQueue: nil
        )
    }()

    /// Internal buffered-session override used by the URLSession transport
    /// contract tests. Production callers always leave this nil and use
    /// ``sharedSession``.
    fileprivate static let bufferedSessionOverrideForTesting = // swiftlint:disable:this strict_fileprivate
        OSAllocatedUnfairLock<URLSession?>(initialState: nil)

    /// Caller-provided override for the streaming session. When non-nil,
    /// `request_stream` / `request_resume` use this session instead of
    /// building a per-call one. Hosts that want a `.background(...)`
    /// session (handled by their `AppDelegate`
    /// `handleEventsForBackgroundURLSession`) or custom retry/backoff
    /// plug it in here via ``register(streamingSession:)``.
    fileprivate static let streamingSessionOverride = // swiftlint:disable:this strict_fileprivate
        OSAllocatedUnfairLock<URLSession?>(initialState: nil)

    /// Streaming-task coordinator. One instance per streaming call;
    /// bridges `URLSessionDataDelegate` callbacks back to the C chunk
    /// callback. Keyed by `URLSessionTask.taskIdentifier`. Also used
    /// by ``cancelAllStreams()`` for explicit teardown.
    fileprivate static let streamRegistry = StreamRegistry() // swiftlint:disable:this strict_fileprivate

    /// Static vtable handed to `rac_http_transport_register`. It must
    /// outlive every registered request, so we store it as a mutable
    /// static rather than a stack value.
    ///
    /// NOTE: deliberately `nonisolated(unsafe)` — the struct is written
    /// exactly once in `register()` under `registrationState`, and the
    /// C core reads the function-pointer fields from arbitrary threads
    /// thereafter (pointer reads are atomic on all supported targets).
    nonisolated(unsafe) private static var ops = rac_http_transport_ops_t()

    // MARK: - Public entry point

    /// Install the URLSession adapter as the active HTTP transport.
    /// Idempotent — subsequent calls are no-ops.
    public static func register() {
        let alreadyRegistered = registrationState.withLock { registered -> Bool in
            if registered { return true }
            registered = true
            return false
        }
        guard !alreadyRegistered else {
            logger.debug("URLSession HTTP transport already registered (skipping)")
            return
        }

        ops.request_send = URLSessionHttpTransport.cRequestSend
        ops.request_stream = URLSessionHttpTransport.cRequestStream
        ops.request_resume = URLSessionHttpTransport.cRequestResume
        // `init` is a reserved Swift identifier — must be backticked.
        ops.`init` = nil
        ops.destroy = nil

        let result = rac_http_transport_register(&ops, nil)
        if result == RAC_SUCCESS {
            logger.info("URLSession HTTP transport registered")
        } else {
            // Roll back flag so register() can be retried
            registrationState.withLock { $0 = false }
            logger.error("Failed to register URLSession HTTP transport (rc=\(result))")
        }
    }

    /// Restore the default libcurl transport. Primarily useful in tests.
    public static func unregister() {
        let wasRegistered = registrationState.withLock { registered -> Bool in
            let previous = registered
            registered = false
            return previous
        }
        guard wasRegistered else { return }
        _ = rac_http_transport_register(nil, nil)
        cancelAllStreams()
        bufferedSessionOverrideForTesting.withLock { $0 = nil }
        streamingSessionOverride.withLock { $0 = nil }
        logger.info("URLSession HTTP transport unregistered")
    }

    /// Inject a buffered URLSession for hermetic transport contract tests.
    /// Internal-only; nil preserves the production ``sharedSession`` path.
    static func registerBufferedSessionForTesting(_ session: URLSession?) {
        bufferedSessionOverrideForTesting.withLock { $0 = session }
    }

    /// Install a custom `URLSession` for streaming downloads (model
    /// GGUFs, resume). Passing `nil` restores the built-in per-call
    /// session. Hosts that need a true iOS background session —
    /// `URLSessionConfiguration.background(withIdentifier:)` — should
    /// supply one here and wire `handleEventsForBackgroundURLSession`
    /// in their `AppDelegate`, since that hook can only live in the
    /// application layer.
    ///
    /// The override is consulted per call; there is no ownership
    /// transfer. Thread-safe.
    public static func register(streamingSession session: URLSession?) {
        streamingSessionOverride.withLock { $0 = session }
        if let session = session {
            let identifier = session.configuration.identifier ?? "<default-config>"
            logger.info("Streaming session override installed (config=\(identifier))")
        } else {
            logger.info("Streaming session override cleared")
        }
    }

    /// Cancel every in-flight streaming / resume task. Each pending
    /// chunk-callback returns to its caller with `RAC_ERROR_CANCELLED`
    /// (because `URLSessionTask.cancel()` surfaces as an
    /// `NSURLErrorCancelled` which ``RequestExecutor.mapTransportError``
    /// maps accordingly). Complements the per-callback
    /// `return RAC_FALSE` cancel contract — use this when the SDK is
    /// tearing down and there is no callback on the stack to signal.
    public static func cancelAllStreams() {
        streamRegistry.cancelAll()
    }
}

// MARK: - C callbacks

extension URLSessionHttpTransport {

    /// `request_send` vtable slot — blocking single-shot request.
    static let cRequestSend: @convention(c) (
        UnsafeMutableRawPointer?,
        UnsafePointer<rac_http_request_t>?,
        UnsafeMutablePointer<rac_http_response_t>?
    ) -> rac_result_t = { _, reqPtr, outRespPtr in
        guard let reqPtr = reqPtr, let outRespPtr = outRespPtr else {
            return RAC_ERROR_INVALID_ARGUMENT
        }
        return RequestExecutor.send(req: reqPtr.pointee, out: outRespPtr)
    }

    /// `request_stream` vtable slot — streams body via chunk callback.
    static let cRequestStream: @convention(c) (
        UnsafeMutableRawPointer?,
        UnsafePointer<rac_http_request_t>?,
        rac_http_body_chunk_fn?,
        UnsafeMutableRawPointer?,
        UnsafeMutablePointer<rac_http_response_t>?
    ) -> rac_result_t = { _, reqPtr, cb, cbUserData, outRespPtr in
        guard let reqPtr = reqPtr, let cb = cb, let outRespPtr = outRespPtr else {
            return RAC_ERROR_INVALID_ARGUMENT
        }
        return RequestExecutor.stream(
            req: reqPtr.pointee,
            chunkFn: cb,
            chunkUserData: cbUserData,
            out: outRespPtr,
            resumeFromByte: 0
        )
    }

    /// `request_resume` vtable slot — identical to `request_stream` but
    /// attaches a `Range: bytes=N-` header before dispatching.
    static let cRequestResume: @convention(c) (
        UnsafeMutableRawPointer?,
        UnsafePointer<rac_http_request_t>?,
        UInt64,
        rac_http_body_chunk_fn?,
        UnsafeMutableRawPointer?,
        UnsafeMutablePointer<rac_http_response_t>?
    ) -> rac_result_t = { _, reqPtr, resumeFromByte, cb, cbUserData, outRespPtr in
        guard let reqPtr = reqPtr, let cb = cb, let outRespPtr = outRespPtr else {
            return RAC_ERROR_INVALID_ARGUMENT
        }
        return RequestExecutor.stream(
            req: reqPtr.pointee,
            chunkFn: cb,
            chunkUserData: cbUserData,
            out: outRespPtr,
            resumeFromByte: resumeFromByte
        )
    }
}

// MARK: - Request snapshot

/// Caller-owned copy of a `rac_http_request_t`. The incoming C struct
/// is valid only for the lifetime of the adapter call, so we materialize
/// everything we need into Swift types up-front.
private struct RequestSnapshot {
    let method: String
    let url: URL
    let headers: [(name: String, value: String)]
    let body: Data?
    let timeoutMs: Int32
    let followRedirects: Bool

    init?(_ req: rac_http_request_t) {
        guard let methodPtr = req.method, let urlPtr = req.url else {
            return nil
        }
        let methodString = String(cString: methodPtr)
        let urlString = String(cString: urlPtr)
        guard let url = URL(string: urlString) else {
            return nil
        }

        var headerList: [(String, String)] = []
        if let headersPtr = req.headers, req.header_count > 0 {
            for index in 0..<req.header_count {
                let header = headersPtr[index]
                guard let namePtr = header.name, let valuePtr = header.value else { continue }
                headerList.append((String(cString: namePtr), String(cString: valuePtr)))
            }
        }

        var bodyData: Data?
        if let bytesPtr = req.body_bytes, req.body_len > 0 {
            bodyData = Data(bytes: bytesPtr, count: req.body_len)
        }

        self.method = methodString
        self.url = url
        self.headers = headerList
        self.body = bodyData
        self.timeoutMs = req.timeout_ms
        self.followRedirects = req.follow_redirects == RAC_TRUE
    }

    func makeURLRequest(additionalRangeFromByte: UInt64 = 0) -> URLRequest {
        var request = URLRequest(url: url)
        request.httpMethod = method
        for (name, value) in headers {
            request.setValue(value, forHTTPHeaderField: name)
        }
        if let body = body, !body.isEmpty {
            request.httpBody = body
        }
        if timeoutMs > 0 {
            request.timeoutInterval = TimeInterval(timeoutMs) / 1000.0
        }
        if additionalRangeFromByte > 0 {
            request.setValue("bytes=\(additionalRangeFromByte)-", forHTTPHeaderField: "Range")
        }
        return request
    }
}

// MARK: - Response allocation helpers

/// Fills `out_resp` with heap-allocated buffers that the C core can
/// release via `rac_http_response_free` / `rac_free`. All allocations
/// use `malloc` / `strdup` to match the libcurl default's ownership
/// contract.
private enum ResponseWriter {

    static func write(
        status: Int32,
        bodyBytes: Data?,
        headers: [(name: String, value: String)],
        redirectedURL: String?,
        elapsedMs: UInt64,
        into out: UnsafeMutablePointer<rac_http_response_t>
    ) {
        // Zero the struct first so any early-return path leaves a
        // well-defined state.
        out.pointee = rac_http_response_t()
        out.pointee.status = status
        out.pointee.elapsed_ms = elapsedMs

        // Body
        if let body = bodyBytes, !body.isEmpty {
            if let buffer = malloc(body.count) {
                let typed = buffer.assumingMemoryBound(to: UInt8.self)
                _ = body.copyBytes(to: UnsafeMutableBufferPointer(start: typed, count: body.count))
                out.pointee.body_bytes = typed
                out.pointee.body_len = body.count
            }
        }

        // Headers
        if !headers.isEmpty {
            let count = headers.count
            let byteCount = MemoryLayout<rac_http_header_kv_t>.stride * count
            if let buffer = malloc(byteCount) {
                let typed = buffer.assumingMemoryBound(to: rac_http_header_kv_t.self)
                for (index, header) in headers.enumerated() {
                    let namePtr = strdup(header.name)
                    let valuePtr = strdup(header.value)
                    typed[index] = rac_http_header_kv_t(
                        name: UnsafePointer(namePtr),
                        value: UnsafePointer(valuePtr)
                    )
                }
                out.pointee.headers = typed
                out.pointee.header_count = count
            }
        }

        // Redirected URL (only populated when different from the
        // request URL — matches libcurl semantics)
        if let redirected = redirectedURL {
            out.pointee.redirected_url = strdup(redirected)
        }
    }

    static func extractHeaders(from httpResponse: HTTPURLResponse) -> [(name: String, value: String)] {
        httpResponse.allHeaderFields.compactMap { key, value in
            guard let name = key as? String else { return nil }
            return (name, String(describing: value))
        }
    }
}

// MARK: - Redirect authorization policy

private enum RedirectAuthorizationPolicy {
    static func sanitizedRedirectRequest(
        for task: URLSessionTask,
        response: HTTPURLResponse,
        newRequest request: URLRequest
    ) -> URLRequest {
        let sourceHost = response.url?.host?.lowercased()
            ?? task.currentRequest?.url?.host?.lowercased()
            ?? task.originalRequest?.url?.host?.lowercased()
        let destinationHost = request.url?.host?.lowercased()

        guard
            let sourceHost,
            let destinationHost,
            sourceHost != destinationHost
        else {
            return request
        }

        var sanitized = request
        sanitized.setValue(nil, forHTTPHeaderField: "Authorization")
        return sanitized
    }
}

private final class RedirectSanitizingDelegate: NSObject, URLSessionTaskDelegate {
    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        completionHandler(
            RedirectAuthorizationPolicy.sanitizedRedirectRequest(
                for: task,
                response: response,
                newRequest: request
            )
        )
    }
}

/// Returns the 3xx itself, so credentials and bodies are never replayed to
/// wherever the redirect points.
private final class RedirectRefusingDelegate: NSObject, URLSessionTaskDelegate {
    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        completionHandler(nil)
    }
}

// MARK: - RequestExecutor

/// Sendable snapshot produced by URLSession before the waiting C adapter
/// resumes. Converting `URLResponse`/`Error` inside the callback keeps those
/// Foundation reference types from crossing the concurrency boundary.
private enum BufferedRequestResult: Sendable {
    case success(
        status: Int32,
        body: Data?,
        headers: [(name: String, value: String)],
        finalURL: String?
    )
    case failure(rac_result_t)
}

/// Core logic that turns a `RequestSnapshot` into a URLSession call,
/// blocks until completion, and writes the result back into the C
/// response struct. Two entry points: `send` (buffered body) and
/// `stream` (per-chunk callback).
private enum RequestExecutor { // swiftlint:disable:this unused_declaration

    static func send(
        req: rac_http_request_t,
        out: UnsafeMutablePointer<rac_http_response_t>
    ) -> rac_result_t {
        guard let snapshot = RequestSnapshot(req) else {
            return RAC_ERROR_INVALID_ARGUMENT
        }

        let urlRequest = snapshot.makeURLRequest()
        let startTime = DispatchTime.now()

        let semaphore = DispatchSemaphore(value: 0)
        let result = OSAllocatedUnfairLock<BufferedRequestResult>(
            initialState: .failure(RAC_ERROR_NETWORK_ERROR)
        )

        let session = URLSessionHttpTransport.bufferedSessionOverrideForTesting.withLock { $0 }
            ?? URLSessionHttpTransport.sharedSession
        let task = session.dataTask(with: urlRequest) { data, response, error in
            let snapshot: BufferedRequestResult
            if let error {
                snapshot = .failure(mapTransportError(error))
            } else if let response = response as? HTTPURLResponse {
                snapshot = .success(
                    status: Int32(response.statusCode),
                    body: data,
                    headers: ResponseWriter.extractHeaders(from: response),
                    finalURL: response.url?.absoluteString
                )
            } else {
                snapshot = .failure(RAC_ERROR_NETWORK_ERROR)
            }
            result.withLock { $0 = snapshot }
            semaphore.signal()
        }
        if !snapshot.followRedirects {
            task.delegate = RedirectRefusingDelegate()
        }
        task.resume()
        semaphore.wait()

        let elapsedMs = elapsedMilliseconds(since: startTime)
        let captured = result.withLock { $0 }
        guard case let .success(status, body, headers, finalURL) = captured else {
            if case let .failure(errorCode) = captured {
                return errorCode
            }
            return RAC_ERROR_NETWORK_ERROR
        }

        let redirected = (finalURL != nil && finalURL != snapshot.url.absoluteString)
            ? finalURL
            : nil

        ResponseWriter.write(
            status: status,
            bodyBytes: body,
            headers: headers,
            redirectedURL: redirected,
            elapsedMs: elapsedMs,
            into: out
        )
        return RAC_SUCCESS
    }

    static func stream(
        req: rac_http_request_t,
        chunkFn: @escaping rac_http_body_chunk_fn,
        chunkUserData: UnsafeMutableRawPointer?,
        out: UnsafeMutablePointer<rac_http_response_t>,
        resumeFromByte: UInt64
    ) -> rac_result_t {
        guard let snapshot = RequestSnapshot(req) else {
            return RAC_ERROR_INVALID_ARGUMENT
        }

        let urlRequest = snapshot.makeURLRequest(additionalRangeFromByte: resumeFromByte)
        let startTime = DispatchTime.now()

        let delegate = StreamDelegate(
            chunkFn: chunkFn,
            chunkUserData: chunkUserData,
            resumeFromByte: resumeFromByte,
            followRedirects: snapshot.followRedirects
        )

        // Prefer a host-provided streaming session (useful for apps
        // that need `.background(...)` or custom retry policy); fall
        // back to a per-call session tuned for multi-GB transfers.
        let override = URLSessionHttpTransport.streamingSessionOverride.withLock { $0 }
        let (session, ownsSession): (URLSession, Bool)
        if let override = override {
            session = override
            ownsSession = false
        } else {
            let config = URLSessionConfiguration.default
            config.timeoutIntervalForRequest = snapshot.timeoutMs > 0
                ? TimeInterval(snapshot.timeoutMs) / 1000.0
                : TimeInterval(RADefaults.Network.requestTimeoutMs) / 1000.0
            // Resource timeout covers the whole transfer; a 10 GB GGUF
            // over a slow cellular link can legitimately run for hours.
            config.timeoutIntervalForResource = TimeInterval(RADefaults.Network.streamingTimeoutMs) / 1000.0
            config.urlCache = nil
            config.requestCachePolicy = .reloadIgnoringLocalAndRemoteCacheData
            // Streaming downloads benefit from NSURLSession queuing a
            // retry when connectivity returns rather than failing fast.
            config.waitsForConnectivity = true
            session = URLSession(
                configuration: config,
                delegate: delegate,
                delegateQueue: nil
            )
            ownsSession = true
        }

        let task = session.dataTask(with: urlRequest)
        if !ownsSession {
            // Host-provided sessions carry their own delegate. Bind the
            // callbacks directly onto the task via the task-delegate
            // API introduced in iOS 15 / macOS 12.
            task.delegate = delegate
        }
        delegate.task = task
        URLSessionHttpTransport.streamRegistry.insert(taskId: task.taskIdentifier, delegate: delegate)

        task.resume()
        delegate.completion.wait()

        // Tear down per-call sessions so URLSession releases the
        // delegate reference and flushes pending sockets. Host-owned
        // sessions are left untouched.
        if ownsSession {
            session.finishTasksAndInvalidate()
        }
        URLSessionHttpTransport.streamRegistry.remove(taskId: task.taskIdentifier)

        let elapsedMs = elapsedMilliseconds(since: startTime)

        if delegate.cancelled {
            return RAC_ERROR_CANCELLED
        }

        if let error = delegate.error {
            return mapTransportError(error)
        }

        guard let httpResponse = delegate.response else {
            return RAC_ERROR_NETWORK_ERROR
        }

        var headers = ResponseWriter.extractHeaders(from: httpResponse)
        let finalURL = httpResponse.url?.absoluteString
        let redirected = (finalURL != nil && finalURL != snapshot.url.absoluteString)
            ? finalURL
            : nil

        // Range-honored disclosure: when the caller asked for a partial
        // (`resumeFromByte > 0`) but the server answered with 200 (full
        // file) instead of 206, the C++ download manager needs to know
        // so it can truncate the destination before replaying bytes.
        // libcurl surfaces this by reporting the HTTP status directly;
        // we mirror that and add an explicit marker header to save the
        // caller a second status-code check.
        if resumeFromByte > 0 {
            let honored = (httpResponse.statusCode == 206)
            headers.append((name: "X-RAC-Range-Honored", value: honored ? "true" : "false"))
        }

        // Streaming responses never populate body_bytes (per the
        // `rac_http_request_stream` contract).
        ResponseWriter.write(
            status: Int32(httpResponse.statusCode),
            bodyBytes: nil,
            headers: headers,
            redirectedURL: redirected,
            elapsedMs: elapsedMs,
            into: out
        )
        return RAC_SUCCESS
    }

    // MARK: - Helpers

    private static func elapsedMilliseconds(since start: DispatchTime) -> UInt64 {
        let deltaNanos = DispatchTime.now().uptimeNanoseconds &- start.uptimeNanoseconds
        return deltaNanos / 1_000_000
    }

    private static func mapTransportError(_ error: Error) -> rac_result_t {
        let nsError = error as NSError
        guard nsError.domain == NSURLErrorDomain else {
            return RAC_ERROR_NETWORK_ERROR
        }
        switch nsError.code {
        case NSURLErrorTimedOut:
            return RAC_ERROR_TIMEOUT
        case NSURLErrorCancelled:
            return RAC_ERROR_CANCELLED
        default:
            return RAC_ERROR_NETWORK_ERROR
        }
    }
}

// MARK: - Streaming infrastructure

/// Lightweight thread-safe map from task identifier → delegate. Used
/// only to keep a strong reference to the delegate while URLSession is
/// firing callbacks; lookups during teardown remove the entry.
/// `cancelAll` iterates all live streams and drives
/// `URLSessionTask.cancel()` — the authoritative cancel path that
/// doesn't require a chunk callback to be on the stack.
private final class StreamRegistry: @unchecked Sendable {
    private let lock = OSAllocatedUnfairLock<[Int: StreamDelegate]>(initialState: [:])

    func insert(taskId: Int, delegate: StreamDelegate) {
        lock.withLock { $0[taskId] = delegate }
    }

    func remove(taskId: Int) {
        lock.withLock { _ = $0.removeValue(forKey: taskId) }
    }

    func cancelAll() {
        // Snapshot under the lock, drive cancel() outside — the cancel
        // callback races back through didCompleteWithError on the
        // delegate queue and attempts to `remove(taskId:)`.
        let snapshot = lock.withLock { Array($0.values) }
        for delegate in snapshot {
            delegate.cancelled = true
            delegate.task?.cancel()
        }
    }
}

/// URLSession delegate that proxies `didReceive data` into the C chunk
/// callback and signals a `DispatchSemaphore` on completion so the
/// synchronous C call can return.
private final class StreamDelegate: NSObject, URLSessionDataDelegate, @unchecked Sendable {

    private let chunkFn: rac_http_body_chunk_fn
    private let chunkUserData: UnsafeMutableRawPointer?
    private let resumeFromByte: UInt64
    private let followRedirects: Bool
    let completion = DispatchSemaphore(value: 0)

    // Populated on the delegate queue; read on the caller thread after
    // `completion` is signalled — no explicit lock needed because the
    // semaphore establishes the happens-before edge.
    // Retained weakly-ish — URLSessionTask holds `self` as delegate in
    // the host-session path, so storing the task here would create a
    // cycle until teardown. We only use it for explicit cancel, which
    // tolerates a nil after completion.
    weak var task: URLSessionTask?
    var response: HTTPURLResponse?
    var totalBytesReceived: UInt64 = 0
    var contentLength: UInt64 = 0
    var cancelled: Bool = false
    var error: Error?

    init(
        chunkFn: @escaping rac_http_body_chunk_fn,
        chunkUserData: UnsafeMutableRawPointer?,
        resumeFromByte: UInt64,
        followRedirects: Bool
    ) {
        self.chunkFn = chunkFn
        self.chunkUserData = chunkUserData
        self.resumeFromByte = resumeFromByte
        self.followRedirects = followRedirects
    }

    func urlSession(
        _ session: URLSession,
        dataTask: URLSessionDataTask,
        didReceive response: URLResponse,
        completionHandler: @escaping (URLSession.ResponseDisposition) -> Void
    ) {
        if let httpResponse = response as? HTTPURLResponse {
            self.response = httpResponse
            if httpResponse.expectedContentLength > 0 {
                self.contentLength = UInt64(httpResponse.expectedContentLength)
            }
            // Resume accounting: when the server actually honored the
            // Range (206), `expectedContentLength` is only the *remaining*
            // bytes — add the resume offset so the chunk callback sees a
            // monotonic `total_written` that tracks absolute file
            // position. For 200 responses the server ignored the range
            // and is replaying the full file, so we leave the counter
            // at 0 (the caller will truncate).
            if httpResponse.statusCode == 206 && resumeFromByte > 0 {
                self.totalBytesReceived = resumeFromByte
                if self.contentLength > 0 {
                    self.contentLength &+= resumeFromByte
                }
            }
        }
        completionHandler(.allow)
    }

    func urlSession(
        _ session: URLSession,
        dataTask: URLSessionDataTask,
        didReceive data: Data
    ) {
        guard !cancelled else { return }

        let chunkFn = self.chunkFn
        let chunkUserData = self.chunkUserData
        // Pull outside closure so we can update totals after the call.
        var shouldContinue = true
        let written = data.withUnsafeBytes { (raw: UnsafeRawBufferPointer) -> UInt64 in
            guard let base = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else {
                return 0
            }
            self.totalBytesReceived &+= UInt64(data.count)
            let boolResult = chunkFn(
                base,
                data.count,
                self.totalBytesReceived,
                self.contentLength,
                chunkUserData
            )
            shouldContinue = (boolResult == RAC_TRUE)
            return self.totalBytesReceived
        }
        _ = written

        if !shouldContinue {
            cancelled = true
            dataTask.cancel()
        }
    }

    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest,
        completionHandler: @escaping (URLRequest?) -> Void
    ) {
        guard followRedirects else {
            completionHandler(nil)
            return
        }
        completionHandler(
            RedirectAuthorizationPolicy.sanitizedRedirectRequest(
                for: task,
                response: response,
                newRequest: request
            )
        )
    }

    func urlSession(
        _ session: URLSession,
        task: URLSessionTask,
        didCompleteWithError error: Error?
    ) {
        if let error = error {
            // `cancelled` was already set if we initiated the abort; in
            // that case the NSURLErrorCancelled is expected.
            if !cancelled {
                self.error = error
            }
        }
        completion.signal()
    }
}

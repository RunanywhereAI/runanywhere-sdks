//
//  HttpRedirectPolicy.swift
//  RunAnywhere SDK
//
//  What the URLSession transport does with a redirect: follow it without the
//  Authorization header when the host changes, or refuse it.
//

import Foundation

enum RedirectAuthorizationPolicy {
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

final class RedirectSanitizingDelegate: NSObject, URLSessionTaskDelegate {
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
final class RedirectRefusingDelegate: NSObject, URLSessionTaskDelegate {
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

//
//  CppBridge+OCR.swift
//  RunAnywhere SDK
//
//  Full-page OCR bridge over the canonical lifecycle proto ABI.
//

import CRACommons
import Foundation

private enum OCRLifecycleProtoABI {
    static let readPageName = "rac_ocr_read_page_lifecycle_proto"
    static let readPage = NativeProtoABI.load(readPageName, as: NativeProtoABI.ProtoRequest.self)
}

extension CppBridge {
    /// Stateless OCR namespace.
    ///
    /// Commons owns the loaded model through the canonical model lifecycle;
    /// Swift does not create or retain a second service handle. This keeps
    /// unload/reset behavior identical across every SDK consumer.
    public enum OCR {
        /// Read one packed RGB8, RGBA8, or BGRA8 page with the
        /// lifecycle-loaded OCR model.
        public static func readPage(
            _ request: RAOCRRequest
        ) async throws -> RAOCRResult {
            try await Task.detached(priority: .userInitiated) {
                try NativeProtoABI.invoke(
                    request,
                    symbol: OCRLifecycleProtoABI.readPage,
                    symbolName: OCRLifecycleProtoABI.readPageName,
                    responseType: RAOCRResult.self
                )
            }.value
        }
    }
}

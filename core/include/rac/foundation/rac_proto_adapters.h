/**
 * @file rac_proto_adapters.h
 * @brief RunAnywhere Commons - C ABI <-> Proto adapters.
 *
 * Field-by-field adapters between the legacy C ABI structs (rac_*_t) and the
 * canonical wire-format proto messages declared under idl/ (and generated to
 * src/generated/proto/<name>.pb.h). The C ABI structs are unchanged — these
 * adapters only move bytes back and forth.
 *
 * Compilation contract:
 *   - When the library is built with Protobuf available
 *     (RAC_HAVE_PROTOBUF defined by the root CMake when `protoc`'s C++ output
 *     under `src/generated/proto/` is linked), every adapter below is a real,
 *     symbol-emitting function.
 *   - When Protobuf is NOT available, these declarations are still visible
 *     (so headers compile), but the implementation TU is guarded by a single
 *     `#ifdef RAC_HAVE_PROTOBUF` block with no stubs. Callers MUST guard any
 *     calls with `#ifdef RAC_HAVE_PROTOBUF`, otherwise linking will fail.
 *
 * Conventions:
 *   - Return conventions: most `*_to_proto` / `*_from_proto` adapters return
 *     `bool` (true on success, false on failure such as a NULL pointer or
 *     allocation/conversion error). The `*_options_from_proto` adapters and
 *     `rac_vlm_image_from_proto` return `rac_result_t` (`RAC_SUCCESS` on
 *     success, negative error code on failure). Callers MUST check.
 *   - On failure, partial allocations are released and owned pointers in a
 *     non-NULL destination are left NULL, so calling a matching free helper
 *     is still safe when the destination's allocation matches what that helper
 *     expects (note that helpers such as `rac_lora_entry_free` also free the
 *     struct itself and must not be called on stack-allocated structs).
 *   - Adapters NEVER own memory in the destination object beyond what proto's
 *     own arena/string ownership rules dictate. C-side outputs must be
 *     pre-allocated by the caller; the adapter only copies fields.
 *   - For C-side `bytes` outputs (e.g. tts audio_data, diffusion image_data,
 *     vlm raw_rgb pixel buffer), `*_from_proto` allocates with rac_alloc and
 *     the caller is responsible for calling rac_free.
 *   - For C-side heap-allocated outputs (`rac_embedding_vector_from_proto`'s
 *     float buffer and `rac_vlm_options_from_proto`'s chat template via
 *     `rac_alloc`, or `rac_lora_entry_from_proto`'s `compatible_model_ids` via
 *     `calloc` + `rac_strdup` per entry), release them with the matching
 *     `*_free` helper (subject to the struct-allocation caveat above), or free
 *     all nested strings/fields before releasing the enclosing allocation.
 *   - Optional proto fields with sentinel-bearing C counterparts map as:
 *       proto unset / 0  -> C sentinel value (-1, 0, "" depending on field)
 *       proto set        -> C value
 *     Inverse direction maps the C sentinel back to proto unset.
 *
 * Drift table (see .cpp for inline notes per adapter):
 *   - TTS speed          : C struct has `rate`; proto `TTSOptions` names it
 *                          `speed`. Nonpositive values (including proto3 0)
 *                          retain the C default of `1.0`.
 *   - Diffusion seed     : Proto `seed` is `optional int64` (absent means
 *                          random); C struct uses `-1` as the random sentinel.
 *                          Adapter maps absent -> -1 and present -> literal
 *                          value (including 0).
 *   - VLM image          : C struct carries pointer + format enum; proto uses
 *                          oneof source (`file_path` / `raw_rgb` / `raw_rgba` /
 *                          `base64` / `data`). `raw_rgb` and `raw_rgba` (alpha
 *                          dropped) produce RGB pixels, `file_path` and
 *                          `base64` pass through without decoding, and
 *                          compressed `data` is rejected with
 *                          `RAC_ERROR_DECODING_ERROR` (must be decoded before
 *                          native dispatch).
 *   - Diffusion scheduler: C defines `RAC_DIFFUSION_SCHEDULER_DPM_PP_2M_SDE`,
 *                          but this adapter currently leaves proto
 *                          `DPMPP_2M_SDE` unmapped and falls back to
 *                          `RAC_DIFFUSION_SCHEDULER_DPM_PP_2M_KARRAS`,
 *                          matching `UNSPECIFIED`.
 *   - Errors             : C `rac_result_t` is a signed negative int (e.g.
 *                          -110 for MODEL_NOT_FOUND); proto ErrorCode enum
 *                          mirrors absolute magnitudes. Adapter: code =
 *                          abs(rac_result), c_abi_code = rac_result.
 *
 * Files:
 *   - core/include/rac/foundation/rac_proto_adapters.h (this file)
 *   - core/src/foundation/rac_proto_adapters.cpp
 */

#ifndef RAC_PROTO_ADAPTERS_H
#define RAC_PROTO_ADAPTERS_H

// Newer libc++ on macOS no longer transitively pulls <cstddef> into other
// headers. Several google/protobuf and absl headers reference ::ptrdiff_t
// without `std::` — we must include the C <stddef.h> (which defines the
// type in the global namespace) before any *.pb.h.
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#include <cstddef>
#include <cstdint>
#endif

#include "rac/core/rac_structured_error.h"
#include "rac/core/rac_types.h"
#include "rac/infrastructure/model_management/rac_lora_registry.h"
#include "rac/infrastructure/storage/rac_storage_analyzer.h"

// foundation/ MUST NOT depend on features/.
// The per-modality adapter declarations that previously lived in this
// header (and forced six features/ includes) now live alongside their
// C ABI type headers:
//   - rac/features/stt/rac_stt_proto_adapters.h
//   - rac/features/tts/rac_tts_proto_adapters.h
//   - rac/features/vad/rac_vad_proto_adapters.h
//   - rac/features/vlm/rac_vlm_proto_adapters.h
//   - rac/features/diffusion/rac_diffusion_proto_adapters.h
//   - rac/features/embeddings/rac_embeddings_proto_adapters.h
// This header retains only adapters for cross-cutting types (LoRA,
// Storage, Errors) whose C ABI types live in core/ or infrastructure/.

#ifdef __cplusplus

// Proto types are forward-declared here instead of included via
// the generated `*.pb.h` headers. This keeps `runanywhere::v1::*` symbols and
// the entire google::protobuf / absl transitive include set OUT of the public
// interface of rac_commons — L5 consumers (Swift CRACommons, Kotlin JNI, Web,
// Flutter, RN) include `rac_proto_adapters.h` indirectly and must not pull in
// protobuf. The `#include` of the generated headers now lives in
// rac_proto_adapters.cpp, which sees them via the PRIVATE include path
// configured in CMakeLists.txt.
//
// Forward declarations are sufficient because every adapter parameter is
// either a pointer-to-proto or a const-ref-to-proto. The only by-value uses
// are the two scoped enums `ErrorCode` / `ErrorCategory`, which we forward
// declare with their explicit `: int` underlying type so the compiler knows
// their size at the function-prototype site.

namespace runanywhere::v1 {

// LoRA
class LoraAdapterCatalogEntry;
class LoRAAdapterInfo;

// Storage
class DeviceStorageInfo;
class AppStorageInfo;
class ModelStorageMetrics;
class StorageInfo;
class StorageAvailability;

// Errors — these are scoped enums that some adapter functions accept /
// return by value; the explicit underlying type makes the forward
// declaration usable at the function-prototype site.
class SDKError;
enum ErrorCode : int;
enum ErrorCategory : int;

}  // namespace runanywhere::v1

namespace rac::foundation {

// ===========================================================================
// LoRA
// ===========================================================================

bool rac_lora_entry_to_proto(const rac_lora_entry_t* in,
                             ::runanywhere::v1::LoraAdapterCatalogEntry* out);
// On failure, releases any partial allocations and zeroes `out` (when non-NULL).
bool rac_lora_entry_from_proto(const ::runanywhere::v1::LoraAdapterCatalogEntry& in,
                               rac_lora_entry_t* out);

// ===========================================================================
// STORAGE
// ===========================================================================

bool rac_device_storage_to_proto(const rac_device_storage_t* in,
                                 ::runanywhere::v1::DeviceStorageInfo* out);
bool rac_device_storage_from_proto(const ::runanywhere::v1::DeviceStorageInfo& in,
                                   rac_device_storage_t* out);

bool rac_app_storage_to_proto(const rac_app_storage_t* in, ::runanywhere::v1::AppStorageInfo* out);
bool rac_app_storage_from_proto(const ::runanywhere::v1::AppStorageInfo& in,
                                rac_app_storage_t* out);

bool rac_model_storage_metrics_to_proto(const rac_model_storage_metrics_t* in,
                                        ::runanywhere::v1::ModelStorageMetrics* out);
bool rac_model_storage_metrics_from_proto(const ::runanywhere::v1::ModelStorageMetrics& in,
                                          rac_model_storage_metrics_t* out);

// ===========================================================================
// ERRORS
// ===========================================================================

// Convert C category enum to proto category. Folds modality categories
// (STT/TTS/LLM/...) into ERROR_CATEGORY_COMPONENT per the canonicalized
// 9-bucket scheme; transport / lifecycle map to their own bucket.
::runanywhere::v1::ErrorCategory rac_category_to_proto(rac_error_category_t category);
rac_error_category_t rac_proto_to_category(::runanywhere::v1::ErrorCategory category);

// Map a rac_result_t error code directly to the proto ErrorCategory bucket
// (the canonical 18 ranges in rac/core/rac_error_categories.def, through -999).
// Non-negative and unmapped codes -> UNSPECIFIED. Single source of truth for the mappers
// that previously lived (and drifted on out-of-range codes) in
// rac_error_proto.cpp and event_publisher.cpp.
::runanywhere::v1::ErrorCategory rac_result_to_proto_category(rac_result_t code);

// Populate a `SDKError` submessage in place from a rac_result_t error code:
// sets code/category/message/nested_message/c_abi_code/severity. This is the
// canonical result->SDKError mapping shared by result envelopes (which embed
// an `SDKError error` field) and by `rac_result_to_proto_error()` (which
// serializes it). No-op-safe: pass a non-negative `code` to build a
// default/"no error" SDKError.
void populate_sdk_error(::runanywhere::v1::SDKError* out, rac_result_t code);

}  // namespace rac::foundation

#endif  // __cplusplus

#endif  // RAC_PROTO_ADAPTERS_H

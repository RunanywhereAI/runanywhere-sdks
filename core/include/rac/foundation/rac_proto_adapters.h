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
 *   - The adapter implementations are compiled only when Protobuf is
 *     available (RAC_HAVE_PROTOBUF defined by the root CMake when `protoc`'s
 *     C++ output under `src/generated/proto/` is linked). Packaged consumers
 *     of a Protobuf-enabled kit inherit RAC_HAVE_PROTOBUF=1 from the exported
 *     package config. A kit built without Protobuf omits these definitions
 *     even though the exported config still defines the macro, so calls then
 *     fail to link. Source-tree/internal targets linking rac_commons do not
 *     inherit it at all (it is defined privately there) and must define it
 *     from RAC_PROTOBUF_RUNTIME_ENABLED themselves, as core/tests/CMakeLists.txt
 *     does.
 *   - Without Protobuf these declarations are still visible (so headers
 *     compile) but have no definitions — there are no stubs — so an unguarded
 *     call fails to link. Callers MUST guard usage with `#ifdef
 *     RAC_HAVE_PROTOBUF`.
 *
 * Conventions:
 *   - Return conventions: the field-by-field adapters return `bool` — true on
 *     success, false on failure (NULL pointer or otherwise unmappable input).
 *     The options adapters (`*_options_from_proto`) and
 *     `rac_vlm_image_from_proto` return `rac_result_t` so they can report a
 *     NULL destination or an allocation failure; whether malformed input is
 *     rejected or defaulted/copied is adapter-specific. The
 *     error-enum mappers return their enum directly and `populate_sdk_error`
 *     returns void. Callers MUST check every result.
 *   - Adapters NEVER own memory in the destination object beyond what proto's
 *     own arena/string ownership rules dictate. C-side outputs must be
 *     pre-allocated by the caller; the adapter only copies fields.
 *   - For C-side `bytes` outputs (e.g. tts audio_data, diffusion image_data,
 *     vlm raw_rgb pixel buffer), `*_from_proto` allocates with rac_alloc and
 *     the caller is responsible for calling rac_free.
 *   - For C-side repeated outputs (words, alternatives, phoneme_timestamps,
 *     vectors, retrieved_chunks, models), `*_from_proto` allocates an array
 *     with rac_alloc; the caller frees with the corresponding `*_free`
 *     function (or rac_free + per-element string free).
 *   - Optional proto fields with sentinel-bearing C counterparts map as:
 *       proto unset / 0  -> C sentinel value (-1, 0, "" depending on field)
 *       proto set        -> C value
 *     Inverse direction maps the C sentinel back to proto unset.
 *
 * Drift table (see .cpp for inline notes per adapter):
 *   - TTS speed/rate     : C struct has `rate`; proto names it `speed`.
 *                          Pure rename; a non-positive speed keeps the C
 *                          default.
 *   - Diffusion seed     : C uses -1 for "random"; proto `seed` is optional.
 *                          Absent maps to -1, a set value (including 0) is
 *                          kept verbatim.
 *   - VLM image          : C struct carries pointer + format enum; proto
 *                          `VLMImage` uses a source oneof. Adapter maps
 *                          file_path / raw_rgb / raw_rgba / base64 into
 *                          rac_vlm_image_t, drops the alpha channel from
 *                          raw_rgba to produce RGB at the same resolution, and
 *                          refuses `data` (containers must be decoded before
 *                          native dispatch).
 *   - Diffusion scheduler: proto enum maps to the C enum. C DPM_PP_2M_SDE
 *                          (=2) and proto DPMPP_2M_SDE are currently unmapped:
 *                          proto DPMPP_2M_SDE falls through to the default
 *                          DPMPP_2M_KARRAS, same as UNSPECIFIED.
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
// Zeroes `out` on failure (releasing any partial allocations). Its fields are
// left safe to free, but rac_lora_entry_free() also frees the entry struct
// itself, so it is safe only when the entry was heap-allocated compatibly with
// free() (stack outputs are supported).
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

/**
 * @file rac_engine_vtable.h
 * @brief Unified engine plugin vtable.
 *
 * A single vtable type replaces the per-domain `rac_llm_service_ops_t`,
 * `rac_stt_service_ops_t`, `rac_tts_service_ops_t`, … structs. Every engine
 * backend (llama.cpp, ONNX, sherpa, QHexRT, …)
 * populates one of these. Primitives the engine does NOT serve leave the
 * corresponding op-struct pointer NULL; the registry treats NULL as "engine
 * does not support this primitive" and returns `RAC_ERROR_CAPABILITY_UNSUPPORTED`.
 *
 * ABI contract:
 *   - `metadata.abi_version` MUST equal `RAC_PLUGIN_API_VERSION` at load time.
 *     Mismatch rejects the plugin with `RAC_ERROR_ABI_VERSION_MISMATCH`.
 *   - Primitive slot pointers (llm_ops, stt_ops, …) are stable; new primitives
 *     go into one of the reserved slots at the end of the struct (enforced
 *     by `RAC_PRIMITIVE_RESERVED_{11..18}` in `rac_primitive.h`).
 *   - `capability_check` is called once after ABI version validation but
 *     before the plugin is added to the registry; returning non-zero rejects
 *     the plugin without logging it as an error (e.g. for Metal-only engines
 *     on Linux).
 */

#ifndef RAC_PLUGIN_ENGINE_VTABLE_H
#define RAC_PLUGIN_ENGINE_VTABLE_H

#include <stddef.h>
#include <stdint.h>

#include "rac/core/rac_error.h"
#include "rac/core/rac_types.h"
#include "rac/plugin/rac_model_format_ids.h"
#include "rac/plugin/rac_primitive.h"

// NOLINTBEGIN(modernize-redundant-void-arg,modernize-use-nullptr)
#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 * Forward declarations of existing per-domain ops structs.
 *
 * We intentionally do NOT include the per-domain headers here — those pull
 * in heavy service types (`rac_llm_options_t`, `rac_stt_config_t`, …) and
 * would force every plugin TU to compile all of them. Plugin authors include
 * the specific per-domain header for the primitive they implement.
 * =========================================================================== */

struct rac_llm_service_ops;        /* rac/features/llm/rac_llm_service.h */
struct rac_stt_service_ops;        /* rac/features/stt/rac_stt_service.h */
struct rac_tts_service_ops;        /* rac/features/tts/rac_tts_service.h */
struct rac_vad_service_ops;        /* rac/features/vad/rac_vad_service.h */
struct rac_embeddings_service_ops; /* rac/features/embeddings/rac_embeddings_service.h */
struct rac_vlm_service_ops;        /* rac/features/vlm/rac_vlm_service.h */
struct rac_diffusion_service_ops;  /* rac/features/diffusion/rac_diffusion_service.h */
struct rac_diarization_service_ops; /* rac/features/diarization/rac_diarization_service.h */
struct rac_segmentation_service_ops; /* reserved for semantic segmentation service */
struct rac_rerank_service_ops;
struct rac_image_embedding_service_ops; /* rac/features/embeddings/rac_image_embedding_service.h */

/**
 * @brief Plugin metadata carried in every vtable.
 *
 * This is the ABI/routing projection of the canonical declarative manifest
 * (`rac_engine_manifest_t`). New engine entries should define a manifest and
 * populate this struct with `RAC_ENGINE_METADATA_FROM_MANIFEST(...)` instead
 * of maintaining a second hand-written metadata block.
 *
 * Layout note: bumped to ABI v2 — the previous
 * `reserved_0/_1` (8 bytes) were promoted into the routing-extension fields
 * below. See `RAC_PLUGIN_API_VERSION` in `rac_plugin_entry.h` for the version
 * policy.
 */
typedef struct rac_engine_metadata {
    /** Must equal RAC_PLUGIN_API_VERSION. Mismatch = plugin rejected. */
    uint32_t abi_version;

    /** Stable short name (e.g. "llamacpp", "onnx", "sherpa"). Used as
     * dedup key; registering a second plugin with the same name replaces the
     * first if-and-only-if the second's priority is >=.
     * MUST NOT be NULL. */
    const char* name;

    /** Human-readable display name for UI / logs ("llama.cpp 0.19", "ONNX
     * Runtime 1.19 CPU"). MAY be NULL. */
    const char* display_name;

    /** Semantic version string of the engine itself (not of the plugin
     * interface). MAY be NULL. */
    const char* engine_version;

    /** Priority — higher wins when multiple plugins serve the same primitive
     * for the same model. Defaults to 0 for hand-written registrations. */
    int32_t priority;

    /** Bitmask of `RAC_BACKEND_CAP_*` flags describing static engine
     * properties (supports streaming, supports LoRA, supports speculative
     * decoding, …). See rac_backend_caps.h. */
    uint64_t capability_flags;

    /* ─────── routing extension ─────── */

    /** L1 runtimes this engine can consume (CPU / Metal / CoreML / CUDA /
     *  QNN / NNAPI / WebGPU / …). Descriptive metadata only — the registry
     *  does NOT use this list for scoring. Plugin selection is plain priority
     *  order: the registry picks the highest-priority plugin per primitive
     *  (see `rac_plugin_find`). MAY be NULL when the plugin doesn't declare
     *  any runtimes. The pointer must reference plugin-owned .rodata; the
     *  registry does not copy.
     *
     *  Runtimes are registered as first-class entries via the runtime
     *  registry (`rac_runtime_register()`), independent of engine selection.
     *  Engines that don't wire to the runtime registry (e.g. llama.cpp today,
     *  which bundles its own Metal shaders) simply leave this field NULL. */
    const rac_runtime_id_t* runtimes;
    size_t runtimes_count;

    /** Model file formats this engine accepts (`RAC_MODEL_FORMAT_ID_*` values
     *  mirroring `runanywhere.v1.ModelFormat`). MAY be NULL. Frontends pass
     *  the proto enum value directly via `RouteRequest.format`. */
    const uint32_t* formats;
    size_t formats_count;
} rac_engine_metadata_t;

/**
 * @brief Unified engine plugin vtable.
 *
 * Slot groups are stable. NULL op-struct means "does not serve this primitive".
 */
typedef struct rac_engine_vtable {
    /* ─────────── Identity + lifecycle ─────────── */
    rac_engine_metadata_t metadata;

    /**
     * Called exactly once by the registry after ABI version validation and
     * before the plugin is added to the primitive tables. Return 0 to accept,
     * non-zero (`RAC_ERROR_CAPABILITY_UNSUPPORTED`) to reject silently (no
     * error log). Useful for engines gated on runtime checks (e.g. Metal-only
     * on Linux).
     * MAY be NULL → equivalent to always returning 0.
     */
    rac_result_t (*capability_check)(void);

    /**
     * Called by the registry on unload. Engines with background threads
     * should join them here. MAY be NULL.
     * It may also run after a load that never registered, and is skipped when the
     * same vtable is reloaded, so the plugin entry point must be idempotent.
     */
    void (*on_unload)(void);

    /* ─────────── Primitive slot groups (13 active) ─────────── */

    /** LLM text generation (`RAC_PRIMITIVE_GENERATE_TEXT`). */
    const struct rac_llm_service_ops* llm_ops;

    /** Speech-to-Text (`RAC_PRIMITIVE_TRANSCRIBE`). */
    const struct rac_stt_service_ops* stt_ops;

    /** Text-to-Speech (`RAC_PRIMITIVE_SYNTHESIZE`). */
    const struct rac_tts_service_ops* tts_ops;

    /** Voice Activity Detection (`RAC_PRIMITIVE_DETECT_VOICE`). */
    const struct rac_vad_service_ops* vad_ops;

    /** Text / multimodal embeddings (`RAC_PRIMITIVE_EMBED`). */
    const struct rac_embeddings_service_ops* embedding_ops;

    /** Vision-Language Model (`RAC_PRIMITIVE_VLM`). */
    const struct rac_vlm_service_ops* vlm_ops;

    /** Diffusion / image generation (`RAC_PRIMITIVE_DIFFUSION`). */
    const struct rac_diffusion_service_ops* diffusion_ops;

    /** Standalone speaker diarization (`RAC_PRIMITIVE_DIARIZE`). */
    const struct rac_diarization_service_ops* diarization_ops;

    /** Semantic image segmentation (`RAC_PRIMITIVE_SEGMENT`). */
    const struct rac_segmentation_service_ops* segmentation_ops;

    /** Cross-encoder relevance reranking (`RAC_PRIMITIVE_RERANK`). Promoted from
     *  reserved_slot_2 in ABI v8 — occupies the same binary offset, so the
     *  struct layout stayed stable across the promotion. */
    const struct rac_rerank_service_ops* rerank_ops;

    /** Image embedding (`RAC_PRIMITIVE_EMBED_IMAGE`). Promoted from reserved_slot_3 in ABI v10 —
     *  occupies the same binary offset, so the struct layout stayed stable across the promotion,
     *  exactly as rerank_ops did in v8. */
    const struct rac_image_embedding_service_ops* image_embedding_ops;

    /* ─────────── Reserved slot pool (4 reserved) ─────────── */
    /* ocr_ops and decision_ops were promoted from this pool. */
    /*
     * Keeps the struct layout binary-stable as new primitives land. Each
     * reserved slot is a `const void*` so the compiler can fill with NULL
     * without forcing plugin authors to type-cast. Promoting a reserved slot
     * to a real primitive requires:
     *   1. Changing its type to the new `const struct rac_<name>_service_ops*`.
     *   2. Renaming its field.
     *   3. Bumping RAC_PLUGIN_API_VERSION.
     * Old binaries will fail ABI version check and be rejected safely.
     */
    /** OCR (`RAC_PRIMITIVE_OCR`). Promoted from reserved_slot_4 in ABI v11 — same binary
     *  offset, so the 17-pointer tail is unchanged and only the ABI version gates it. */
    const struct rac_ocr_service_ops* ocr_ops;

    /** Joint decision scoring (`RAC_PRIMITIVE_DECIDE`). Promoted from reserved_slot_5 in
     *  ABI v13 — same binary offset, so the 17-pointer tail is unchanged. */
    const struct rac_decision_service_ops* decision_ops;
    const void* reserved_slot_6;
    const void* reserved_slot_7;
    const void* reserved_slot_8;
    const void* reserved_slot_9;
} rac_engine_vtable_t;

/* ===========================================================================
 * RAC_PRIMITIVE_TABLE — single source of truth for the primitive↔vtable-slot
 * mapping.
 *
 * One X(enum, vtable_field, name_string) row per LIVE routable primitive. The
 * four registry functions that MUST agree on this mapping —
 * `each_served_primitive`, `rac_engine_vtable_slot`, `rac_primitive_name`, and
 * `rac_engine_manifest_validate_vtable` (in rac_plugin_registry.cpp) — are all
 * GENERATED by expanding this table with a local `X` macro, so they cannot
 * drift out of sync.
 *
 * This is plain-C / ABI-safe: the table is only ever expanded inside ordinary
 * C switch/if bodies (no template metaprogramming) and expands to nothing in
 * the struct itself.
 *
 * Wire value 6 (the ORIGINAL rerank slot) stays retired — it has no vtable slot
 * and no table row. The revived reranking primitive uses wire value 11
 * (`RAC_PRIMITIVE_RERANK` / `rerank_ops`, promoted from reserved_slot_2 in ABI
 * v8); do not confuse the two.
 *
 * Adding a modality is now THREE edits (down from ~8 scattered sites):
 *   1. Add one X(...) row here (and the matching `const struct ..._ops*` slot
 *      promoted from a reserved slot in the struct above).
 *   2. Promote the corresponding `RAC_PRIMITIVE_RESERVED_*` enumerator in
 *      rac_primitive.h to the named primitive.
 *   3. Bump `RAC_PLUGIN_API_VERSION` in rac_plugin_entry.h (ABI change).
 * =========================================================================== */
#define RAC_PRIMITIVE_TABLE(X)                               \
    X(RAC_PRIMITIVE_GENERATE_TEXT, llm_ops, "generate_text") \
    X(RAC_PRIMITIVE_TRANSCRIBE, stt_ops, "transcribe")       \
    X(RAC_PRIMITIVE_SYNTHESIZE, tts_ops, "synthesize")       \
    X(RAC_PRIMITIVE_DETECT_VOICE, vad_ops, "detect_voice")   \
    X(RAC_PRIMITIVE_EMBED, embedding_ops, "embed")           \
    X(RAC_PRIMITIVE_VLM, vlm_ops, "vlm")                     \
    X(RAC_PRIMITIVE_DIFFUSION, diffusion_ops, "diffusion")   \
    X(RAC_PRIMITIVE_DIARIZE, diarization_ops, "diarize")     \
    X(RAC_PRIMITIVE_SEGMENT, segmentation_ops, "segment")    \
    X(RAC_PRIMITIVE_RERANK, rerank_ops, "rerank")           \
    X(RAC_PRIMITIVE_EMBED_IMAGE, image_embedding_ops, "embed_image") \
    X(RAC_PRIMITIVE_OCR, ocr_ops, "ocr") \
    X(RAC_PRIMITIVE_DECIDE, decision_ops, "decide")

/**
 * Lookup the per-primitive ops pointer inside a vtable at runtime, keyed by
 * `rac_primitive_t`. Returns NULL for primitives the engine does not serve,
 * or for primitives without a live slot. The returned pointer must be
 * cast to the primitive's per-domain ops struct type.
 */
const void* rac_engine_vtable_slot(const rac_engine_vtable_t* vt, rac_primitive_t primitive);

#ifdef __cplusplus
}
#endif
// NOLINTEND(modernize-redundant-void-arg,modernize-use-nullptr)

#endif /* RAC_PLUGIN_ENGINE_VTABLE_H */

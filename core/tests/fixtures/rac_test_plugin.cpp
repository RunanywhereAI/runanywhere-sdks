/**
 * @file rac_test_plugin.cpp
 * @brief Minimal test-fixture plugin used by loader tests.
 *
 * Compiled into shared libraries:
 *   - librunanywhere_test_plugin.so    (good ABI, accepted by registry)
 *   - librunanywhere_test_plugin_bad_abi.so  (forced ABI = v6, rejected by
 *     the v7 registry as proof of the version handshake)
 *   - librunanywhere_test_plugin_alias.so  (RAC_TEST_PLUGIN_ALIAS: entry
 *     symbol rac_plugin_entry_test_plugin_alias and metadata.name
 *     "test_plugin_alias_registry_key", so the registry key intentionally
 *     differs from the filename and entry symbol)
 *
 * Each entry symbol matches its library file-stem so the
 * `entry_symbol_from_path()` heuristic in `plugin_loader.cpp` resolves
 * correctly.
 *
 * The vtable points at NO real ops — `llm_ops` is set to a sentinel so
 * `rac_engine_vtable_slot()` returns non-NULL but no inference is ever
 * performed. The fixture exists purely to exercise the registration /
 * dedup / dlclose paths. `rac_test_plugin_set_hooks()` lets a test run code
 * inside entry() and on_unload.
 */

#include "rac/plugin/rac_engine_vtable.h"
#include "rac/plugin/rac_plugin_entry.h"

extern "C" {

/* Sentinel address to put in llm_ops so the vtable serves the
 * GENERATE_TEXT primitive without exercising any real LLM code. */
static const int k_test_plugin_sentinel = 0xCAFEBABE;

#ifndef RAC_TEST_PLUGIN_FORCE_BAD_ABI
#define RAC_TEST_PLUGIN_ABI_VERSION RAC_PLUGIN_API_VERSION
#else
/* Compile-time toggle to exercise rejection of the immediately preceding ABI. */
#define RAC_TEST_PLUGIN_ABI_VERSION 6u
#endif

#if defined(RAC_TEST_PLUGIN_ALIAS) && RAC_TEST_PLUGIN_ALIAS
#define RAC_TEST_PLUGIN_METADATA_NAME "test_plugin_alias_registry_key"
#else
#define RAC_TEST_PLUGIN_METADATA_NAME "test_plugin"
#endif

using rac_test_plugin_hook_fn = void (*)(void);
static rac_test_plugin_hook_fn g_entry_hook = nullptr;
static rac_test_plugin_hook_fn g_unload_hook = nullptr;

__attribute__((visibility("default"))) void
rac_test_plugin_set_hooks(rac_test_plugin_hook_fn on_entry, rac_test_plugin_hook_fn on_unload) {
    g_entry_hook = on_entry;
    g_unload_hook = on_unload;
}

static void test_plugin_on_unload(void) {
    if (g_unload_hook != nullptr) {
        g_unload_hook();
    }
}

static const rac_engine_vtable_t g_test_plugin_vtable = {
    /* metadata */ {
        .abi_version = RAC_TEST_PLUGIN_ABI_VERSION,
        .name = RAC_TEST_PLUGIN_METADATA_NAME,
        .display_name = "GAP 03 fixture",
        .engine_version = "0.0.0",
        .priority = 1,
        .capability_flags = 0,
        .runtimes = nullptr, /* fixture cares about routing-agnostic registration */
        .runtimes_count = 0,
        .formats = nullptr,
        .formats_count = 0,
    },
    /* capability_check */ nullptr,
    /* on_unload        */ test_plugin_on_unload,
    /* llm_ops          */
    reinterpret_cast<const struct rac_llm_service_ops*>(&k_test_plugin_sentinel),
    /* stt_ops          */ nullptr,
    /* tts_ops          */ nullptr,
    /* vad_ops          */ nullptr,
    /* embedding_ops    */ nullptr,
    /* vlm_ops          */ nullptr,
    /* diffusion_ops    */ nullptr,
    /* diarization_ops  */ nullptr,
    /* segmentation_ops */ nullptr,
    /* rerank_ops       */ nullptr,
    /* image_embedding_ops */ nullptr,
    /* ocr_ops          */ nullptr,
    /* decision_ops     */ nullptr,
    /* reserved_slot_6..9 */
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

static const rac_engine_vtable_t* test_plugin_entry_vtable(void) {
    if (g_entry_hook != nullptr) {
        g_entry_hook();
    }
    return &g_test_plugin_vtable;
}

/* Default visibility so dlsym can find this symbol. The entry symbol name
 * has to match the library file-stem so plugin_loader.cpp's
 * entry_symbol_from_path() resolves it — see the add_library() lines in
 * tests/CMakeLists.txt (OUTPUT_NAME runanywhere_test_plugin[_bad_abi|_alias]). */
#if defined(RAC_TEST_PLUGIN_ALIAS) && RAC_TEST_PLUGIN_ALIAS
__attribute__((visibility("default"))) RAC_PLUGIN_ENTRY_DEF(test_plugin_alias) {
    return test_plugin_entry_vtable();
}
#elif !defined(RAC_TEST_PLUGIN_FORCE_BAD_ABI)
__attribute__((visibility("default"))) RAC_PLUGIN_ENTRY_DEF(test_plugin) {
    return test_plugin_entry_vtable();
}
#else
__attribute__((visibility("default"))) RAC_PLUGIN_ENTRY_DEF(test_plugin_bad_abi) {
    return test_plugin_entry_vtable();
}
#endif

}  // extern "C"

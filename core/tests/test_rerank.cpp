/**
 * @file test_rerank.cpp
 * @brief Contract test for the revived reranking primitive (RAC_PRIMITIVE_RERANK).
 *
 * Backend-neutral: registers a small in-test fake rerank engine (no model file,
 * no llama.cpp) and asserts:
 *   - RAC_PLUGIN_API_VERSION == 12 and the primitive/vtable-slot wiring.
 *   - A registered rerank engine routes via rac_plugin_find(RAC_PRIMITIVE_RERANK)
 *     and rac_engine_vtable_slot() resolves rerank_ops.
 *   - Full RerankRequest → RerankResult proto round-trip through the component
 *     ABI, including score-descending ordering, ranks, original indices, and id
 *     echo.
 *   - Graceful failure on null args, missing model (not loaded), and a missing
 *     rerank backend (none registered).
 *   - A registered rerank model loads by id through rac_model_lifecycle_load_proto,
 *     fills the SDK_COMPONENT_RERANK snapshot that Swift and Kotlin read, ranks
 *     through a component loaded from that snapshot, and unloads.
 */

#include "model_types.pb.h"
#include "rag.pb.h"
#include "rerank.pb.h"
#include "sdk_events.pb.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/features/rag/rac_rag.h"
#include "rac/features/rerank/rac_rerank.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/plugin/rac_engine_vtable.h"
#include "rac/plugin/rac_plugin_entry.h"
#include "rac/plugin/rac_primitive.h"

namespace {

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

// ---- Fake rerank engine (scores each candidate by its text length) ----------

// Mirrors the real llamacpp reranker: create/initialize receive the resolved
// model PATH, and the backend echoes that path back as rac_rerank_result_t
// .model_id. This lets the round-trip below prove that commons reports the
// LOGICAL model id (not the on-device path) in the proto.
struct FakeRerankImpl {
    std::string load_path;
};

// Instances created and not yet destroyed, so a test can tell how many copies
// of the model are resident.
int g_fake_live = 0;

rac_result_t fake_create(const char* model_id, const char* /*config*/, void** out_impl) {
    if (!model_id || !out_impl) {
        return RAC_ERROR_NULL_POINTER;
    }
    *out_impl = new FakeRerankImpl{};
    ++g_fake_live;
    return RAC_SUCCESS;
}

rac_result_t fake_initialize(void* impl, const char* model_path) {
    if (!impl || !model_path) {
        return RAC_ERROR_NULL_POINTER;
    }
    // A path with this marker stands for a model file the engine refuses.
    if (std::strstr(model_path, "refused-by-engine") != nullptr) {
        return RAC_ERROR_MODEL_LOAD_FAILED;
    }
    static_cast<FakeRerankImpl*>(impl)->load_path = model_path;
    return RAC_SUCCESS;
}

rac_result_t fake_rerank(void* impl, const char* query, const rac_rerank_candidate_t* candidates,
                         size_t candidate_count, const rac_rerank_options_t* options,
                         rac_rerank_result_t* out_result) {
    if (!impl || !query || !out_result || (candidate_count > 0 && !candidates)) {
        return RAC_ERROR_NULL_POINTER;
    }
    *out_result = {};

    struct Scored {
        float score;
        uint32_t original_index;
        const char* id;
    };
    std::vector<Scored> scored;
    scored.reserve(candidate_count);
    for (size_t i = 0; i < candidate_count; ++i) {
        const char* text = candidates[i].text ? candidates[i].text : "";
        scored.push_back(
            Scored{static_cast<float>(std::strlen(text)), static_cast<uint32_t>(i), candidates[i].id});
    }
    // Stable sort by descending score (longer text = more "relevant").
    for (size_t i = 0; i + 1 < scored.size(); ++i) {
        for (size_t j = i + 1; j < scored.size(); ++j) {
            if (scored[j].score > scored[i].score) {
                std::swap(scored[i], scored[j]);
            }
        }
    }

    size_t emit = scored.size();
    const uint32_t top_n = options ? options->top_n : 0;
    if (top_n > 0 && static_cast<size_t>(top_n) < emit) {
        emit = top_n;
    }

    // Echo the resolved LOAD PATH (as the llamacpp reranker does), not a clean
    // logical id — commons must still surface the logical id in the proto.
    const auto* fake = static_cast<const FakeRerankImpl*>(impl);
    out_result->model_id =
        strdup(fake->load_path.empty() ? "fake-reranker" : fake->load_path.c_str());
    out_result->processing_time_ms = 1;
    if (emit == 0) {
        return RAC_SUCCESS;
    }
    out_result->items = static_cast<rac_rerank_scored_item_t*>(
        std::calloc(emit, sizeof(rac_rerank_scored_item_t)));
    if (!out_result->items) {
        rac_rerank_result_free(out_result);
        return RAC_ERROR_OUT_OF_MEMORY;
    }
    out_result->item_count = emit;
    for (size_t i = 0; i < emit; ++i) {
        out_result->items[i].score = scored[i].score;
        out_result->items[i].original_index = scored[i].original_index;
        out_result->items[i].rank = static_cast<uint32_t>(i);
        out_result->items[i].id = scored[i].id ? strdup(scored[i].id) : nullptr;
    }
    return RAC_SUCCESS;
}

rac_result_t fake_cleanup(void* /*impl*/) { return RAC_SUCCESS; }

void fake_destroy(void* impl) {
    --g_fake_live;
    delete static_cast<FakeRerankImpl*>(impl);
}

const rac_rerank_service_ops_t g_fake_rerank_ops = {
    /* initialize */ fake_initialize,
    /* rerank     */ fake_rerank,
    /* cleanup    */ fake_cleanup,
    /* destroy    */ fake_destroy,
    /* create     */ fake_create,
};

rac_engine_vtable_t make_fake_vtable() {
    rac_engine_vtable_t vt{};
    vt.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    vt.metadata.name = "fake_rerank";
    vt.metadata.display_name = "Fake Reranker";
    vt.metadata.engine_version = "0.0.0";
    vt.metadata.priority = 10;
    vt.rerank_ops = &g_fake_rerank_ops;
    return vt;
}

// RerankRequest.candidates (repeated RerankCandidate) was deleted in favor of
// a flat `repeated string documents`; each candidate's id is now derivable
// from its array position, so this helper takes plain document text.
std::string build_request(const std::string& query, const std::vector<std::string>& documents,
                          uint32_t top_n) {
    runanywhere::v1::RerankRequest request;
    request.set_query(query);
    for (const auto& text : documents) {
        request.add_documents(text);
    }
    if (top_n > 0) {
        request.mutable_options()->set_top_n(top_n);
    }
    return request.SerializeAsString();
}

bool take_proto(rac_proto_buffer_t* buffer, google::protobuf::MessageLite* out) {
    uint8_t* data = nullptr;
    size_t size = 0;
    if (rac_proto_buffer_take_data(buffer, &data, &size) != RAC_SUCCESS) {
        return false;
    }
    const bool parsed = out->ParseFromArray(data, static_cast<int>(size));
    std::free(data);
    return parsed;
}

runanywhere::v1::ComponentLifecycleSnapshot rerank_snapshot() {
    runanywhere::v1::ComponentLifecycleSnapshot snapshot;
    rac_proto_buffer_t out = {};
    rac_proto_buffer_init(&out);
    // An empty slot is still a successful query; only a failed query or parse fails.
    check(rac_component_lifecycle_snapshot_proto(
              static_cast<uint32_t>(runanywhere::v1::SDK_COMPONENT_RERANK), &out) == RAC_SUCCESS &&
              take_proto(&out, &snapshot),
          "the rerank snapshot query succeeds");
    rac_proto_buffer_free(&out);
    return snapshot;
}

bool load_by_id(rac_model_registry_handle_t registry, const char* model_id,
                runanywhere::v1::ModelLoadResult* out) {
    runanywhere::v1::ModelLoadRequest request;
    request.set_model_id(model_id);
    const std::string bytes = request.SerializeAsString();
    rac_proto_buffer_t buffer = {};
    rac_proto_buffer_init(&buffer);
    const rac_result_t rc = rac_model_lifecycle_load_proto(
        registry, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &buffer);
    const bool parsed = rc == RAC_SUCCESS && take_proto(&buffer, out);
    rac_proto_buffer_free(&buffer);
    return parsed;
}

// A rerank model goes through the same lifecycle load as every other modality:
// registered by id, loaded by id (the registry has to keep its category), and
// reported on the SDK_COMPONENT_RERANK snapshot. `RunAnywhere.rerank` in Swift
// and Kotlin reads that snapshot and loads its resolved path into a rerank
// component, so the test ranks two documents the same way.
void test_lifecycle_load() {
    rac_model_lifecycle_reset();

    const auto model_root =
        std::filesystem::temp_directory_path() /
        ("runanywhere-rerank-lifecycle-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code fs_error;
    std::filesystem::create_directories(model_root, fs_error);
    check(!fs_error, "rerank lifecycle fixture directory creates");
    const auto model_path = model_root / "reranker.gguf";
    std::ofstream(model_path, std::ios::binary).put('\0');

    rac_model_registry_handle_t registry = nullptr;
    check(rac_model_registry_create(&registry) == RAC_SUCCESS && registry != nullptr,
          "model registry creates");
    if (registry == nullptr) {
        std::filesystem::remove_all(model_root, fs_error);
        return;
    }

    runanywhere::v1::ModelInfo model;
    model.set_id("lifecycle.rerank");
    model.set_name("Lifecycle Reranker");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_RERANK);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_local_path(model_path.string());
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    model.set_is_available(true);
    const std::string model_bytes = model.SerializeAsString();
    check(rac_model_registry_register_proto(registry,
                                            reinterpret_cast<const uint8_t*>(model_bytes.data()),
                                            model_bytes.size()) == RAC_SUCCESS,
          "rerank model registers");

    {
        uint8_t* stored_bytes = nullptr;
        size_t stored_size = 0;
        runanywhere::v1::ModelInfo stored;
        check(rac_model_registry_get_proto(registry, "lifecycle.rerank", &stored_bytes,
                                           &stored_size) == RAC_SUCCESS &&
                  stored.ParseFromArray(stored_bytes, static_cast<int>(stored_size)) &&
                  stored.category() == runanywhere::v1::MODEL_CATEGORY_RERANK,
              "registry keeps the rerank category");
        rac_model_registry_proto_free(stored_bytes);
    }

    check(rerank_snapshot().model_id().empty(), "no rerank model in the snapshot before load");

    // Load by id alone, so the registry has to supply the category.
    const int live_before = g_fake_live;
    runanywhere::v1::ModelLoadResult load_result;
    check(load_by_id(registry, "lifecycle.rerank", &load_result),
          "lifecycle load returns a ModelLoadResult");
    check(!load_result.has_error() && load_result.model_id() == "lifecycle.rerank",
          "a registered rerank model loads through the lifecycle");
    if (load_result.has_error()) {
        std::fprintf(stderr, "  load error: %s\n", load_result.error().message().c_str());
    }
    check(load_result.category() == runanywhere::v1::MODEL_CATEGORY_RERANK,
          "the load result reports the rerank category");
    check(g_fake_live == live_before + 1, "the load creates one rerank instance");

    const runanywhere::v1::ComponentLifecycleSnapshot snapshot = rerank_snapshot();
    check(snapshot.state() == runanywhere::v1::COMPONENT_LIFECYCLE_STATE_READY,
          "the rerank snapshot is READY");
    check(snapshot.model_id() == "lifecycle.rerank", "the rerank snapshot names the model");
    check(snapshot.resolved_path() == model_path.string(),
          "the rerank snapshot carries the resolved model path");

    {
        runanywhere::v1::CurrentModelRequest current_request;
        current_request.set_category(runanywhere::v1::MODEL_CATEGORY_RERANK);
        const std::string current_bytes = current_request.SerializeAsString();
        rac_proto_buffer_t current_out = {};
        rac_proto_buffer_init(&current_out);
        runanywhere::v1::CurrentModelResult current;
        check(rac_model_lifecycle_current_model_proto(
                  reinterpret_cast<const uint8_t*>(current_bytes.data()), current_bytes.size(),
                  &current_out) == RAC_SUCCESS &&
                  take_proto(&current_out, &current) && current.found() &&
                  current.model_id() == "lifecycle.rerank",
              "the current model for the rerank category is the loaded one");
        rac_proto_buffer_free(&current_out);
    }

    // Unload by category frees the instance and clears the snapshot.
    {
        runanywhere::v1::ModelUnloadRequest unload_request;
        unload_request.set_category(runanywhere::v1::MODEL_CATEGORY_RERANK);
        const std::string unload_bytes = unload_request.SerializeAsString();
        rac_proto_buffer_t unload_out = {};
        rac_proto_buffer_init(&unload_out);
        runanywhere::v1::ModelUnloadResult unload_result;
        check(
            rac_model_lifecycle_unload_proto(reinterpret_cast<const uint8_t*>(unload_bytes.data()),
                                             unload_bytes.size(), &unload_out) == RAC_SUCCESS &&
                take_proto(&unload_out, &unload_result) && !unload_result.has_error() &&
                unload_result.unloaded_model_ids_size() == 1 &&
                unload_result.unloaded_model_ids(0) == "lifecycle.rerank",
            "unload by the rerank category unloads the model");
        rac_proto_buffer_free(&unload_out);
        check(g_fake_live == live_before, "unload destroys the rerank instance");
        check(rerank_snapshot().model_id().empty(), "the rerank snapshot is empty after unload");
    }

    // The SDK path: load, then rank with a component loaded from the snapshot.
    // The component takes over the rerank slot, so the lifecycle's instance is
    // freed and only one copy of the model stays resident.
    runanywhere::v1::ModelLoadResult reload_result;
    check(load_by_id(registry, "lifecycle.rerank", &reload_result) && !reload_result.has_error(),
          "the rerank model loads again after unload");
    const runanywhere::v1::ComponentLifecycleSnapshot loaded = rerank_snapshot();
    rac_handle_t component = nullptr;
    check(rac_rerank_component_create(&component) == RAC_SUCCESS && component != nullptr,
          "rerank component created for the snapshot");
    if (component != nullptr) {
        check(rac_rerank_component_load_model(component, loaded.resolved_path().c_str(),
                                              loaded.model_id().c_str(),
                                              loaded.model().name().c_str()) == RAC_SUCCESS,
              "the component loads the snapshot's model");
        check(g_fake_live == live_before + 1, "one rerank instance is resident, not two");
        const runanywhere::v1::ComponentLifecycleSnapshot held = rerank_snapshot();
        check(held.model_id() == "lifecycle.rerank",
              "the snapshot still names the model while the component holds it");
        check(held.model().id() == "lifecycle.rerank" &&
                  held.model().category() == runanywhere::v1::MODEL_CATEGORY_RERANK,
              "the snapshot keeps the registry model info while the component holds it");
        {
            runanywhere::v1::CurrentModelRequest current_request;
            current_request.set_category(runanywhere::v1::MODEL_CATEGORY_RERANK);
            const std::string current_bytes = current_request.SerializeAsString();
            rac_proto_buffer_t current_out = {};
            rac_proto_buffer_init(&current_out);
            runanywhere::v1::CurrentModelResult current;
            check(rac_model_lifecycle_current_model_proto(
                      reinterpret_cast<const uint8_t*>(current_bytes.data()), current_bytes.size(),
                      &current_out) == RAC_SUCCESS &&
                      take_proto(&current_out, &current) && current.found() &&
                      current.model_id() == "lifecycle.rerank" &&
                      current.model().id() == "lifecycle.rerank",
                  "the component's model is the current rerank model, with its model info");
            rac_proto_buffer_free(&current_out);
        }
        const std::string request_bytes =
            build_request("which is longer", {"short", "a longer passage"}, /*top_n=*/0);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        runanywhere::v1::RerankResult result;
        check(rac_rerank_component_rerank_proto(
                  component, reinterpret_cast<const uint8_t*>(request_bytes.data()),
                  request_bytes.size(), &out) == RAC_SUCCESS &&
                  take_proto(&out, &result),
              "the snapshot's model ranks documents");
        check(result.items_size() == 2 && result.items(0).index() == 1 &&
                  result.items(1).index() == 0,
              "the longer document ranks first");
        check(result.model_id() == "lifecycle.rerank", "the result names the lifecycle model");
        rac_proto_buffer_free(&out);

        // A different model in the same slot does not inherit the old one's info.
        const auto other_path = model_root / "other-reranker.gguf";
        std::ofstream(other_path, std::ios::binary).put('\0');
        check(rac_rerank_component_load_model(component, other_path.string().c_str(),
                                              "other.rerank", "other.rerank") == RAC_SUCCESS,
              "the component loads a different model");
        const runanywhere::v1::ComponentLifecycleSnapshot other = rerank_snapshot();
        check(other.model_id() == "other.rerank" && other.model().id().empty(),
              "a different model does not inherit the previous model info");
        rac_rerank_component_destroy(component);
        check(g_fake_live == live_before, "destroying the component frees the instance");
    }

    // A model the engine refuses: the failed load frees what it created and
    // leaves nothing READY in the slot.
    {
        const auto refused_path = model_root / "refused-by-engine.gguf";
        std::ofstream(refused_path, std::ios::binary).put('\0');
        runanywhere::v1::ModelInfo refused = model;
        refused.set_id("lifecycle.rerank.refused");
        refused.set_local_path(refused_path.string());
        const std::string refused_bytes = refused.SerializeAsString();
        check(rac_model_registry_register_proto(
                  registry, reinterpret_cast<const uint8_t*>(refused_bytes.data()),
                  refused_bytes.size()) == RAC_SUCCESS,
              "refused rerank model registers");
        runanywhere::v1::ModelLoadResult refused_result;
        check(load_by_id(registry, "lifecycle.rerank.refused", &refused_result) &&
                  refused_result.has_error(),
              "a rerank model the engine refuses fails to load");
        check(g_fake_live == live_before, "the failed load frees the instance it created");
        check(rerank_snapshot().state() != runanywhere::v1::COMPONENT_LIFECYCLE_STATE_READY,
              "the rerank snapshot is not READY after a failed load");
    }

    rac_model_lifecycle_reset();
    rac_model_registry_destroy(registry);
    std::filesystem::remove_all(model_root, fs_error);
}

}  // namespace

int main() {
    std::fprintf(stdout, "test_rerank\n");

    // (1) ABI + primitive naming.
    //
    // The version pin is deliberately exact rather than `>=`: it is a tripwire, and it fired
    // correctly when ABI v10 promoted reserved_slot_3 to image_embedding_ops. Bumping it is the
    // right response ONLY once the WIRE VALUE below has been re-verified — that is the assertion
    // that actually protects rerank, because a promotion which shifted wire 11 would reroute every
    // rerank call silently. v10 promoted a RESERVED slot and left rerank's offset and wire value
    // untouched (locked by test_engine_vtable.cpp's 17-pointer tail assertion).
    check(RAC_PLUGIN_API_VERSION == 14u, "RAC_PLUGIN_API_VERSION must be 14");
    check(std::strcmp(rac_primitive_name(RAC_PRIMITIVE_RERANK), "rerank") == 0,
          "rac_primitive_name(RAC_PRIMITIVE_RERANK) == \"rerank\"");
    check(static_cast<int>(RAC_PRIMITIVE_RERANK) == 11, "RAC_PRIMITIVE_RERANK wire value is 11");
    // The v10 addition, asserted here too so a future promotion cannot quietly take its number.
    check(std::strcmp(rac_primitive_name(RAC_PRIMITIVE_EMBED_IMAGE), "embed_image") == 0,
          "rac_primitive_name(RAC_PRIMITIVE_EMBED_IMAGE) == \"embed_image\"");
    check(static_cast<int>(RAC_PRIMITIVE_EMBED_IMAGE) == 12,
          "RAC_PRIMITIVE_EMBED_IMAGE wire value is 12");
    // The v11 addition (reserved_slot_4 -> ocr_ops), asserted for the same reason.
    check(std::strcmp(rac_primitive_name(RAC_PRIMITIVE_OCR), "ocr") == 0,
          "rac_primitive_name(RAC_PRIMITIVE_OCR) == \"ocr\"");
    check(static_cast<int>(RAC_PRIMITIVE_OCR) == 13, "RAC_PRIMITIVE_OCR wire value is 13");

    // (2) No backend registered yet → create fails gracefully, no route.
    check(rac_plugin_find(RAC_PRIMITIVE_RERANK) == nullptr,
          "no rerank plugin before registration");
    rac_handle_t no_engine = nullptr;
    check(rac_rerank_create("some-model", &no_engine) == RAC_ERROR_BACKEND_NOT_FOUND,
          "rac_rerank_create with no engine → BACKEND_NOT_FOUND");
    check(no_engine == nullptr, "no service handle produced without a backend");
    check(rac_rerank_create(nullptr, &no_engine) == RAC_ERROR_NULL_POINTER,
          "rac_rerank_create(nullptr) → NULL_POINTER");

    // (3) Register the fake engine and assert routing + slot resolution.
    static rac_engine_vtable_t fake_vt = make_fake_vtable();
    check(rac_plugin_register(&fake_vt) == RAC_SUCCESS, "fake rerank engine registers");
    const rac_engine_vtable_t* found = rac_plugin_find(RAC_PRIMITIVE_RERANK);
    check(found == &fake_vt, "rac_plugin_find(RAC_PRIMITIVE_RERANK) returns the fake engine");
    check(rac_engine_vtable_slot(&fake_vt, RAC_PRIMITIVE_RERANK) == fake_vt.rerank_ops,
          "rac_engine_vtable_slot resolves rerank_ops");

    // (4) Component lifecycle + proto round-trip against the fake backend.
    rac_handle_t component = nullptr;
    check(rac_rerank_component_create(&component) == RAC_SUCCESS && component != nullptr,
          "rerank component created");

    // Missing-model: reranking before a model is loaded fails gracefully.
    {
        const std::string request_bytes = build_request("q", {"alpha"}, /*top_n=*/0);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc != RAC_SUCCESS, "rerank before load → error (not loaded)");
        rac_proto_buffer_free(&out);
    }

    check(rac_rerank_component_load_model(component, "/tmp/fake-reranker", "fake-reranker",
                                          "Fake Reranker") == RAC_SUCCESS,
          "rerank component loads via the fake engine");
    check(rac_rerank_component_is_loaded(component) == RAC_TRUE, "component reports loaded");

    {
        // Text lengths: documents[0]="short"=5, documents[1]="a considerably longer
        // passage"=30, documents[2]="medium len"=10.
        const std::string request_bytes = build_request(
            "which is most relevant",
            {"short", "a considerably longer passage", "medium len"},
            /*top_n=*/0);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc == RAC_SUCCESS, "rerank_proto succeeds against a loaded model");

        uint8_t* data = nullptr;
        size_t size = 0;
        check(rac_proto_buffer_take_data(&out, &data, &size) == RAC_SUCCESS,
              "rerank result buffer holds serialized proto");
        runanywhere::v1::RerankResult result;
        check(result.ParseFromArray(data, static_cast<int>(size)), "RerankResult parses");
        check(result.items_size() == 3, "all three candidates returned, ranked");
        if (result.items_size() == 3) {
            // Expected descending order by score: documents[1] (30) > documents[2]
            // (10) > documents[0] (5). RerankScoredItem.id/.rank were both deleted
            // (id echoed the removed RerankCandidate.id; rank always equalled the
            // item's position in this already-sorted-descending array) -- position
            // in `items` is rank, and `index` is the only surviving identity field,
            // pointing back at the original documents[] position.
            check(result.items(0).index() == 1, "position 0 is documents[1] (longest)");
            check(result.items(1).index() == 2, "position 1 is documents[2]");
            check(result.items(2).index() == 0, "position 2 is documents[0] (shortest)");
            check(result.items(0).relevance_score() >= result.items(1).relevance_score() &&
                      result.items(1).relevance_score() >= result.items(2).relevance_score(),
                  "scores are monotonically non-increasing");
        }
        // The backend echoed the load path ("/tmp/fake-reranker"); commons must
        // report the LOGICAL model id ("fake-reranker"), never the device path.
        check(result.model_id() == "fake-reranker",
              "result carries the logical model id, not the backend-reported load path");
        std::free(data);
        rac_proto_buffer_free(&out);
    }

    // top_n truncation.
    {
        const std::string request_bytes = build_request(
            "q", {"short", "a considerably longer passage", "medium len"},
            /*top_n=*/2);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc == RAC_SUCCESS, "rerank_proto with top_n succeeds");
        uint8_t* data = nullptr;
        size_t size = 0;
        if (rac_proto_buffer_take_data(&out, &data, &size) == RAC_SUCCESS) {
            runanywhere::v1::RerankResult result;
            check(result.ParseFromArray(data, static_cast<int>(size)) && result.items_size() == 2,
                  "top_n=2 truncates to two items");
            std::free(data);
        }
        rac_proto_buffer_free(&out);
    }

    // Empty candidate list is a valid request: the component returns a
    // well-formed, empty result rather than an error.
    {
        const std::string request_bytes = build_request("q", {}, /*top_n=*/0);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc == RAC_SUCCESS, "rerank with zero candidates succeeds");
        uint8_t* data = nullptr;
        size_t size = 0;
        if (rac_proto_buffer_take_data(&out, &data, &size) == RAC_SUCCESS) {
            runanywhere::v1::RerankResult result;
            check(result.ParseFromArray(data, static_cast<int>(size)) && result.items_size() == 0,
                  "zero-candidate result carries no items");
            std::free(data);
        }
        rac_proto_buffer_free(&out);
    }

    // top_n larger than the candidate count clamps to all available candidates.
    {
        const std::string request_bytes =
            build_request("q", {"short", "longer text"}, /*top_n=*/9);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc == RAC_SUCCESS, "rerank with an oversized top_n succeeds");
        uint8_t* data = nullptr;
        size_t size = 0;
        if (rac_proto_buffer_take_data(&out, &data, &size) == RAC_SUCCESS) {
            runanywhere::v1::RerankResult result;
            check(result.ParseFromArray(data, static_cast<int>(size)) && result.items_size() == 2,
                  "top_n greater than the candidate count returns all candidates");
            std::free(data);
        }
        rac_proto_buffer_free(&out);
    }

    // A candidate with empty text is still ranked (scored by length 0) and kept
    // in the result, ordered below any longer candidate. documents[0]="" (empty),
    // documents[1]="meaningful passage" (full).
    {
        const std::string request_bytes =
            build_request("q", {"", "meaningful passage"}, /*top_n=*/0);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc == RAC_SUCCESS, "rerank with an empty-text candidate succeeds");
        uint8_t* data = nullptr;
        size_t size = 0;
        if (rac_proto_buffer_take_data(&out, &data, &size) == RAC_SUCCESS) {
            runanywhere::v1::RerankResult result;
            const bool shape =
                result.ParseFromArray(data, static_cast<int>(size)) && result.items_size() == 2;
            check(shape, "empty-text candidate is still returned, ranked");
            if (shape) {
                check(result.items(0).index() == 1 && result.items(1).index() == 0,
                      "empty-text candidate ranks below a longer candidate");
            }
            std::free(data);
        }
        rac_proto_buffer_free(&out);
    }

    // Invalid request (empty query) is rejected gracefully with an error buffer.
    {
        const std::string request_bytes = build_request("", {"alpha"}, 0);
        rac_proto_buffer_t out = {};
        rac_proto_buffer_init(&out);
        const rac_result_t rc = rac_rerank_component_rerank_proto(
            component, reinterpret_cast<const uint8_t*>(request_bytes.data()), request_bytes.size(),
            &out);
        check(rc != RAC_SUCCESS, "empty-query request rejected");
        rac_proto_buffer_free(&out);
    }

    rac_rerank_component_destroy(component);

    // (5) Standalone request/result proto round-trip (no backend involved).
    {
        const std::string request_bytes = build_request("hello", {"world"}, 5);
        runanywhere::v1::RerankRequest parsed;
        check(parsed.ParseFromString(request_bytes) && parsed.query() == "hello" &&
                  parsed.documents_size() == 1 && parsed.documents(0) == "world" &&
                  parsed.options().top_n() == 5,
              "RerankRequest proto round-trips");

        runanywhere::v1::RerankResult result;
        auto* item = result.add_items();
        item->set_relevance_score(1.5f);
        item->set_index(0);
        result.set_model_id("m");
        std::string result_bytes = result.SerializeAsString();
        runanywhere::v1::RerankResult reparsed;
        check(reparsed.ParseFromString(result_bytes) && reparsed.items_size() == 1 &&
                  reparsed.items(0).index() == 0 && reparsed.items(0).relevance_score() == 1.5f,
              "RerankResult proto round-trips");
    }

    // (6) Lifecycle load by model id, the way the platform SDKs reach rerank.
    test_lifecycle_load();

    rac_plugin_unregister("fake_rerank");
    check(rac_plugin_find(RAC_PRIMITIVE_RERANK) == nullptr,
          "rerank route removed after unregister");

    // NOTE: this target only covers the standalone rerank primitive/component via
    // the fake engine above; it intentionally does NOT link RAG (rac_rag_* symbols
    // are absent on RAG-disabled presets such as rcli-*-release), so it must not
    // reference rac_rag_session_create_proto here. RAG's session-create handling of
    // reranker_model_id — currently a fail-fast RAC_ERROR_NOT_IMPLEMENTED rejection
    // because the query-time cross-encoder path is not yet wired — is exercised by
    // test_rag_rerank.cpp (which links the RAG pipeline and asserts that rejection),
    // not here.

    if (g_failures == 0) {
        std::fprintf(stdout,
                     "  ok: rerank primitive wiring, routing, proto round-trip, graceful "
                     "failure, lifecycle load\n");
        return 0;
    }
    std::fprintf(stderr, "test_rerank: %d checks failed\n", g_failures);
    return 1;
}

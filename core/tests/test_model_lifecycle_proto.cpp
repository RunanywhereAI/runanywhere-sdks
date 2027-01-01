/**
 * @file test_model_lifecycle_proto.cpp
 * @brief Proto-byte model lifecycle ABI tests.
 */

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "rac/core/rac_core.h"
#include "rac/core/rac_error.h"
#include "rac/core/rac_model_lifecycle.h"
#include "rac/core/rac_platform_adapter.h"
#include "rac/features/llm/rac_llm_service.h"
#include "rac/features/vlm/rac_vlm_service.h"
#include "rac/foundation/rac_proto_buffer.h"
#include "rac/infrastructure/events/rac_sdk_event_stream.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"
#include "rac/plugin/rac_plugin_entry.h"

#if defined(RAC_HAVE_PROTOBUF)
#include "model_types.pb.h"
#include "sdk_events.pb.h"
#endif

namespace {

int test_count = 0;
int fail_count = 0;

#define CHECK(cond, label)                                                                       \
    do {                                                                                         \
        ++test_count;                                                                            \
        const bool check_result = static_cast<bool>(cond);                                       \
        if (check_result) {                                                                      \
            std::fprintf(stdout, "  ok:   %s\n", label);                                         \
        } else {                                                                                 \
            ++fail_count;                                                                        \
            std::fprintf(stderr, "  FAIL: %s (%s:%d) - %s\n", label, __FILE__, __LINE__, #cond); \
        }                                                                                        \
    } while (0)

#if defined(RAC_HAVE_PROTOBUF)

int g_create_count = 0;
int g_initialize_count = 0;
int g_cleanup_count = 0;
int g_destroy_count = 0;
std::string g_last_llm_engine;
std::string g_last_llm_config_json;

struct DummyLlm {
    std::string model_path;
    int32_t effective_context_length{2048};
    bool initialized{false};
};

struct DummyVlm {
    std::string create_model_path;
    std::string create_config_json;
    std::string initialize_model_path;
    std::string initialize_mmproj_path;
    bool initialized{false};
};

std::string g_vlm_create_model_path;
std::string g_vlm_create_config_json;
std::string g_vlm_initialize_model_path;
std::string g_vlm_initialize_mmproj_path;
int g_vlm_create_count = 0;
int g_vlm_initialize_count = 0;
int g_vlm_cleanup_count = 0;
int g_vlm_destroy_count = 0;

void lifecycle_test_log(rac_log_level_t, const char*, const char*, void*) {}

int64_t lifecycle_test_now_ms(void*) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

rac_bool_t lifecycle_test_file_exists(const char*, void*) {
    return RAC_TRUE;
}

rac_result_t lifecycle_test_file_read(const char*, void**, size_t*, void*) {
    return RAC_ERROR_FILE_NOT_FOUND;
}

rac_result_t lifecycle_test_file_write(const char*, const void*, size_t, void*) {
    return RAC_SUCCESS;
}

rac_result_t lifecycle_test_file_delete(const char*, void*) {
    return RAC_SUCCESS;
}

rac_result_t lifecycle_test_secure_get(const char*, char**, void*) {
    return RAC_ERROR_FILE_NOT_FOUND;
}

rac_result_t lifecycle_test_secure_set(const char*, const char*, void*) {
    return RAC_SUCCESS;
}

rac_result_t lifecycle_test_secure_delete(const char*, void*) {
    return RAC_SUCCESS;
}

rac_platform_adapter_t make_lifecycle_test_adapter() {
    rac_platform_adapter_t adapter{};
    adapter.abi_version = RAC_PLATFORM_ADAPTER_ABI_VERSION;
    adapter.struct_size = static_cast<uint32_t>(sizeof(rac_platform_adapter_t));
    adapter.file_exists = lifecycle_test_file_exists;
    adapter.file_read = lifecycle_test_file_read;
    adapter.file_write = lifecycle_test_file_write;
    adapter.file_delete = lifecycle_test_file_delete;
    adapter.secure_get = lifecycle_test_secure_get;
    adapter.secure_set = lifecycle_test_secure_set;
    adapter.secure_delete = lifecycle_test_secure_delete;
    adapter.log = lifecycle_test_log;
    adapter.now_ms = lifecycle_test_now_ms;
    return adapter;
}

rac_result_t dummy_llm_create(const char* model_id, const char* config_json, void** out_impl) {
    if (!model_id || !out_impl)
        return RAC_ERROR_NULL_POINTER;
    g_last_llm_config_json = config_json ? config_json : "";
    auto* impl = new DummyLlm();
    impl->model_path = model_id;
    int requested_context = 0;
    if (config_json &&
        std::sscanf(config_json, "{\"context_length\":%d}", &requested_context) == 1 &&
        requested_context > 0) {
        impl->effective_context_length = requested_context;
    }
    *out_impl = impl;
    ++g_create_count;
    return RAC_SUCCESS;
}

rac_result_t platform_llm_create(const char* model_id, const char* config_json, void** out_impl) {
    g_last_llm_engine = "platform";
    return dummy_llm_create(model_id, config_json, out_impl);
}

rac_result_t mlx_llm_create(const char* model_id, const char* config_json, void** out_impl) {
    g_last_llm_engine = "mlx";
    return dummy_llm_create(model_id, config_json, out_impl);
}

rac_result_t llamacpp_llm_create(const char* model_id, const char* config_json, void** out_impl) {
    g_last_llm_engine = "llamacpp";
    return dummy_llm_create(model_id, config_json, out_impl);
}

rac_result_t dummy_llm_initialize(void* impl, const char* model_path) {
    if (!impl || !model_path)
        return RAC_ERROR_NULL_POINTER;
    auto* dummy = static_cast<DummyLlm*>(impl);
    dummy->initialized = true;
    dummy->model_path = model_path;
    ++g_initialize_count;
    return RAC_SUCCESS;
}

rac_result_t dummy_llm_get_info(void* impl, rac_llm_info_t* info) {
    if (!impl || !info)
        return RAC_ERROR_NULL_POINTER;
    info->context_length = static_cast<DummyLlm*>(impl)->effective_context_length;
    return RAC_SUCCESS;
}

rac_result_t dummy_llm_cleanup(void*) {
    ++g_cleanup_count;
    return RAC_SUCCESS;
}

void dummy_llm_destroy(void* impl) {
    ++g_destroy_count;
    delete static_cast<DummyLlm*>(impl);
}

rac_result_t dummy_vlm_create(const char* model_id, const char* config_json, void** out_impl) {
    if (!model_id || !out_impl)
        return RAC_ERROR_NULL_POINTER;
    auto* impl = new DummyVlm();
    impl->create_model_path = model_id;
    impl->create_config_json = config_json ? config_json : "";
    g_vlm_create_model_path = impl->create_model_path;
    g_vlm_create_config_json = impl->create_config_json;
    *out_impl = impl;
    ++g_vlm_create_count;
    return RAC_SUCCESS;
}

rac_result_t dummy_vlm_initialize(void* impl, const char* model_path, const char* mmproj_path) {
    if (!impl || !model_path)
        return RAC_ERROR_NULL_POINTER;
    auto* dummy = static_cast<DummyVlm*>(impl);
    dummy->initialized = true;
    dummy->initialize_model_path = model_path;
    dummy->initialize_mmproj_path = mmproj_path ? mmproj_path : "";
    g_vlm_initialize_model_path = dummy->initialize_model_path;
    g_vlm_initialize_mmproj_path = dummy->initialize_mmproj_path;
    ++g_vlm_initialize_count;
    return RAC_SUCCESS;
}

rac_result_t dummy_vlm_cleanup(void*) {
    ++g_vlm_cleanup_count;
    return RAC_SUCCESS;
}

void dummy_vlm_destroy(void* impl) {
    ++g_vlm_destroy_count;
    delete static_cast<DummyVlm*>(impl);
}

bool serialize(const google::protobuf::MessageLite& message, std::vector<uint8_t>* out) {
    out->resize(message.ByteSizeLong());
    if (out->empty())
        return true;
    return message.SerializeToArray(out->data(), static_cast<int>(out->size()));
}

template <typename T>
bool parse_buffer(const rac_proto_buffer_t& buffer, T* out) {
    return buffer.status == RAC_SUCCESS &&
           out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
}

bool poll_sdk_event(runanywhere::v1::SDKEvent* out) {
    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    const rac_result_t rc = rac_sdk_event_poll(&buffer);
    if (rc != RAC_SUCCESS) {
        return false;
    }
    const bool ok = out->ParseFromArray(buffer.data, static_cast<int>(buffer.size));
    rac_proto_buffer_free(&buffer);
    return ok;
}

bool poll_component_event(runanywhere::v1::ComponentLifecycleState expected_state) {
    for (int i = 0; i < 16; ++i) {
        runanywhere::v1::SDKEvent event;
        if (!poll_sdk_event(&event))
            return false;
        if (event.has_component_lifecycle() &&
            event.component_lifecycle().current_state() == expected_state) {
            return true;
        }
    }
    return false;
}

runanywhere::v1::ModelInfo build_llm_model() {
    runanywhere::v1::ModelInfo model;
    model.set_id("lifecycle.llm");
    model.set_name("Lifecycle LLM");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    // Its own folder: for QHexRT the resolver scans the parent directory, which must not be /tmp.
    model.set_local_path("/tmp/runanywhere-lifecycle-test/model.gguf");
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);  // is_downloaded reserved; registry_status is the single downloaded-ness signal
    model.set_is_available(true);
    return model;
}

runanywhere::v1::ModelInfo build_llm_model_alt() {
    runanywhere::v1::ModelInfo model;
    model.set_id("lifecycle.llm.alt");
    model.set_name("Lifecycle LLM Alt");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_local_path("/tmp/runanywhere-lifecycle-test/model-alt.gguf");
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);  // is_downloaded reserved; registry_status is the single downloaded-ness signal
    model.set_is_available(true);
    return model;
}

runanywhere::v1::ModelInfo build_foundation_model() {
    runanywhere::v1::ModelInfo model;
    model.set_id("builtin://foundation-models");
    model.set_name("Apple Foundation Models");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_UNSPECIFIED);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_FOUNDATION_MODELS);
    model.set_local_path("builtin://foundation-models");
    model.set_built_in(true);
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);  // is_downloaded reserved; registry_status is the single downloaded-ness signal
    model.set_is_available(true);
    return model;
}

std::filesystem::path make_temp_dir(const char* prefix) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
                                (std::string(prefix) + "-" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

bool write_file(const std::filesystem::path& path, const std::string& contents) {
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open())
        return false;
    out << contents;
    return out.good();
}

runanywhere::v1::ModelInfo build_vlm_model(const std::filesystem::path& root) {
    runanywhere::v1::ModelInfo model;
    model.set_id("lifecycle.vlm");
    model.set_name("Lifecycle VLM");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_MULTIMODAL);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_local_path(root.string());
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);  // is_downloaded reserved; registry_status is the single downloaded-ness signal
    model.set_is_available(true);

    auto* primary = model.mutable_multi_file()->add_files();
    primary->set_filename("vision.gguf");
    primary->set_destination_path("vision.gguf");
    primary->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
    primary->set_role(runanywhere::v1::MODEL_FILE_ROLE_PRIMARY_MODEL);

    auto* projector = model.mutable_multi_file()->add_files();
    projector->set_filename("projector.gguf");
    projector->set_destination_path("projector.gguf");
    projector->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
    projector->set_role(runanywhere::v1::MODEL_FILE_ROLE_VISION_PROJECTOR);
    return model;
}

bool register_model(rac_model_registry_handle_t registry, const runanywhere::v1::ModelInfo& model) {
    std::vector<uint8_t> bytes;
    return serialize(model, &bytes) &&
           rac_model_registry_register_proto(registry, bytes.empty() ? nullptr : bytes.data(),
                                             bytes.size()) == RAC_SUCCESS;
}

rac_engine_vtable_t make_dummy_llm_vtable(rac_llm_service_ops_t* ops, const uint32_t* formats) {
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    v.metadata.name = "llamacpp";
    v.metadata.display_name = "dummy llama.cpp";
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = 100;
    v.metadata.formats = formats;
    v.metadata.formats_count = 1;
    v.llm_ops = ops;
    return v;
}

rac_engine_vtable_t make_named_llm_vtable(const char* name, int32_t priority,
                                          rac_llm_service_ops_t* ops) {
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    v.metadata.name = name;
    v.metadata.display_name = name;
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = priority;
    v.llm_ops = ops;
    return v;
}

rac_engine_vtable_t make_dummy_vlm_vtable(rac_vlm_service_ops_t* ops, const uint32_t* formats) {
    rac_engine_vtable_t v{};
    v.metadata.abi_version = RAC_PLUGIN_API_VERSION;
    // After the LLM/VLM plugin unification, llama.cpp publishes ONE vtable
    // named "llamacpp" with both llm_ops and vlm_ops slots filled. The
    // model-lifecycle code pins to "llamacpp" for RAC_FRAMEWORK_LLAMACPP, so
    // the test mock must register under the same name to be discoverable.
    v.metadata.name = "llamacpp";
    v.metadata.display_name = "dummy llama.cpp VLM";
    v.metadata.engine_version = "0.0.0";
    v.metadata.priority = 100;
    v.metadata.formats = formats;
    v.metadata.formats_count = 1;
    v.vlm_ops = ops;
    return v;
}

bool has_artifact_role(
    const google::protobuf::RepeatedPtrField<runanywhere::v1::ModelFileDescriptor>& artifacts,
    runanywhere::v1::ModelFileRole role, const std::string& path) {
    for (const auto& artifact : artifacts) {
        if (artifact.role() == role && artifact.local_path() == path) {
            return true;
        }
    }
    return false;
}

int test_parse_error(rac_model_registry_handle_t registry) {
    const uint8_t invalid[] = {0xff, 0xff, 0xff};
    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, invalid, sizeof(invalid), &out);
    CHECK(rc == RAC_ERROR_DECODING_ERROR, "invalid load request returns decoding error");
    CHECK(out.status == RAC_ERROR_DECODING_ERROR, "invalid load request marks buffer error");
    rac_proto_buffer_free(&out);
    return 0;
}

int test_model_missing(rac_model_registry_handle_t registry) {
    runanywhere::v1::ModelLoadRequest request;
    request.set_model_id("missing.model");
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "missing-model request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, bytes.data(), bytes.size(), &out);
    runanywhere::v1::ModelLoadResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "missing model returns parsable ModelLoadResult");
    CHECK(!result.has_error() == false, "missing model reports success=false");
    CHECK(result.error().message().find("not found") != std::string::npos,
          "missing model carries error message");
    rac_proto_buffer_free(&out);
    return 0;
}

int test_unsupported_route(rac_model_registry_handle_t registry) {
    CHECK(register_model(registry, build_llm_model()), "unsupported-route model registers");

    runanywhere::v1::ModelLoadRequest request;
    request.set_model_id("lifecycle.llm");
    request.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_ONNX);
    std::vector<uint8_t> bytes;
    CHECK(serialize(request, &bytes), "unsupported-route request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, bytes.data(), bytes.size(), &out);
    runanywhere::v1::ModelLoadResult result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &result),
          "unsupported route returns parsable ModelLoadResult");
    CHECK(!result.has_error() == false, "unsupported route reports success=false");
    // W1 removed the routing scorer: an unserviceable primitive now fails in
    // rac_plugin_find (no registered backend) rather than the old route scorer,
    // so the error names the missing backend instead of a "route".
    CHECK(result.error().message().find("backend") != std::string::npos,
          "unsupported route carries no-backend error");
    rac_proto_buffer_free(&out);
    rac_model_lifecycle_reset();
    return 0;
}

int test_success_current_snapshot_unload_events(rac_model_registry_handle_t registry) {
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();

    rac_llm_service_ops_t ops{};
    ops.create = dummy_llm_create;
    ops.initialize = dummy_llm_initialize;
    ops.cleanup = dummy_llm_cleanup;
    ops.destroy = dummy_llm_destroy;

    const uint32_t formats[] = {static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};
    auto vtable = make_dummy_llm_vtable(&ops, formats);
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "dummy lifecycle plugin registers");
    CHECK(register_model(registry, build_llm_model()), "load-success model registers");

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("lifecycle.llm");
    std::vector<uint8_t> load_bytes;
    CHECK(serialize(load, &load_bytes), "load request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult load_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result),
          "successful load returns parsable ModelLoadResult");
    CHECK(load_result.has_error() == false, "successful load reports success=true");
    CHECK(load_result.model_id() == "lifecycle.llm", "successful load preserves model id");
    CHECK(load_result.resolved_path() == "/tmp/runanywhere-lifecycle-test/model.gguf",
          "successful load resolves registry local path");
    CHECK(g_create_count == 1 && g_initialize_count == 1,
          "successful load calls backend create and initialize");
    rac_proto_buffer_free(&out);
    CHECK(poll_component_event(runanywhere::v1::COMPONENT_LIFECYCLE_STATE_READY),
          "successful load emits ready lifecycle event");

    runanywhere::v1::CurrentModelRequest current;
    std::vector<uint8_t> current_bytes;
    CHECK(serialize(current, &current_bytes), "empty current request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_current_model_proto(
        current_bytes.empty() ? nullptr : current_bytes.data(), current_bytes.size(), &out);
    runanywhere::v1::CurrentModelResult current_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &current_result),
          "current model returns parsable CurrentModelResult");
    CHECK(current_result.model_id() == "lifecycle.llm", "current model reports loaded id");
    CHECK(current_result.has_model(), "current model embeds ModelInfo");
    rac_proto_buffer_free(&out);

    rac_proto_buffer_init(&out);
    rc = rac_component_lifecycle_snapshot_proto(
        static_cast<uint32_t>(runanywhere::v1::SDK_COMPONENT_LLM), &out);
    runanywhere::v1::ComponentLifecycleSnapshot snapshot;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &snapshot),
          "snapshot returns parsable ComponentLifecycleSnapshot");
    CHECK(snapshot.state() == runanywhere::v1::COMPONENT_LIFECYCLE_STATE_READY,
          "snapshot reports ready state");
    CHECK(snapshot.model_id() == "lifecycle.llm", "snapshot reports loaded model id");
    rac_proto_buffer_free(&out);

    runanywhere::v1::ModelUnloadRequest unload;
    unload.set_model_id("lifecycle.llm");
    std::vector<uint8_t> unload_bytes;
    CHECK(serialize(unload, &unload_bytes), "unload request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_unload_proto(unload_bytes.data(), unload_bytes.size(), &out);
    runanywhere::v1::ModelUnloadResult unload_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &unload_result),
          "unload returns parsable ModelUnloadResult");
    CHECK(unload_result.has_error() == false, "unload reports success=true");
    CHECK(unload_result.unloaded_model_ids_size() == 1 &&
              unload_result.unloaded_model_ids(0) == "lifecycle.llm",
          "unload reports unloaded id");
    CHECK(g_cleanup_count == 1 && g_destroy_count == 1, "unload calls backend cleanup and destroy");
    rac_proto_buffer_free(&out);
    CHECK(poll_component_event(runanywhere::v1::COMPONENT_LIFECYCLE_STATE_NOT_LOADED),
          "unload emits not-loaded lifecycle event");

    rac_proto_buffer_init(&out);
    rc = rac_component_lifecycle_snapshot_proto(
        static_cast<uint32_t>(runanywhere::v1::SDK_COMPONENT_LLM), &out);
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &snapshot), "post-unload snapshot parses");
    CHECK(snapshot.state() == runanywhere::v1::COMPONENT_LIFECYCLE_STATE_NOT_LOADED,
          "post-unload snapshot reports not loaded");
    rac_proto_buffer_free(&out);

    rac_plugin_unregister("llamacpp");
    rac_model_lifecycle_reset();
    return 0;
}

int test_foundation_model_pins_platform_over_mlx(rac_model_registry_handle_t registry) {
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    g_last_llm_engine.clear();
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    (void)rac_plugin_unregister("platform");
    (void)rac_plugin_unregister("mlx");

    rac_llm_service_ops_t platform_ops{};
    platform_ops.create = platform_llm_create;
    platform_ops.initialize = dummy_llm_initialize;
    platform_ops.cleanup = dummy_llm_cleanup;
    platform_ops.destroy = dummy_llm_destroy;

    rac_llm_service_ops_t mlx_ops{};
    mlx_ops.create = mlx_llm_create;
    mlx_ops.initialize = dummy_llm_initialize;
    mlx_ops.cleanup = dummy_llm_cleanup;
    mlx_ops.destroy = dummy_llm_destroy;

    auto platform_vtable = make_named_llm_vtable("platform", 50, &platform_ops);
    auto mlx_vtable = make_named_llm_vtable("mlx", 120, &mlx_ops);
    CHECK(rac_plugin_register(&platform_vtable) == RAC_SUCCESS, "platform LLM plugin registers");
    CHECK(rac_plugin_register(&mlx_vtable) == RAC_SUCCESS, "higher-priority MLX plugin registers");
    CHECK(register_model(registry, build_foundation_model()), "Foundation Models entry registers");

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("builtin://foundation-models");
    std::vector<uint8_t> load_bytes;
    CHECK(serialize(load, &load_bytes), "Foundation Models load request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    const rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult load_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result),
          "Foundation Models load returns parsable ModelLoadResult");
    CHECK(load_result.has_error() == false, "Foundation Models load reports success=true");
    CHECK(g_last_llm_engine == "platform",
          "Foundation Models load pins platform instead of priority-selected MLX");
    CHECK(g_create_count == 1 && g_initialize_count == 1,
          "Foundation Models load creates exactly one backend impl");
    rac_proto_buffer_free(&out);

    runanywhere::v1::ModelUnloadRequest unload;
    unload.set_model_id("builtin://foundation-models");
    std::vector<uint8_t> unload_bytes;
    CHECK(serialize(unload, &unload_bytes), "Foundation Models unload request serializes");
    rac_proto_buffer_init(&out);
    const rac_result_t unload_rc =
        rac_model_lifecycle_unload_proto(unload_bytes.data(), unload_bytes.size(), &out);
    runanywhere::v1::ModelUnloadResult unload_result;
    CHECK(unload_rc == RAC_SUCCESS && parse_buffer(out, &unload_result),
          "Foundation Models unload returns parsable ModelUnloadResult");
    CHECK(unload_result.has_error() == false, "Foundation Models unload reports success=true");
    rac_proto_buffer_free(&out);

    rac_plugin_unregister("platform");
    rac_plugin_unregister("mlx");
    rac_model_lifecycle_reset();
    return 0;
}

int test_reused_model_reports_current_fallback_reason(rac_model_registry_handle_t registry) {
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    g_last_llm_engine.clear();
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    (void)rac_plugin_unregister("llamacpp");

    rac_llm_service_ops_t llama_ops{};
    llama_ops.create = llamacpp_llm_create;
    llama_ops.initialize = dummy_llm_initialize;
    llama_ops.cleanup = dummy_llm_cleanup;
    llama_ops.destroy = dummy_llm_destroy;
    auto llama_vtable = make_named_llm_vtable("llamacpp", 100, &llama_ops);
    CHECK(rac_plugin_register(&llama_vtable) == RAC_SUCCESS, "llama.cpp LLM plugin registers");

    runanywhere::v1::ModelInfo model = build_llm_model();
    model.set_id("lifecycle.fallback");
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_ONNX);
    CHECK(register_model(registry, model), "fallback model registers");

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("lifecycle.fallback");
    load.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_ONNX);
    load.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    std::vector<uint8_t> load_bytes;
    CHECK(serialize(load, &load_bytes), "fallback load request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult load_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "fallback model load succeeds");
    CHECK(g_last_llm_engine == "llamacpp", "fallback model load uses llama.cpp");
    CHECK(load_result.fallback_reason().find("INFERENCE_FRAMEWORK_ONNX") != std::string::npos,
          "initial load reports ONNX fallback");
    rac_proto_buffer_free(&out);

    load.clear_backend_preferences();
    load.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    CHECK(serialize(load, &load_bytes), "resident-engine request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "repeat load on resident engine succeeds");
    CHECK(load_result.fallback_reason().empty(),
          "repeat load on the resident engine clears fallback_reason");
    CHECK(load_result.requested_backend() == runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP,
          "repeat load reports the current requested_backend");
    CHECK(g_create_count == 1, "repeat load reuses the resident backend");
    rac_proto_buffer_free(&out);

    load.clear_framework();
    load.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    CHECK(serialize(load, &load_bytes), "preference-only request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "repeat load with only a preference succeeds");
    CHECK(load_result.fallback_reason().find("INFERENCE_FRAMEWORK_ONNX") != std::string::npos,
          "preference-only repeat load reports the catalog primary fallback");
    CHECK(load_result.fallback_reason().find("backend_preferences[0]") != std::string::npos,
          "preference-only repeat load names the matching preference");
    CHECK(load_result.requested_backend() == runanywhere::v1::INFERENCE_FRAMEWORK_ONNX,
          "preference-only repeat load reports the catalog requested_backend");
    rac_proto_buffer_free(&out);

    load.clear_backend_preferences();
    CHECK(serialize(load, &load_bytes), "no-backend request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "repeat load without a backend request succeeds");
    CHECK(load_result.fallback_reason().find("INFERENCE_FRAMEWORK_ONNX") != std::string::npos,
          "repeat load without a backend request reports the catalog framework fallback");
    CHECK(load_result.requested_backend() == runanywhere::v1::INFERENCE_FRAMEWORK_ONNX,
          "repeat load without a backend request preserves the catalog requested_backend");
    rac_proto_buffer_free(&out);

    load.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_UNSPECIFIED);
    load.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    CHECK(serialize(load, &load_bytes), "unspecified-framework request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "repeat load with unspecified framework succeeds");
    CHECK(load_result.fallback_reason().empty(),
          "unspecified framework with matching preference clears fallback_reason");
    rac_proto_buffer_free(&out);

    load.clear_backend_preferences();
    load.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_QHEXRT);
    CHECK(serialize(load, &load_bytes), "unmet-backend request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "repeat load with unmet backend succeeds");
    CHECK(load_result.fallback_reason().find("INFERENCE_FRAMEWORK_QHEXRT") != std::string::npos,
          "repeat load fallback_reason names the current requested framework");
    CHECK(load_result.fallback_reason().find("ONNX") == std::string::npos,
          "repeat load fallback_reason drops the earlier request's framework");
    rac_proto_buffer_free(&out);

    rac_llm_service_ops_t mlx_ops{};
    mlx_ops.create = mlx_llm_create;
    mlx_ops.initialize = dummy_llm_initialize;
    mlx_ops.cleanup = dummy_llm_cleanup;
    mlx_ops.destroy = dummy_llm_destroy;
    auto mlx_vtable = make_named_llm_vtable("mlx", 120, &mlx_ops);
    CHECK(rac_plugin_register(&mlx_vtable) == RAC_SUCCESS, "MLX LLM plugin registers");

    load.clear_backend_preferences();
    load.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_MLX);
    load.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    CHECK(serialize(load, &load_bytes), "registered-primary request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "repeat load with a registered primary succeeds");
    CHECK(load_result.fallback_reason().find("INFERENCE_FRAMEWORK_MLX") != std::string::npos,
          "registered-primary fallback_reason names the requested framework");
    CHECK(load_result.fallback_reason().find("backend_preferences[0]") != std::string::npos,
          "registered-primary fallback_reason names the matching preference");
    CHECK(load_result.fallback_reason().find("no registered engine") == std::string::npos,
          "registered-primary fallback_reason does not claim the primary is unregistered");
    rac_proto_buffer_free(&out);

    rac_plugin_unregister("mlx");
    rac_plugin_unregister("llamacpp");
    rac_model_lifecycle_reset();
    return 0;
}

// A repeat load has to report a fallback exactly when the first load did.
// UNSPECIFIED is not a framework any engine can match, so the first real
// preference is the primary choice in both paths.
int test_repeat_load_fallback_reason_matches_first_load(rac_model_registry_handle_t registry) {
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    g_last_llm_engine.clear();
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    (void)rac_plugin_unregister("llamacpp");
    (void)rac_plugin_unregister("mlx");

    rac_llm_service_ops_t llama_ops{};
    llama_ops.create = llamacpp_llm_create;
    llama_ops.initialize = dummy_llm_initialize;
    llama_ops.cleanup = dummy_llm_cleanup;
    llama_ops.destroy = dummy_llm_destroy;
    auto llama_vtable = make_named_llm_vtable("llamacpp", 100, &llama_ops);
    CHECK(rac_plugin_register(&llama_vtable) == RAC_SUCCESS,
          "repeat-fallback LLM plugin registers");

    runanywhere::v1::ModelInfo unspecified_model = build_llm_model();
    unspecified_model.set_id("lifecycle.fallback.unspecified");
    unspecified_model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_UNSPECIFIED);
    CHECK(register_model(registry, unspecified_model), "unspecified-framework model registers");

    runanywhere::v1::ModelInfo catalog_model = build_llm_model();
    catalog_model.set_id("lifecycle.fallback.catalog");
    catalog_model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_ONNX);
    CHECK(register_model(registry, catalog_model), "catalog-framework model registers");

    runanywhere::v1::ModelInfo llama_model = build_llm_model();
    llama_model.set_id("lifecycle.fallback.llama");
    CHECK(register_model(registry, llama_model), "llama.cpp model registers");

    auto load = [&](const runanywhere::v1::ModelLoadRequest& request,
                    runanywhere::v1::ModelLoadResult* result) {
        std::vector<uint8_t> bytes;
        if (!serialize(request, &bytes))
            return false;
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_model_lifecycle_load_proto(registry, bytes.data(), bytes.size(), &out);
        const bool ok = rc == RAC_SUCCESS && parse_buffer(out, result);
        rac_proto_buffer_free(&out);
        return ok;
    };

    // UNSPECIFIED framework with a matching preference: the preference is the
    // primary choice, so neither load reports a fallback.
    runanywhere::v1::ModelLoadRequest request;
    request.set_model_id("lifecycle.fallback.unspecified");
    request.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_UNSPECIFIED);
    request.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    runanywhere::v1::ModelLoadResult result;
    CHECK(load(request, &result) && result.has_error() == false && g_last_llm_engine == "llamacpp",
          "unspecified framework with matching preference loads on llama.cpp");
    CHECK(result.fallback_reason().empty(),
          "unspecified framework with matching preference reports no fallback");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "repeating unspecified framework with matching preference succeeds");
    CHECK(result.fallback_reason().empty(),
          "repeat load with unspecified framework and matching preference reports no fallback");
    rac_sdk_event_clear_queue();

    // UNSPECIFIED framework with [MLX] on a llama.cpp model: MLX is the primary
    // choice, so both loads name MLX in the fallback reason.
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    request.Clear();
    request.set_model_id("lifecycle.fallback.unspecified");
    request.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_UNSPECIFIED);
    request.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_MLX);
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "unspecified framework with missing MLX preference loads");
    CHECK(result.fallback_reason().find("INFERENCE_FRAMEWORK_MLX") != std::string::npos,
          "first load with unspecified framework and missing MLX preference names MLX");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "repeating unspecified framework with missing MLX preference succeeds");
    CHECK(result.fallback_reason().find("INFERENCE_FRAMEWORK_MLX") != std::string::npos,
          "repeat load with unspecified framework and missing MLX preference names MLX");
    rac_sdk_event_clear_queue();

    // UNSPECIFIED framework with [MLX, LLAMA_CPP]: the second preference is
    // used and MLX, not UNSPECIFIED, is the primary framework in the reason.
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    request.Clear();
    request.set_model_id("lifecycle.fallback.unspecified");
    request.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_UNSPECIFIED);
    request.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_MLX);
    request.add_backend_preferences(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "unspecified framework with second preference loads");
    CHECK(result.fallback_reason().find("INFERENCE_FRAMEWORK_MLX") != std::string::npos &&
              result.fallback_reason().find("backend_preferences[1]") != std::string::npos,
          "first load with unspecified framework names MLX and the second preference");
    CHECK(result.fallback_reason().find("UNSPECIFIED") == std::string::npos,
          "first load fallback reason never names UNSPECIFIED");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "repeating unspecified framework with second preference succeeds");
    CHECK(result.fallback_reason().find("INFERENCE_FRAMEWORK_MLX") != std::string::npos &&
              result.fallback_reason().find("backend_preferences[1]") != std::string::npos,
          "repeat load with unspecified framework names MLX and the second preference");
    rac_sdk_event_clear_queue();

    // Catalog ONNX framework with no backend request: both loads report the
    // same fallback to llama.cpp.
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    request.Clear();
    request.set_model_id("lifecycle.fallback.catalog");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "catalog-framework model loads without a backend request");
    CHECK(result.fallback_reason().find("INFERENCE_FRAMEWORK_ONNX") != std::string::npos,
          "first load without a backend request reports the catalog framework fallback");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "repeating catalog-framework load without a backend request succeeds");
    CHECK(result.fallback_reason().find("INFERENCE_FRAMEWORK_ONNX") != std::string::npos,
          "repeat load without a backend request reports the catalog framework fallback");
    CHECK(result.requested_backend() == runanywhere::v1::INFERENCE_FRAMEWORK_ONNX,
          "repeat load without a backend request reports the catalog requested_backend");
    rac_sdk_event_clear_queue();

    // Catalog llama.cpp framework with no backend request: neither load reports
    // a fallback.
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    request.Clear();
    request.set_model_id("lifecycle.fallback.llama");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false && g_last_llm_engine == "llamacpp",
          "catalog llama.cpp model loads without a backend request");
    CHECK(result.fallback_reason().empty(), "first load on the catalog engine reports no fallback");
    result.Clear();
    CHECK(load(request, &result) && result.has_error() == false,
          "repeating catalog llama.cpp load succeeds");
    CHECK(result.fallback_reason().empty(),
          "repeat load on the catalog engine reports no fallback");

    rac_plugin_unregister("llamacpp");
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();
    return 0;
}

int test_vlm_lifecycle_resolved_artifacts(rac_model_registry_handle_t registry) {
    g_vlm_create_model_path.clear();
    g_vlm_create_config_json.clear();
    g_vlm_initialize_model_path.clear();
    g_vlm_initialize_mmproj_path.clear();
    g_vlm_create_count = g_vlm_initialize_count = g_vlm_cleanup_count = g_vlm_destroy_count = 0;
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();

    const std::filesystem::path root = make_temp_dir("rac-lifecycle-vlm");
    const std::filesystem::path primary_path = root / "vision.gguf";
    const std::filesystem::path projector_path = root / "projector.gguf";
    CHECK(write_file(primary_path, "primary"), "VLM primary fixture writes");
    CHECK(write_file(projector_path, "projector"), "VLM projector fixture writes");

    rac_vlm_service_ops_t ops{};
    ops.create = dummy_vlm_create;
    ops.initialize = dummy_vlm_initialize;
    ops.cleanup = dummy_vlm_cleanup;
    ops.destroy = dummy_vlm_destroy;

    const uint32_t formats[] = {static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};
    auto vtable = make_dummy_vlm_vtable(&ops, formats);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "dummy VLM lifecycle plugin registers");
    CHECK(register_model(registry, build_vlm_model(root)), "VLM model registers");

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("lifecycle.vlm");
    std::vector<uint8_t> load_bytes;
    CHECK(serialize(load, &load_bytes), "VLM load request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult load_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result),
          "VLM load returns parsable ModelLoadResult");
    CHECK(load_result.has_error() == false, "VLM load reports success=true");
    CHECK(load_result.resolved_path() == primary_path.string(),
          "VLM load resolved_path selects primary artifact");
    CHECK(has_artifact_role(load_result.resolved_artifacts(),
                            runanywhere::v1::MODEL_FILE_ROLE_PRIMARY_MODEL, primary_path.string()),
          "VLM load exposes primary artifact role");
    CHECK(has_artifact_role(load_result.resolved_artifacts(),
                            runanywhere::v1::MODEL_FILE_ROLE_VISION_PROJECTOR,
                            projector_path.string()),
          "VLM load exposes vision projector artifact role");
    CHECK(g_vlm_create_model_path == primary_path.string(),
          "VLM lifecycle create receives primary path");
    CHECK(g_vlm_create_config_json.find(projector_path.string()) != std::string::npos,
          "VLM lifecycle create config carries projector path");
    CHECK(g_vlm_initialize_model_path == primary_path.string() &&
              g_vlm_initialize_mmproj_path == projector_path.string(),
          "VLM lifecycle initialize receives primary and projector paths");
    rac_proto_buffer_free(&out);

    runanywhere::v1::CurrentModelRequest current;
    current.set_category(runanywhere::v1::MODEL_CATEGORY_MULTIMODAL);
    std::vector<uint8_t> current_bytes;
    CHECK(serialize(current, &current_bytes), "VLM current request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_current_model_proto(current_bytes.data(), current_bytes.size(), &out);
    runanywhere::v1::CurrentModelResult current_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &current_result),
          "VLM current returns parsable CurrentModelResult");
    CHECK(current_result.found(), "VLM current reports found=true");
    CHECK(current_result.resolved_path() == primary_path.string(),
          "VLM current exposes primary resolved_path");
    CHECK(has_artifact_role(current_result.resolved_artifacts(),
                            runanywhere::v1::MODEL_FILE_ROLE_VISION_PROJECTOR,
                            projector_path.string()),
          "VLM current exposes projector artifact role");
    rac_proto_buffer_free(&out);

    runanywhere::v1::ModelUnloadRequest unload;
    unload.set_model_id("lifecycle.vlm");
    std::vector<uint8_t> unload_bytes;
    CHECK(serialize(unload, &unload_bytes), "VLM unload request serializes");
    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_unload_proto(unload_bytes.data(), unload_bytes.size(), &out);
    runanywhere::v1::ModelUnloadResult unload_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &unload_result),
          "VLM unload returns parsable ModelUnloadResult");
    CHECK(unload_result.has_error() == false, "VLM unload reports success=true");
    CHECK(g_vlm_cleanup_count == 1 && g_vlm_destroy_count == 1,
          "VLM unload calls cleanup and destroy");
    rac_proto_buffer_free(&out);

    rac_plugin_unregister("llamacpp");
    rac_model_lifecycle_reset();
    std::filesystem::remove_all(root);
    return 0;
}

// Covers the previous-model unload branch inside
// `rac_model_lifecycle_load_proto`. Loading a different model for the same
// SDK component MUST destroy the previously-loaded impl exactly once before
// the new impl is created, with the new impl observably swapped in via the
// current-model snapshot.
int test_load_replaces_previous_model(rac_model_registry_handle_t registry) {
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();

    rac_llm_service_ops_t ops{};
    ops.create = dummy_llm_create;
    ops.initialize = dummy_llm_initialize;
    ops.cleanup = dummy_llm_cleanup;
    ops.destroy = dummy_llm_destroy;

    const uint32_t formats[] = {static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};
    auto vtable = make_dummy_llm_vtable(&ops, formats);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "replace plugin registers");
    CHECK(register_model(registry, build_llm_model()), "primary LLM model registers");
    CHECK(register_model(registry, build_llm_model_alt()), "alt LLM model registers");

    // Load the first model.
    runanywhere::v1::ModelLoadRequest load_first;
    load_first.set_model_id("lifecycle.llm");
    std::vector<uint8_t> load_first_bytes;
    CHECK(serialize(load_first, &load_first_bytes), "first load request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc = rac_model_lifecycle_load_proto(registry, load_first_bytes.data(),
                                                     load_first_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult first_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &first_result),
          "first load returns parsable ModelLoadResult");
    CHECK(first_result.has_error() == false && first_result.model_id() == "lifecycle.llm",
          "first load reports success for primary model");
    CHECK(g_create_count == 1 && g_initialize_count == 1 && g_destroy_count == 0,
          "first load triggers exactly one create+initialize and zero destroys");
    rac_proto_buffer_free(&out);

    // Load a different model for the same SDK_COMPONENT_LLM. This MUST
    // unload the previous model (destroy_loaded_model in the load path)
    // and create the new impl.
    runanywhere::v1::ModelLoadRequest load_second;
    load_second.set_model_id("lifecycle.llm.alt");
    std::vector<uint8_t> load_second_bytes;
    CHECK(serialize(load_second, &load_second_bytes), "second load request serializes");

    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_second_bytes.data(),
                                        load_second_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult second_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &second_result),
          "replacing load returns parsable ModelLoadResult");
    CHECK(second_result.has_error() == false && second_result.model_id() == "lifecycle.llm.alt",
          "replacing load swaps to the alternate model");
    CHECK(g_destroy_count == 1, "replacing load destroys exactly one previously-loaded impl");
    CHECK(g_cleanup_count == 1, "replacing load cleans up previously-loaded impl");
    CHECK(g_create_count == 2 && g_initialize_count == 2,
          "replacing load creates+initializes the new impl");
    rac_proto_buffer_free(&out);

    // Snapshot must report the new model, not the original.
    rac_proto_buffer_init(&out);
    rc = rac_component_lifecycle_snapshot_proto(
        static_cast<uint32_t>(runanywhere::v1::SDK_COMPONENT_LLM), &out);
    runanywhere::v1::ComponentLifecycleSnapshot snapshot;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &snapshot), "post-replace snapshot parses");
    CHECK(snapshot.state() == runanywhere::v1::COMPONENT_LIFECYCLE_STATE_READY,
          "post-replace snapshot still reports ready state");
    CHECK(snapshot.model_id() == "lifecycle.llm.alt",
          "post-replace snapshot reports the replacing model id");
    rac_proto_buffer_free(&out);

    rac_plugin_unregister("llamacpp");
    rac_model_lifecycle_reset();
    return 0;
}

int test_resident_context_length_change_reloads_model(
    rac_model_registry_handle_t registry) {
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    g_last_llm_engine.clear();
    g_last_llm_config_json.clear();
    rac_model_lifecycle_reset();
    rac_sdk_event_clear_queue();

    rac_llm_service_ops_t ops{};
    ops.create = dummy_llm_create;
    ops.initialize = dummy_llm_initialize;
    ops.get_info = dummy_llm_get_info;
    ops.cleanup = dummy_llm_cleanup;
    ops.destroy = dummy_llm_destroy;

    const uint32_t formats[] = {static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};
    auto vtable = make_dummy_llm_vtable(&ops, formats);
    (void)rac_plugin_unregister("llamacpp");
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "context-length plugin registers");
    CHECK(register_model(registry, build_llm_model()), "context-length LLM model registers");

    // Serializes, loads, decodes and frees for every step below; false means the
    // call itself or the ModelLoadResult decode failed.
    const auto do_load = [&](const runanywhere::v1::ModelLoadRequest& request,
                             runanywhere::v1::ModelLoadResult* result) {
        std::vector<uint8_t> bytes;
        if (!serialize(request, &bytes)) {
            return false;
        }
        rac_proto_buffer_t out;
        rac_proto_buffer_init(&out);
        const rac_result_t rc =
            rac_model_lifecycle_load_proto(registry, bytes.data(), bytes.size(), &out);
        const bool ok = rc == RAC_SUCCESS && parse_buffer(out, result);
        rac_proto_buffer_free(&out);
        return ok;
    };

    // (a) Initial load without an explicit context_length: one backend, no config.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "default load returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "default load reports success");
        CHECK(g_create_count == 1 && g_initialize_count == 1,
              "default load creates and initializes one backend");
        CHECK(g_cleanup_count == 0 && g_destroy_count == 0,
              "default load performs no cleanup or destroy");
        CHECK(g_last_llm_config_json.empty(), "default load forwards no context config");
    }

    // (b) The same request again must stay on the READY fast path.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "repeated default load returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "repeated default load reports success");
        CHECK(g_create_count == 1 && g_initialize_count == 1 && g_cleanup_count == 0 &&
                  g_destroy_count == 0,
              "repeated default load is idempotent");
    }

    // A concrete request matching the observed default context does not reload,
    // even though the previous request omitted context_length.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        request.set_context_length(2048);
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "effective-match load returns parsable result");
        CHECK(!result.has_error(), "effective-match load reports success");
        CHECK(g_create_count == 1 && g_destroy_count == 0,
              "effective-match reuses the default resident model");
    }

    // (c) A different explicit context length reloads the resident model.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        request.set_context_length(4096);
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "context_length=4096 load returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "context_length=4096 load reports success");
        CHECK(g_create_count == 2 && g_initialize_count == 2,
              "context_length=4096 load creates and initializes a new backend");
        CHECK(g_cleanup_count == 1 && g_destroy_count == 1,
              "context_length=4096 load destroys the previous backend once");
        CHECK(g_last_llm_config_json == "{\"context_length\":4096}",
              "context_length=4096 load forwards {\"context_length\":4096}");
    }

    // (d) Repeating the same explicit value stays idempotent.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        request.set_context_length(4096);
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "repeated 4096 load returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "repeated 4096 load reports success");
        CHECK(g_create_count == 2 && g_initialize_count == 2 && g_cleanup_count == 1 &&
                  g_destroy_count == 1,
              "repeated 4096 load is idempotent");
    }

    // (e) Omitting context_length must not reset the explicitly sized resident.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "omitted after 4096 returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "omitted after 4096 reports success");
        CHECK(g_create_count == 2 && g_initialize_count == 2 && g_cleanup_count == 1 &&
                  g_destroy_count == 1,
              "omitted after 4096 does not reload or destroy");
        CHECK(g_last_llm_config_json == "{\"context_length\":4096}",
              "omitted after 4096 keeps the 4096 resident intent");
    }

    // (f) Another different explicit value reloads exactly once more.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        request.set_context_length(8192);
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "context_length=8192 load returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "context_length=8192 load reports success");
        CHECK(g_create_count == 3 && g_initialize_count == 3,
              "context_length=8192 load creates exactly one more backend");
        CHECK(g_cleanup_count == 2 && g_destroy_count == 2,
              "context_length=8192 load destroys the previous backend once");
        CHECK(g_last_llm_config_json == "{\"context_length\":8192}",
              "context_length=8192 load forwards {\"context_length\":8192}");
    }

    // (g) Explicit zero asks for model/default context after a nonzero value.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        request.set_context_length(0);
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "context_length=0 load returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "context_length=0 load reports success");
        CHECK(g_create_count == 4 && g_initialize_count == 4,
              "context_length=0 load reloads once more");
        CHECK(g_cleanup_count == 3 && g_destroy_count == 3,
              "context_length=0 load destroys the previous backend once");
        CHECK(g_last_llm_config_json == "{\"context_length\":0}",
              "context_length=0 load forwards {\"context_length\":0}");
    }

    // (h) Omitted and explicit zero both mean model/default: no further reload.
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result), "omitted after zero returns parsable result");
        CHECK(!result.has_error() && result.model_id() == "lifecycle.llm",
              "omitted after zero reports success");
        CHECK(g_create_count == 4 && g_initialize_count == 4 && g_cleanup_count == 3 &&
                  g_destroy_count == 3,
              "omitted after zero is idempotent");
        CHECK(g_last_llm_config_json == "{\"context_length\":0}",
              "omitted after zero keeps the model-default intent");
    }

    // An unobservable backend cannot prove an identical positive request
    // was honored. Do not reload forever or report a false cache hit.
    rac_model_lifecycle_reset();
    ops.get_info = nullptr;
    const int creates_before_unknown = g_create_count;
    const int destroys_before_unknown = g_destroy_count;
    {
        runanywhere::v1::ModelLoadRequest request;
        request.set_model_id("lifecycle.llm");
        request.set_context_length(4096);
        runanywhere::v1::ModelLoadResult result;
        CHECK(do_load(request, &result) && !result.has_error(),
              "initial unknown-context load completes");
        CHECK(do_load(request, &result) && result.has_error(),
              "repeating an unverified positive context returns a load error");
        CHECK(g_create_count == creates_before_unknown + 1 &&
                  g_destroy_count == destroys_before_unknown,
              "unknown-context repeat preserves the existing backend");
    }

    rac_plugin_unregister("llamacpp");
    rac_model_lifecycle_reset();
    return 0;
}

int test_shutdown_resets_lifecycle_for_reinitialize(rac_model_registry_handle_t registry) {
    rac_shutdown();
    g_create_count = g_initialize_count = g_cleanup_count = g_destroy_count = 0;
    (void)rac_plugin_unregister("llamacpp");

    rac_llm_service_ops_t ops{};
    ops.create = dummy_llm_create;
    ops.initialize = dummy_llm_initialize;
    ops.cleanup = dummy_llm_cleanup;
    ops.destroy = dummy_llm_destroy;
    const uint32_t formats[] = {static_cast<uint32_t>(runanywhere::v1::MODEL_FORMAT_GGUF)};
    auto vtable = make_dummy_llm_vtable(&ops, formats);
    CHECK(rac_plugin_register(&vtable) == RAC_SUCCESS, "shutdown lifecycle plugin registers");
    CHECK(register_model(registry, build_llm_model()), "shutdown lifecycle model registers");

    const rac_platform_adapter_t adapter = make_lifecycle_test_adapter();
    rac_config_t config{};
    config.platform_adapter = &adapter;
    config.log_level = RAC_LOG_WARNING;
    config.log_tag = "LIFECYCLE_SHUTDOWN_TEST";
    CHECK(rac_init(&config) == RAC_SUCCESS, "first Commons lifetime initializes");

    runanywhere::v1::ModelLoadRequest load;
    load.set_model_id("lifecycle.llm");
    std::vector<uint8_t> load_bytes;
    CHECK(serialize(load, &load_bytes), "shutdown lifecycle load request serializes");

    rac_proto_buffer_t out;
    rac_proto_buffer_init(&out);
    rac_result_t rc =
        rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    runanywhere::v1::ModelLoadResult load_result;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "first Commons lifetime loads a model");
    rac_proto_buffer_free(&out);

    rac_shutdown();
    CHECK(g_cleanup_count == 1 && g_destroy_count == 1,
          "shutdown destroys the loaded backend exactly once");

    rac_proto_buffer_init(&out);
    rc = rac_component_lifecycle_snapshot_proto(
        static_cast<uint32_t>(runanywhere::v1::SDK_COMPONENT_LLM), &out);
    runanywhere::v1::ComponentLifecycleSnapshot snapshot;
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &snapshot),
          "post-shutdown lifecycle snapshot parses");
    CHECK(snapshot.state() == runanywhere::v1::COMPONENT_LIFECYCLE_STATE_NOT_LOADED &&
              snapshot.model_id().empty(),
          "post-shutdown lifecycle snapshot is empty");
    rac_proto_buffer_free(&out);

    CHECK(rac_init(&config) == RAC_SUCCESS, "Commons reinitializes after lifecycle teardown");
    rac_proto_buffer_init(&out);
    rc = rac_component_lifecycle_snapshot_proto(
        static_cast<uint32_t>(runanywhere::v1::SDK_COMPONENT_LLM), &out);
    snapshot.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &snapshot) &&
              snapshot.state() == runanywhere::v1::COMPONENT_LIFECYCLE_STATE_NOT_LOADED &&
              snapshot.model_id().empty(),
          "new Commons lifetime does not inherit the previous model");
    rac_proto_buffer_free(&out);

    rac_proto_buffer_init(&out);
    rc = rac_model_lifecycle_load_proto(registry, load_bytes.data(), load_bytes.size(), &out);
    load_result.Clear();
    CHECK(rc == RAC_SUCCESS && parse_buffer(out, &load_result) && load_result.has_error() == false,
          "reinitialized Commons lifetime can load the model again");
    rac_proto_buffer_free(&out);
    rac_shutdown();
    CHECK(g_cleanup_count == 2 && g_destroy_count == 2,
          "second lifetime shutdown destroys only its own backend");

    rac_plugin_unregister("llamacpp");
    return 0;
}

#endif

}  // namespace

int main() {
    try {
        std::fprintf(stdout, "test_model_lifecycle_proto\n");
#if !defined(RAC_HAVE_PROTOBUF)
        std::fprintf(stdout, "  skip: model lifecycle proto tests (no protobuf)\n");
        return 0;
#else
        rac_model_registry_handle_t registry = nullptr;
        CHECK(rac_model_registry_create(&registry) == RAC_SUCCESS && registry != nullptr,
              "model registry creates");

        test_parse_error(registry);
        test_model_missing(registry);
        test_unsupported_route(registry);
        test_success_current_snapshot_unload_events(registry);
        test_foundation_model_pins_platform_over_mlx(registry);
        test_reused_model_reports_current_fallback_reason(registry);
        test_repeat_load_fallback_reason_matches_first_load(registry);
        test_vlm_lifecycle_resolved_artifacts(registry);
        test_load_replaces_previous_model(registry);
        test_resident_context_length_change_reloads_model(registry);
        test_shutdown_resets_lifecycle_for_reinitialize(registry);

        rac_model_registry_destroy(registry);
        std::fprintf(stdout, "  %d checks, %d failures\n", test_count, fail_count);
        return fail_count == 0 ? 0 : 1;
#endif
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FATAL: uncaught exception: %s\n", e.what());
        return 1;
    } catch (...) {
        std::fprintf(stderr, "FATAL: uncaught unknown exception\n");
        return 1;
    }
}

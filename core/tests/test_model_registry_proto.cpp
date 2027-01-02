/**
 * @file test_model_registry_proto.cpp
 * @brief Tests for the model registry proto-byte C ABI.
 */

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "rac/core/rac_error.h"
#include "rac/core/rac_logger.h"
#include "rac/infrastructure/model_management/rac_model_compatibility.h"
#include "rac/infrastructure/model_management/rac_model_paths.h"
#include "rac/infrastructure/model_management/rac_model_registry.h"

#ifdef RAC_HAVE_PROTOBUF
#include "model_types.pb.h"

#include "infrastructure/model_management/model_registry_internal.h"
#endif

namespace {

#define ASSERT_TRUE(cond)                                                                   \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "ASSERT FAILED: %s @ %s:%d\n", #cond, __FILE__, __LINE__); \
            return 1;                                                                       \
        }                                                                                   \
    } while (0)

#define ASSERT_EQ(a, b)                                                                            \
    do {                                                                                           \
        if (!((a) == (b))) {                                                                       \
            std::fprintf(stderr, "ASSERT FAILED: %s == %s @ %s:%d\n", #a, #b, __FILE__, __LINE__); \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

rac_model_registry_handle_t create_registry() {
    rac_model_registry_handle_t registry = nullptr;
    if (rac_model_registry_create(&registry) != RAC_SUCCESS) {
        return nullptr;
    }
    return registry;
}

#ifdef RAC_HAVE_PROTOBUF

using rac::infra::model_registry::detail::RefreshWarningCollector;
using rac::infra::model_registry::detail::report_refresh_listing_failure;

runanywhere::v1::ModelInfo build_full_model_proto(const std::string& id, const std::string& name,
                                                  const std::string& local_path) {
    runanywhere::v1::ModelInfo model;
    model.set_id(id);
    model.set_name(name);
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_download_url("https://example.test/" + id + ".gguf");
    model.set_local_path(local_path);
    model.set_download_size_bytes(42);
    model.set_context_length(4096);
    model.set_supports_thinking(true);
    model.set_supports_lora(true);
    model.mutable_metadata()->set_description("test chat model");
    model.set_source(runanywhere::v1::MODEL_SOURCE_REMOTE);
    model.set_created_at_unix_ms(1000);
    model.set_updated_at_unix_ms(2000);
    model.set_memory_required_bytes(123456);
    model.set_checksum_sha256("sha256:root");
    model.mutable_thinking_pattern()->set_open_tag("<think>");
    model.mutable_thinking_pattern()->set_close_tag("</think>");
    model.mutable_metadata()->set_description("metadata description");
    model.mutable_metadata()->set_author("RunAnywhere");
    model.mutable_metadata()->set_license("Apache-2.0");
    model.mutable_metadata()->add_tags("chat");
    model.mutable_metadata()->add_tags("reasoning");
    model.mutable_metadata()->set_version("v1");
    // ModelInfo.artifact_type (top-level, tag 25) was reserved -- the
    // artifact oneof below is the only declaration of bundle shape now.
    model.set_acceleration_preference(runanywhere::v1::ACCELERATION_PREFERENCE_GPU);
    model.set_routing_policy(runanywhere::v1::ROUTING_POLICY_PREFER_LOCAL);
    model.mutable_compatibility()->add_compatible_frameworks(
        runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.mutable_compatibility()->add_compatible_formats(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_preferred_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    // is_downloaded (tag 32) was reserved -- registry_status above is the
    // single downloaded-ness signal now.
    model.set_is_available(!local_path.empty());
    model.set_last_used_at_unix_ms(3000);
    // usage_count / sync_pending / status_message (tags 35-37) were reserved.

    // ModelInfo.expected_files (top-level) was deleted; the manifest now
    // lives solely on SingleFileArtifact/ArchiveArtifact.expected_files. The
    // multi_file artifact carries its own descriptor list instead, so this
    // model uses multi_file with a single descriptor (mirroring the original
    // intent: one primary weights file plus a tokenizer companion) rather
    // than a parallel top-level manifest.
    auto* file = model.mutable_multi_file()->add_files();
    file->set_url("weights/part-0001.gguf");
    file->set_filename("part-0001.gguf");
    file->set_is_optional(false);  // required (is_required polarity inverted to is_optional)
    file->set_size_bytes(42);
    file->set_checksum_sha256("sha256:part");
    file->set_relative_path("weights/part-0001.gguf");
    file->set_destination_path("part-0001.gguf");
    file->set_local_path(local_path + "/part-0001.gguf");
    file->set_role(runanywhere::v1::MODEL_FILE_ROLE_PRIMARY_MODEL);

    auto* tokenizer_file = model.mutable_multi_file()->add_files();
    tokenizer_file->set_filename("tokenizer.json");
    tokenizer_file->set_relative_path("tokenizer.json");
    tokenizer_file->set_destination_path("tokenizer.json");
    tokenizer_file->set_is_optional(true);  // optional (is_required=false polarity inverted)
    tokenizer_file->set_role(runanywhere::v1::MODEL_FILE_ROLE_TOKENIZER);

    return model;
}

runanywhere::v1::ModelInfo build_minimal_update_proto(const std::string& id,
                                                      const std::string& name) {
    runanywhere::v1::ModelInfo model;
    model.set_id(id);
    model.set_name(name);
    model.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    model.set_format(runanywhere::v1::MODEL_FORMAT_GGUF);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    model.set_download_url("https://example.test/" + id + "-updated.gguf");
    model.set_download_size_bytes(41);
    model.set_context_length(2048);
    model.set_supports_thinking(true);
    model.set_supports_lora(false);
    model.mutable_metadata()->set_description("updated model");
    model.set_source(runanywhere::v1::MODEL_SOURCE_REMOTE);
    model.set_created_at_unix_ms(1000);
    model.set_updated_at_unix_ms(4000);
    return model;
}

runanywhere::v1::ModelInfo
build_query_model(const std::string& id, const std::string& name,
                  runanywhere::v1::ModelCategory category, runanywhere::v1::ModelFormat format,
                  runanywhere::v1::InferenceFramework framework, bool downloaded, bool available,
                  int64_t size_bytes,
                  runanywhere::v1::ModelSource source = runanywhere::v1::MODEL_SOURCE_REMOTE) {
    runanywhere::v1::ModelInfo model;
    model.set_id(id);
    model.set_name(name);
    model.set_category(category);
    model.set_format(format);
    model.set_framework(framework);
    model.set_download_url("https://example.test/" + id);
    if (downloaded) {
        model.set_local_path("/models/" + id);
    }
    model.set_download_size_bytes(size_bytes);
    model.mutable_metadata()->set_description(name + " searchable description");
    model.mutable_metadata()->add_tags(name);
    model.set_source(source);
    model.set_registry_status(downloaded ? runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED
                                         : runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
    // is_downloaded (tag 32) was reserved -- registry_status above is the
    // single downloaded-ness signal now.
    model.set_is_available(available);
    return model;
}

bool serialize(const runanywhere::v1::ModelInfo& model, std::vector<uint8_t>* out) {
    std::string bytes;
    if (!out || !model.SerializeToString(&bytes)) {
        return false;
    }
    out->assign(bytes.begin(), bytes.end());
    return true;
}

bool serialize_message(const google::protobuf::MessageLite& message, std::vector<uint8_t>* out) {
    std::string bytes;
    if (!out || !message.SerializeToString(&bytes)) {
        return false;
    }
    out->assign(bytes.begin(), bytes.end());
    return true;
}

bool serialize_query(const runanywhere::v1::ModelQuery& query, std::vector<uint8_t>* out) {
    std::string bytes;
    if (!out || !query.SerializeToString(&bytes)) {
        return false;
    }
    out->assign(bytes.begin(), bytes.end());
    return true;
}

bool register_model_proto(rac_model_registry_handle_t registry,
                          const runanywhere::v1::ModelInfo& model) {
    std::vector<uint8_t> bytes;
    return serialize(model, &bytes) &&
           rac_model_registry_register_proto(registry, bytes.data(), bytes.size()) == RAC_SUCCESS;
}

bool get_model_proto(rac_model_registry_handle_t registry, const char* model_id,
                     runanywhere::v1::ModelInfo* out) {
    uint8_t* bytes = nullptr;
    size_t size = 0;
    if (rac_model_registry_get_proto(registry, model_id, &bytes, &size) != RAC_SUCCESS ||
        bytes == nullptr || !out) {
        return false;
    }
    bool parsed = out->ParseFromArray(bytes, static_cast<int>(size));
    rac_model_registry_proto_free(bytes);
    return parsed;
}

bool list_model_proto(rac_model_registry_handle_t registry, runanywhere::v1::ModelInfoList* out) {
    uint8_t* bytes = nullptr;
    size_t size = 0;
    if (rac_model_registry_list_proto(registry, &bytes, &size) != RAC_SUCCESS || bytes == nullptr ||
        !out) {
        return false;
    }
    bool parsed = out->ParseFromArray(bytes, static_cast<int>(size));
    rac_model_registry_proto_free(bytes);
    return parsed;
}

bool query_model_proto(rac_model_registry_handle_t registry,
                       const runanywhere::v1::ModelQuery& query,
                       runanywhere::v1::ModelInfoList* out) {
    std::vector<uint8_t> query_bytes;
    if (!serialize_query(query, &query_bytes)) {
        return false;
    }

    uint8_t* bytes = nullptr;
    size_t size = 0;
    if (rac_model_registry_query_proto(registry, query_bytes.data(), query_bytes.size(), &bytes,
                                       &size) != RAC_SUCCESS ||
        bytes == nullptr || !out) {
        return false;
    }
    bool parsed = out->ParseFromArray(bytes, static_cast<int>(size));
    rac_model_registry_proto_free(bytes);
    return parsed;
}

template <typename T>
bool parse_and_free_buffer(rac_proto_buffer_t* buffer, T* out) {
    if (!buffer || !out || buffer->status != RAC_SUCCESS || !buffer->data) {
        if (buffer) {
            rac_proto_buffer_free(buffer);
        }
        return false;
    }
    bool parsed = out->ParseFromArray(buffer->data, static_cast<int>(buffer->size));
    rac_proto_buffer_free(buffer);
    return parsed;
}

bool list_downloaded_model_proto(rac_model_registry_handle_t registry,
                                 runanywhere::v1::ModelInfoList* out) {
    uint8_t* bytes = nullptr;
    size_t size = 0;
    if (rac_model_registry_list_downloaded_proto(registry, &bytes, &size) != RAC_SUCCESS ||
        bytes == nullptr || !out) {
        return false;
    }
    bool parsed = out->ParseFromArray(bytes, static_cast<int>(size));
    rac_model_registry_proto_free(bytes);
    return parsed;
}

bool call_get_model_result(rac_model_registry_handle_t registry,
                           const runanywhere::v1::ModelGetRequest& request,
                           runanywhere::v1::ModelGetResult* out) {
    std::vector<uint8_t> bytes;
    if (!serialize_message(request, &bytes)) {
        return false;
    }
    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    if (rac_model_registry_get_model_proto(registry, bytes.data(), bytes.size(), &buffer) !=
        RAC_SUCCESS) {
        rac_proto_buffer_free(&buffer);
        return false;
    }
    return parse_and_free_buffer(&buffer, out);
}

bool call_list_models_result(rac_model_registry_handle_t registry,
                             const runanywhere::v1::ModelListRequest& request,
                             runanywhere::v1::ModelListResult* out) {
    std::vector<uint8_t> bytes;
    if (!serialize_message(request, &bytes)) {
        return false;
    }
    rac_proto_buffer_t buffer;
    rac_proto_buffer_init(&buffer);
    if (rac_model_registry_list_models_proto(registry, bytes.data(), bytes.size(), &buffer) !=
        RAC_SUCCESS) {
        rac_proto_buffer_free(&buffer);
        return false;
    }
    return parse_and_free_buffer(&buffer, out);
}

runanywhere::v1::ModelInfo build_expanded_enum_model() {
    runanywhere::v1::ModelInfo model;
    model.set_id("expanded.tflite");
    model.set_name("Expanded TFLite");
    model.set_category(runanywhere::v1::MODEL_CATEGORY_VISION);
    model.set_format(runanywhere::v1::MODEL_FORMAT_TFLITE);
    model.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_TFLITE);
    model.set_download_url("builtin://expanded.tflite");
    model.set_download_size_bytes(9);
    model.mutable_metadata()->set_description("expanded enum preservation");
    model.set_source(runanywhere::v1::MODEL_SOURCE_BUILT_IN);
    model.set_created_at_unix_ms(10);
    model.set_updated_at_unix_ms(20);
    // artifact_type (top-level, tag 25) was reserved -- built_in below (the
    // artifact oneof) is the only declaration of bundle shape now.
    model.set_built_in(true);
    model.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_LOADED);
    // is_downloaded (tag 32) and status_message (tag 37) were reserved.
    model.set_is_available(true);
    model.mutable_metadata()->add_tags("expanded");
    model.mutable_compatibility()->add_compatible_frameworks(
        runanywhere::v1::INFERENCE_FRAMEWORK_TFLITE);
    model.mutable_compatibility()->add_compatible_formats(runanywhere::v1::MODEL_FORMAT_TFLITE);
    model.set_preferred_framework(runanywhere::v1::INFERENCE_FRAMEWORK_TFLITE);
    return model;
}

int test_full_field_round_trip_proto() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    runanywhere::v1::ModelInfo original =
        build_full_model_proto("llama.test", "Original", "/models/llama.test");
    std::vector<uint8_t> original_bytes;
    ASSERT_TRUE(serialize(original, &original_bytes));
    ASSERT_EQ(
        rac_model_registry_register_proto(registry, original_bytes.data(), original_bytes.size()),
        RAC_SUCCESS);

    rac_model_info_t* struct_model = nullptr;
    ASSERT_EQ(rac_model_registry_get(registry, "llama.test", &struct_model), RAC_SUCCESS);
    ASSERT_TRUE(struct_model != nullptr);
    ASSERT_EQ(struct_model->category, RAC_MODEL_CATEGORY_LANGUAGE);
    ASSERT_EQ(struct_model->format, RAC_MODEL_FORMAT_GGUF);
    ASSERT_EQ(struct_model->framework, RAC_FRAMEWORK_LLAMACPP);
    ASSERT_TRUE(struct_model->local_path != nullptr);
    ASSERT_TRUE(std::strcmp(struct_model->local_path, "/models/llama.test") == 0);
    rac_model_info_free(struct_model);

    runanywhere::v1::ModelInfo decoded;
    ASSERT_TRUE(get_model_proto(registry, "llama.test", &decoded));
    ASSERT_EQ(decoded.id(), "llama.test");
    ASSERT_EQ(decoded.name(), "Original");
    ASSERT_EQ(decoded.local_path(), "/models/llama.test");
    ASSERT_TRUE(decoded.has_memory_required_bytes());
    ASSERT_EQ(decoded.memory_required_bytes(), 123456);
    ASSERT_TRUE(decoded.has_checksum_sha256());
    ASSERT_EQ(decoded.checksum_sha256(), "sha256:root");
    ASSERT_TRUE(decoded.has_thinking_pattern());
    ASSERT_EQ(decoded.thinking_pattern().open_tag(), "<think>");
    ASSERT_TRUE(decoded.has_metadata());
    ASSERT_EQ(decoded.metadata().tags_size(), 2);
    ASSERT_EQ(decoded.metadata().author(), "RunAnywhere");
    ASSERT_TRUE(decoded.has_compatibility());
    ASSERT_EQ(decoded.compatibility().compatible_frameworks_size(), 1);
    ASSERT_TRUE(decoded.has_registry_status());
    ASSERT_EQ(decoded.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    // is_downloaded (tag 32) was reserved -- registry_status above is the
    // single downloaded-ness signal now.
    ASSERT_TRUE(decoded.has_is_available());
    ASSERT_TRUE(decoded.is_available());
    // ModelInfo.expected_files (top-level) was deleted; build_full_model_proto
    // now encodes both files (primary weights + tokenizer companion) directly
    // on the multi_file artifact.
    ASSERT_TRUE(decoded.has_multi_file());
    ASSERT_EQ(decoded.multi_file().files_size(), 2);
    ASSERT_EQ(decoded.multi_file().files(0).checksum_sha256(), "sha256:part");
    ASSERT_EQ(decoded.multi_file().files(0).role(), runanywhere::v1::MODEL_FILE_ROLE_PRIMARY_MODEL);
    ASSERT_EQ(decoded.multi_file().files(1).role(), runanywhere::v1::MODEL_FILE_ROLE_TOKENIZER);
    ASSERT_EQ(decoded.acceleration_preference(), runanywhere::v1::ACCELERATION_PREFERENCE_GPU);
    ASSERT_EQ(decoded.routing_policy(), runanywhere::v1::ROUTING_POLICY_PREFER_LOCAL);

    runanywhere::v1::ModelInfoList list;
    ASSERT_TRUE(list_model_proto(registry, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).id(), "llama.test");
    ASSERT_TRUE(list.models(0).has_multi_file());
    ASSERT_TRUE(list.models(0).has_metadata());

    rac_model_registry_destroy(registry);
    return 0;
}

int test_expanded_proto_fields_survive_struct_state_updates() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    runanywhere::v1::ModelInfo original = build_expanded_enum_model();
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(serialize(original, &bytes));

    rac_proto_buffer_t registered;
    rac_proto_buffer_init(&registered);
    ASSERT_EQ(
        rac_model_registry_register_proto_buffer(registry, bytes.data(), bytes.size(), &registered),
        RAC_SUCCESS);
    runanywhere::v1::ModelInfo registered_model;
    ASSERT_TRUE(parse_and_free_buffer(&registered, &registered_model));
    ASSERT_EQ(registered_model.format(), runanywhere::v1::MODEL_FORMAT_TFLITE);
    ASSERT_EQ(registered_model.framework(), runanywhere::v1::INFERENCE_FRAMEWORK_TFLITE);
    ASSERT_EQ(registered_model.source(), runanywhere::v1::MODEL_SOURCE_BUILT_IN);
    ASSERT_TRUE(registered_model.has_built_in());
    ASSERT_TRUE(registered_model.built_in());

    rac_model_info_t* struct_model = nullptr;
    ASSERT_EQ(rac_model_registry_get(registry, "expanded.tflite", &struct_model), RAC_SUCCESS);
    ASSERT_TRUE(struct_model != nullptr);
    ASSERT_EQ(struct_model->format, RAC_MODEL_FORMAT_TFLITE);
    rac_model_info_free(struct_model);

    ASSERT_EQ(rac_model_registry_update_last_used(registry, "expanded.tflite"), RAC_SUCCESS);

    runanywhere::v1::ModelInfo decoded;
    ASSERT_TRUE(get_model_proto(registry, "expanded.tflite", &decoded));
    ASSERT_EQ(decoded.format(), runanywhere::v1::MODEL_FORMAT_TFLITE);
    ASSERT_EQ(decoded.framework(), runanywhere::v1::INFERENCE_FRAMEWORK_TFLITE);
    ASSERT_EQ(decoded.source(), runanywhere::v1::MODEL_SOURCE_BUILT_IN);
    // artifact_type (top-level, tag 25) was reserved -- built_in below (the
    // artifact oneof) is the only declaration of bundle shape now.
    ASSERT_TRUE(decoded.has_built_in());
    ASSERT_TRUE(decoded.built_in());
    ASSERT_TRUE(decoded.has_metadata());
    ASSERT_EQ(decoded.metadata().tags_size(), 1);
    ASSERT_TRUE(decoded.has_compatibility());
    ASSERT_EQ(decoded.compatibility().compatible_formats(0), runanywhere::v1::MODEL_FORMAT_TFLITE);
    ASSERT_TRUE(decoded.has_registry_status());
    ASSERT_EQ(decoded.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_LOADED);
    ASSERT_TRUE(decoded.has_last_used_at_unix_ms());
    // usage_count (tag 35) was reserved off the wire type -- rac_model_registry
    // still tracks it on the C struct, but it no longer round-trips on
    // ModelInfo proto.

    runanywhere::v1::ModelInfoList list;
    ASSERT_TRUE(list_model_proto(registry, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).framework(), runanywhere::v1::INFERENCE_FRAMEWORK_TFLITE);
    ASSERT_EQ(list.models(0).source(), runanywhere::v1::MODEL_SOURCE_BUILT_IN);

    rac_model_registry_destroy(registry);
    return 0;
}

int test_update_preserves_proto_only_fields() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    runanywhere::v1::ModelInfo original =
        build_full_model_proto("llama.test", "Original", "/models/llama.test");
    ASSERT_TRUE(register_model_proto(registry, original));

    runanywhere::v1::ModelInfo update = build_minimal_update_proto("llama.test", "Updated");
    std::vector<uint8_t> update_bytes;
    ASSERT_TRUE(serialize(update, &update_bytes));
    ASSERT_EQ(rac_model_registry_update_proto(registry, update_bytes.data(), update_bytes.size()),
              RAC_SUCCESS);
    runanywhere::v1::ModelInfo decoded;
    ASSERT_TRUE(get_model_proto(registry, "llama.test", &decoded));
    ASSERT_EQ(decoded.name(), "Updated");
    ASSERT_EQ(decoded.local_path(), "/models/llama.test");
    ASSERT_TRUE(decoded.has_memory_required_bytes());
    ASSERT_EQ(decoded.memory_required_bytes(), 123456);
    ASSERT_TRUE(decoded.has_metadata());
    ASSERT_EQ(decoded.metadata().tags_size(), 2);
    // build_minimal_update_proto sets no artifact oneof (ARTIFACT_NOT_SET), so
    // preserve_absent_proto_fields() copies the whole existing multi_file
    // artifact over verbatim -- both descriptors survive the update.
    ASSERT_TRUE(decoded.has_multi_file());
    ASSERT_EQ(decoded.multi_file().files_size(), 2);
    ASSERT_EQ(decoded.multi_file().files(0).checksum_sha256(), "sha256:part");
    ASSERT_EQ(decoded.multi_file().files(1).role(), runanywhere::v1::MODEL_FILE_ROLE_TOKENIZER);
    // is_downloaded (tag 32) was reserved -- registry_status is the single
    // downloaded-ness signal now, and it is preserved the same way.
    ASSERT_TRUE(decoded.has_registry_status());
    ASSERT_EQ(decoded.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);

    rac_model_registry_destroy(registry);
    return 0;
}

// commons-053 regression: re-registering a model with a minimal payload must
// merge into (not replace) the existing snapshot. Down-stream services depend
// on checksum_sha256 (download verification), preferred_framework (engine
// routing) and routing_policy (compatibility filter) surviving the catalog
// re-seed call apps perform on startup.
int test_register_proto_preserves_proto_only_fields_on_resave() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    runanywhere::v1::ModelInfo original =
        build_full_model_proto("llama.test", "Original", "/models/llama.test");
    ASSERT_TRUE(register_model_proto(registry, original));

    // Catalog re-seed: same id, minimal fields, no checksum/routing/preferred.
    runanywhere::v1::ModelInfo reseed = build_minimal_update_proto("llama.test", "Reseed");
    ASSERT_TRUE(register_model_proto(registry, reseed));

    runanywhere::v1::ModelInfo decoded;
    ASSERT_TRUE(get_model_proto(registry, "llama.test", &decoded));
    ASSERT_EQ(decoded.name(), "Reseed");
    ASSERT_TRUE(decoded.has_checksum_sha256());
    ASSERT_EQ(decoded.checksum_sha256(), "sha256:root");
    ASSERT_TRUE(decoded.has_preferred_framework());
    ASSERT_EQ(decoded.preferred_framework(), runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    ASSERT_TRUE(decoded.has_routing_policy());
    ASSERT_EQ(decoded.routing_policy(), runanywhere::v1::ROUTING_POLICY_PREFER_LOCAL);
    ASSERT_EQ(decoded.acceleration_preference(), runanywhere::v1::ACCELERATION_PREFERENCE_GPU);
    ASSERT_TRUE(decoded.has_compatibility());
    ASSERT_EQ(decoded.compatibility().compatible_frameworks_size(), 1);

    rac_model_registry_destroy(registry);
    return 0;
}

int test_query_filters_and_downloaded_list_proto() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    ASSERT_TRUE(register_model_proto(
        registry,
        build_query_model("alpha.chat", "Alpha Chat", runanywhere::v1::MODEL_CATEGORY_LANGUAGE,
                          runanywhere::v1::MODEL_FORMAT_GGUF,
                          runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP, true, true, 100)));
    ASSERT_TRUE(register_model_proto(
        registry,
        build_query_model("beta.speech", "Beta Speech",
                          runanywhere::v1::MODEL_CATEGORY_SPEECH_RECOGNITION,
                          runanywhere::v1::MODEL_FORMAT_ONNX,
                          runanywhere::v1::INFERENCE_FRAMEWORK_SHERPA, false, false, 200)));
    ASSERT_TRUE(register_model_proto(
        registry,
        build_query_model("gamma.embed", "Gamma Embed", runanywhere::v1::MODEL_CATEGORY_LANGUAGE,
                          runanywhere::v1::MODEL_FORMAT_ONNX,
                          runanywhere::v1::INFERENCE_FRAMEWORK_ONNX, false, true, 50)));

    runanywhere::v1::ModelInfoList list;
    runanywhere::v1::ModelQuery query;
    query.set_category(runanywhere::v1::MODEL_CATEGORY_LANGUAGE);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 2);
    ASSERT_EQ(list.models(0).id(), "alpha.chat");
    ASSERT_EQ(list.models(1).id(), "gamma.embed");

    query.Clear();
    query.set_framework(runanywhere::v1::INFERENCE_FRAMEWORK_LLAMA_CPP);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).id(), "alpha.chat");

    query.Clear();
    query.set_format(runanywhere::v1::MODEL_FORMAT_ONNX);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 2);
    ASSERT_EQ(list.models(0).id(), "beta.speech");
    ASSERT_EQ(list.models(1).id(), "gamma.embed");

    query.Clear();
    query.set_downloaded_only(true);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).id(), "alpha.chat");

    query.Clear();
    query.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 2);
    ASSERT_EQ(list.models(0).id(), "beta.speech");
    ASSERT_EQ(list.models(1).id(), "gamma.embed");

    query.Clear();
    query.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).id(), "alpha.chat");

    // ModelQuery.available_only (former tag 5) was reserved: no remaining
    // filter consumer (see model_matches_query in model_registry_proto.cpp).

    query.Clear();
    query.set_search_query("speech");
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).id(), "beta.speech");

    query.Clear();
    query.set_max_size_bytes(100);
    ASSERT_TRUE(query_model_proto(registry, query, &list));
    ASSERT_EQ(list.models_size(), 2);
    ASSERT_EQ(list.models(0).id(), "alpha.chat");
    ASSERT_EQ(list.models(1).id(), "gamma.embed");

    ASSERT_TRUE(list_downloaded_model_proto(registry, &list));
    ASSERT_EQ(list.models_size(), 1);
    ASSERT_EQ(list.models(0).id(), "alpha.chat");

    rac_model_registry_destroy(registry);
    return 0;
}

// test_query_source_filter_and_sorting_proto deleted: it exclusively
// exercised ModelQuery.source / sort_field / descending and the
// ModelQuerySortField enum, all of which were reserved/deleted from
// idl/model_types.proto (see the "reserved 5, 8, 9, 10" comment on
// ModelQuery -- "ordering is the client's job now (a local catalog is tens
// of rows)"). model_matches_query()/sort_query_results() in
// model_registry_proto.cpp confirm there is no remaining filter/sort
// consumer for these fields.

int test_remove_proto() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    ASSERT_TRUE(register_model_proto(
        registry, build_full_model_proto("llama.test", "Original", "/models/llama.test")));

    ASSERT_EQ(rac_model_registry_remove_proto(registry, "llama.test"), RAC_SUCCESS);
    uint8_t* missing_bytes = nullptr;
    size_t missing_size = 0;
    ASSERT_EQ(rac_model_registry_get_proto(registry, "llama.test", &missing_bytes, &missing_size),
              RAC_ERROR_NOT_FOUND);
    ASSERT_TRUE(missing_bytes == nullptr);
    ASSERT_EQ(missing_size, 0U);

    rac_model_registry_destroy(registry);
    return 0;
}

// model_types.proto documents BOTH probe inputs the same way:
//   available_ram_bytes      "0 = unknown -- commons will treat the requirement as satisfied"
//   available_storage_bytes  "0 = unknown"
// A platform that cannot probe free disk must therefore not have every model
// reported as too large.
int test_unknown_probe_values_do_not_block_compatibility() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);
    ASSERT_TRUE(register_model_proto(
        registry, build_full_model_proto("llama.compat", "Compat", "/models/llama.compat")));

    // Both probes unknown.
    rac_model_compatibility_result_t unknown = {};
    ASSERT_EQ(rac_model_check_compatibility(registry, "llama.compat", /*available_ram=*/0,
                                            /*available_storage=*/0, &unknown),
              RAC_SUCCESS);
    ASSERT_EQ(unknown.can_run, RAC_TRUE);
    ASSERT_EQ(unknown.can_fit, RAC_TRUE);
    ASSERT_EQ(unknown.is_compatible, RAC_TRUE);

    // A real probe that is genuinely too small must still refuse, so the
    // unknown-handling above cannot be mistaken for "always compatible".
    rac_model_compatibility_result_t tight = {};
    ASSERT_EQ(rac_model_check_compatibility(registry, "llama.compat", /*available_ram=*/0,
                                            /*available_storage=*/1, &tight),
              RAC_SUCCESS);
    ASSERT_EQ(tight.can_fit, RAC_FALSE);
    ASSERT_EQ(tight.is_compatible, RAC_FALSE);

    rac_model_registry_destroy(registry);
    return 0;
}

int test_canonical_result_shapes_and_typed_errors() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    runanywhere::v1::ModelImportRequest import_request;
    import_request.mutable_model()->CopyFrom(
        build_full_model_proto("import.test", "Import Test", ""));
    import_request.set_source_path("/imports/import.test");
    import_request.set_overwrite_existing(true);
    import_request.set_copy_into_managed_storage(true);
    import_request.set_validate_before_register(true);
    auto* imported_file = import_request.add_files();
    imported_file->set_filename("weights.gguf");
    imported_file->set_size_bytes(55);
    imported_file->set_is_optional(
        false);  // required (is_required polarity inverted to is_optional)

    std::vector<uint8_t> import_bytes;
    ASSERT_TRUE(serialize_message(import_request, &import_bytes));
    rac_proto_buffer_t import_buffer;
    rac_proto_buffer_init(&import_buffer);
    ASSERT_EQ(rac_model_registry_import_proto(registry, import_bytes.data(), import_bytes.size(),
                                              &import_buffer),
              RAC_SUCCESS);
    runanywhere::v1::ModelImportResult import_result;
    ASSERT_TRUE(parse_and_free_buffer(&import_buffer, &import_result));
    ASSERT_TRUE(import_result.has_error() == false);
    ASSERT_TRUE(import_result.registered());
    ASSERT_EQ(import_result.local_path(), "/imports/import.test");
    ASSERT_EQ(import_result.imported_bytes(), 55);
    ASSERT_TRUE(import_result.model().has_metadata());
    // ModelInfo.expected_files (top-level) was deleted; build_full_model_proto's
    // multi_file artifact (already set on the request model) carries the file
    // descriptors instead, so import_proto's "seed multi_file from
    // request.files when unset" branch never fires here.
    ASSERT_TRUE(import_result.model().has_multi_file());
    ASSERT_EQ(import_result.model().multi_file().files_size(), 2);
    ASSERT_EQ(import_result.model().registry_status(),
              runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    ASSERT_EQ(import_result.warnings_size(), 2);

    runanywhere::v1::ModelGetRequest get_request;
    get_request.set_model_id("import.test");
    runanywhere::v1::ModelGetResult get_result;
    ASSERT_TRUE(call_get_model_result(registry, get_request, &get_result));
    ASSERT_TRUE(get_result.found());
    ASSERT_EQ(get_result.model().id(), "import.test");
    ASSERT_EQ(get_result.model().local_path(), "/imports/import.test");
    ASSERT_TRUE(get_result.model().has_metadata());

    // ModelListRequest.include_counts (former tag 2) and the
    // total/downloaded/available/filtered_count fields on ModelListResult
    // (former tags 4-7) were reserved: no facade ever SET include_counts, so
    // the gated counts were never populated in practice.
    runanywhere::v1::ModelListRequest list_request;
    list_request.mutable_query()->set_downloaded_only(true);
    runanywhere::v1::ModelListResult list_result;
    ASSERT_TRUE(call_list_models_result(registry, list_request, &list_result));
    ASSERT_TRUE(list_result.has_error() == false);
    ASSERT_EQ(list_result.models().models_size(), 1);
    ASSERT_EQ(list_result.models().models(0).id(), "import.test");

    runanywhere::v1::ModelDiscoveryRequest discovery_request;
    discovery_request.add_search_roots("/imports");
    discovery_request.set_link_downloaded(true);
    std::vector<uint8_t> discovery_bytes;
    ASSERT_TRUE(serialize_message(discovery_request, &discovery_bytes));
    rac_proto_buffer_t discovery_buffer;
    rac_proto_buffer_init(&discovery_buffer);
    ASSERT_EQ(rac_model_registry_discover_proto(registry, discovery_bytes.data(),
                                                discovery_bytes.size(), &discovery_buffer),
              RAC_SUCCESS);
    runanywhere::v1::ModelDiscoveryResult discovery_result;
    ASSERT_TRUE(parse_and_free_buffer(&discovery_buffer, &discovery_result));
    ASSERT_TRUE(discovery_result.has_error() == false);
    ASSERT_EQ(discovery_result.discovered_models_size(), 1);
    ASSERT_EQ(discovery_result.discovered_models(0).model_id(), "import.test");
    ASSERT_TRUE(discovery_result.discovered_models(0).matched_registry());
    // ModelDiscoveryResult.linked_count (a count over discovered_models,
    // former tags 3/4/7/8) was reserved.

    runanywhere::v1::ModelRegistryRefreshRequest refresh_request;
    refresh_request.mutable_query()->set_registry_status(
        runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    std::vector<uint8_t> refresh_bytes;
    ASSERT_TRUE(serialize_message(refresh_request, &refresh_bytes));
    rac_proto_buffer_t refresh_buffer;
    rac_proto_buffer_init(&refresh_buffer);
    ASSERT_EQ(rac_model_registry_refresh_proto(registry, refresh_bytes.data(), refresh_bytes.size(),
                                               &refresh_buffer),
              RAC_SUCCESS);
    runanywhere::v1::ModelRegistryRefreshResult refresh_result;
    ASSERT_TRUE(parse_and_free_buffer(&refresh_buffer, &refresh_result));
    ASSERT_TRUE(refresh_result.has_error() == false);
    ASSERT_EQ(refresh_result.models().models_size(), 1);
    // ModelRegistryRefreshResult.downloaded_count / available_count (counts
    // over `models`, former tags 3-6/10-12) were reserved.

    rac_proto_buffer_t delete_buffer;
    rac_proto_buffer_init(&delete_buffer);
    ASSERT_EQ(rac_model_registry_remove_proto_buffer(registry, "import.test", &delete_buffer),
              RAC_SUCCESS);
    runanywhere::v1::ModelDeleteResult delete_result;
    ASSERT_TRUE(parse_and_free_buffer(&delete_buffer, &delete_result));
    // files_deleted/registry_updated/was_loaded/warnings were reserved off
    // ModelDeleteResult -- success is now the absence of `error`.
    ASSERT_TRUE(delete_result.has_error() == false);

    const uint8_t invalid[] = {0xff, 0xff, 0xff};
    rac_proto_buffer_t error_buffer;
    rac_proto_buffer_init(&error_buffer);
    ASSERT_EQ(
        rac_model_registry_list_models_proto(registry, invalid, sizeof(invalid), &error_buffer),
        RAC_ERROR_INVALID_FORMAT);
    ASSERT_EQ(error_buffer.status, RAC_ERROR_INVALID_FORMAT);
    ASSERT_TRUE(error_buffer.data == nullptr);
    ASSERT_TRUE(error_buffer.error_message != nullptr);
    rac_proto_buffer_free(&error_buffer);

    runanywhere::v1::ModelInfo missing_update =
        build_minimal_update_proto("missing.buffer", "Missing");
    std::vector<uint8_t> missing_update_bytes;
    ASSERT_TRUE(serialize(missing_update, &missing_update_bytes));
    rac_proto_buffer_init(&error_buffer);
    ASSERT_EQ(rac_model_registry_update_proto_buffer(registry, missing_update_bytes.data(),
                                                     missing_update_bytes.size(), &error_buffer),
              RAC_ERROR_NOT_FOUND);
    ASSERT_EQ(error_buffer.status, RAC_ERROR_NOT_FOUND);
    ASSERT_TRUE(error_buffer.data == nullptr);
    rac_proto_buffer_free(&error_buffer);

    rac_model_registry_destroy(registry);
    return 0;
}

// Real filesystem callbacks deliberately model Flutter's directory-blind
// file_exists. Only the failure tests below substitute serialization itself.
struct PruneFixture {
    const rac_platform_adapter_t* previous = rac_get_platform_adapter();
    rac_platform_adapter_t adapter{};
    rac_model_registry_handle_t registry = create_registry();
    std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("rac-prune-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::string probe_hook_path;
    std::function<void()> probe_hook;
    std::string unreadable_path;
    size_t probes = 0;

    PruneFixture() {
        std::filesystem::create_directories(root);
        adapter.user_data = this;
        adapter.now_ms = [](void*) -> int64_t { return 2000; };
        adapter.file_exists = [](const char* path, void* data) -> rac_bool_t {
            auto& self = *static_cast<PruneFixture*>(data);
            ++self.probes;
            std::error_code ec;
            const bool exists = std::filesystem::is_regular_file(path, ec);
            self.after_probe(path);
            return exists ? RAC_TRUE : RAC_FALSE;
        };
        adapter.is_non_empty_directory = [](const char* path, void*) -> rac_bool_t {
            std::error_code ec;
            if (!std::filesystem::is_directory(path, ec)) {
                return RAC_FALSE;
            }
            return !std::filesystem::is_empty(path, ec) && !ec ? RAC_TRUE : RAC_FALSE;
        };
        adapter.file_list_directory = [](const char* path, rac_directory_entry_t* out,
                                         size_t* count, void* data) -> rac_result_t {
            auto& self = *static_cast<PruneFixture*>(data);
            ++self.probes;
            if (self.unreadable_path == path) {
                self.after_probe(path);
                return RAC_ERROR_FILE_READ_FAILED;
            }
            std::error_code ec;
            std::filesystem::directory_iterator entries(path, ec);
            if (ec) {
                self.after_probe(path);
                return RAC_ERROR_FILE_NOT_FOUND;
            }
            std::vector<rac_directory_entry_t> listed;
            for (const auto& entry : entries) {
                rac_directory_entry_t item{};
                std::snprintf(item.name, sizeof(item.name), "%s",
                              entry.path().filename().string().c_str());
                item.is_dir = entry.is_directory() ? RAC_TRUE : RAC_FALSE;
                listed.push_back(item);
            }
            const size_t capacity = *count;
            *count = out ? std::min(capacity, listed.size()) : listed.size();
            if (out) {
                std::copy_n(listed.begin(), *count, out);
            }
            return RAC_SUCCESS;
        };
        rac_set_platform_adapter(&adapter);
    }

    ~PruneFixture() {
        rac_model_registry_destroy(registry);
        // The adapter API disallows nullptr. Keep a process-lifetime empty
        // adapter when the test entered without one, never a dangling fixture.
        static const rac_platform_adapter_t empty{};
        rac_set_platform_adapter(previous ? previous : &empty);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    void after_probe(const char* path) {
        if (probe_hook && probe_hook_path == path) {
            auto callback = std::move(probe_hook);
            probe_hook = nullptr;
            callback();
        }
    }

    std::string path(const std::string& name) const { return (root / name).generic_string(); }

    static void write_file(const std::string& path, size_t size = 42) {
        std::filesystem::create_directories(std::filesystem::path(path).parent_path());
        std::ofstream file(path, std::ios::binary);
        file << std::string(size, 'x');
        if (!file) {
            throw std::runtime_error("failed to create prune test artifact");
        }
    }

    bool refresh(runanywhere::v1::ModelRegistryRefreshResult* out) {
        runanywhere::v1::ModelRegistryRefreshRequest request;
        request.set_prune_orphans(true);
        std::vector<uint8_t> bytes;
        if (!serialize_message(request, &bytes)) {
            return false;
        }
        rac_proto_buffer_t buffer{};
        rac_proto_buffer_init(&buffer);
        if (rac_model_registry_refresh_proto(registry, bytes.data(), bytes.size(), &buffer) !=
            RAC_SUCCESS) {
            rac_proto_buffer_free(&buffer);
            return false;
        }
        return parse_and_free_buffer(&buffer, out);
    }
};

runanywhere::v1::ModelInfo prune_model(const std::string& id, const std::string& path) {
    auto model = build_full_model_proto(id, id, path);
    model.clear_artifact();
    model.mutable_single_file();
    return model;
}

enum class RescanListingFailure {
    kNone,
    kError,
    kProbeFailure,
    kFillFailure,
    kSaturatedFill,
    kOversizedCount,
    kCapacityExceeded,
};

// Real filesystem adapter rooted at a per-test base_dir, with one path that
// can be switched into each failed-listing shape list_directory_via_adapter
// distinguishes (probe failure, fill failure, saturated/oversized fill, cap).
struct RefreshRescanFixture {
    const rac_platform_adapter_t* previous = rac_get_platform_adapter();
    std::string previous_base_dir;
    rac_platform_adapter_t adapter{};
    rac_model_registry_handle_t registry = create_registry();
    std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("rac-rescan-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::string failing_path;
    RescanListingFailure failing_mode = RescanListingFailure::kNone;
    rac_result_t failing_rc = RAC_ERROR_FILE_READ_FAILED;

    RefreshRescanFixture() {
        std::filesystem::create_directories(root);
        const char* previous_dir = rac_model_paths_get_base_dir();
        if (previous_dir) {
            previous_base_dir = previous_dir;
        }
        rac_model_paths_set_base_dir(root.generic_string().c_str());
        adapter.user_data = this;
        adapter.now_ms = [](void*) -> int64_t { return 2000; };
        adapter.file_exists = [](const char* path, void*) -> rac_bool_t {
            std::error_code ec;
            return std::filesystem::is_regular_file(path, ec) ? RAC_TRUE : RAC_FALSE;
        };
        adapter.is_non_empty_directory = [](const char* path, void*) -> rac_bool_t {
            std::error_code ec;
            if (!std::filesystem::is_directory(path, ec)) {
                return RAC_FALSE;
            }
            return !std::filesystem::is_empty(path, ec) && !ec ? RAC_TRUE : RAC_FALSE;
        };
        adapter.file_list_directory = [](const char* path, rac_directory_entry_t* out,
                                         size_t* count, void* data) -> rac_result_t {
            auto& self = *static_cast<RefreshRescanFixture*>(data);
            const std::string current = path ? path : "";
            if (!self.failing_path.empty() && current == self.failing_path) {
                switch (self.failing_mode) {
                    case RescanListingFailure::kError:
                        return self.failing_rc;
                    case RescanListingFailure::kProbeFailure:
                        if (!out) {
                            return self.failing_rc;
                        }
                        break;
                    case RescanListingFailure::kFillFailure:
                        if (out) {
                            return self.failing_rc;
                        }
                        break;
                    case RescanListingFailure::kSaturatedFill:
                        if (out) {
                            // *count is already the capacity -> saturated fill.
                            return RAC_SUCCESS;
                        }
                        break;
                    case RescanListingFailure::kOversizedCount:
                        if (out) {
                            *count = *count + 7;  // buggy adapter over-report
                            return RAC_SUCCESS;
                        }
                        break;
                    case RescanListingFailure::kCapacityExceeded:
                        if (!out) {
                            *count = 5000;  // above kRescanMaxEntryCapacity
                            return RAC_SUCCESS;
                        }
                        break;
                    case RescanListingFailure::kNone:
                        break;
                }
            }
            std::error_code ec;
            if (!std::filesystem::is_directory(current, ec)) {
                return RAC_ERROR_FILE_NOT_FOUND;
            }
            std::filesystem::directory_iterator entries(current, ec);
            if (ec) {
                return RAC_ERROR_FILE_NOT_FOUND;
            }
            std::vector<rac_directory_entry_t> listed;
            for (const auto& entry : entries) {
                rac_directory_entry_t item{};
                std::snprintf(item.name, sizeof(item.name), "%s",
                              entry.path().filename().string().c_str());
                item.is_dir = entry.is_directory() ? RAC_TRUE : RAC_FALSE;
                listed.push_back(item);
            }
            const size_t capacity = *count;
            *count = out ? std::min(capacity, listed.size()) : listed.size();
            if (out) {
                std::copy_n(listed.begin(), *count, out);
            }
            return RAC_SUCCESS;
        };
        rac_set_platform_adapter(&adapter);
    }

    ~RefreshRescanFixture() {
        rac_model_registry_destroy(registry);
        rac_model_paths_set_base_dir(previous_base_dir.c_str());
        static const rac_platform_adapter_t empty{};
        rac_set_platform_adapter(previous ? previous : &empty);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    std::string models_dir() const {
        char buffer[1024];
        if (rac_model_paths_get_models_directory(buffer, sizeof(buffer)) != RAC_SUCCESS) {
            return {};
        }
        return buffer;
    }

    std::string framework_dir(const std::string& framework) const {
        return models_dir() + "/" + framework;
    }

    std::string model_dir(const std::string& framework, const std::string& model_id) const {
        return framework_dir(framework) + "/" + model_id;
    }

    static void write_file(const std::string& path, size_t size = 42) {
        std::filesystem::create_directories(std::filesystem::path(path).parent_path());
        std::ofstream file(path, std::ios::binary);
        file << std::string(size, 'x');
        if (!file) {
            throw std::runtime_error("failed to create rescan test artifact");
        }
    }

    bool refresh(bool rescan_local, bool prune_orphans,
                 runanywhere::v1::ModelRegistryRefreshResult* out,
                 const std::string& catalog_uri = {}) {
        runanywhere::v1::ModelRegistryRefreshRequest request;
        request.set_rescan_local(rescan_local);
        request.set_prune_orphans(prune_orphans);
        if (!catalog_uri.empty()) {
            request.set_catalog_uri(catalog_uri);
        }
        std::vector<uint8_t> bytes;
        if (!serialize_message(request, &bytes)) {
            return false;
        }
        rac_proto_buffer_t buffer{};
        rac_proto_buffer_init(&buffer);
        if (rac_model_registry_refresh_proto(registry, bytes.data(), bytes.size(), &buffer) !=
            RAC_SUCCESS) {
            rac_proto_buffer_free(&buffer);
            return false;
        }
        return parse_and_free_buffer(&buffer, out);
    }
};

bool listing_warning_matches(const std::string& warning, const std::string& path,
                             rac_result_t rc) {
    const std::string rc_text = "rc=" + std::to_string(rc) + ")";
    return warning.find(path) != std::string::npos && warning.find(rc_text) != std::string::npos;
}

bool has_listing_warning(const runanywhere::v1::ModelRegistryRefreshResult& result,
                         const std::string& path, rac_result_t rc) {
    for (const std::string& warning : result.warnings()) {
        if (listing_warning_matches(warning, path, rc)) {
            return true;
        }
    }
    return false;
}

struct ListingWarningLogCapture {
    const rac_platform_adapter_t* previous = rac_get_platform_adapter();
    rac_platform_adapter_t adapter{};
    std::vector<std::string> messages;

    ListingWarningLogCapture() {
        adapter.user_data = this;
        adapter.log = [](rac_log_level_t level, const char* category, const char* message,
                         void* data) {
            auto& self = *static_cast<ListingWarningLogCapture*>(data);
            if (level == RAC_LOG_WARNING && category &&
                std::strcmp(category, "ModelRegistry") == 0 && message) {
                self.messages.emplace_back(message);
            }
        };
        rac_set_platform_adapter(&adapter);
    }

    ~ListingWarningLogCapture() {
        static const rac_platform_adapter_t empty{};
        rac_set_platform_adapter(previous ? previous : &empty);
    }

    std::vector<std::string> listing_warnings() const {
        std::vector<std::string> filtered;
        for (const std::string& message : messages) {
            if (message.find("refresh skipped folder") != std::string::npos) {
                filtered.push_back(message);
            }
        }
        return filtered;
    }
};

int test_prune_missing_and_existing_single_files() {
    PruneFixture fixture;
    auto missing = prune_model("missing", fixture.path("missing.gguf"));
    auto existing = prune_model("existing", fixture.path("existing.gguf"));
    PruneFixture::write_file(existing.local_path());
    ASSERT_TRUE(register_model_proto(fixture.registry, missing));
    ASSERT_TRUE(register_model_proto(fixture.registry, existing));
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(&result));
    ASSERT_EQ(result.models().models_size(), 2);
    for (const auto& model : result.models().models()) {
        if (model.id() == missing.id()) {
            ASSERT_TRUE(model.local_path().empty());
            ASSERT_EQ(model.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
            ASSERT_TRUE(!model.is_available());
            ASSERT_EQ(model.checksum_sha256(), missing.checksum_sha256());
        } else {
            ASSERT_EQ(model.local_path(), existing.local_path());
            ASSERT_EQ(model.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
        }
    }
    rac_model_info_t* runtime = nullptr;
    ASSERT_EQ(rac_model_registry_get(fixture.registry, "missing", &runtime), RAC_SUCCESS);
    ASSERT_TRUE(runtime->local_path == nullptr);
    rac_model_info_free(runtime);
    ASSERT_TRUE(std::filesystem::is_regular_file(existing.local_path()));
    return 0;
}

int test_prune_preserves_builtin_models() {
    PruneFixture fixture;
    auto uri = prune_model("builtin-uri", "builtin://system");
    auto source = prune_model("builtin-source", fixture.path("source"));
    source.set_source(runanywhere::v1::MODEL_SOURCE_BUILT_IN);
    auto artifact = prune_model("builtin-artifact", fixture.path("artifact"));
    artifact.set_built_in(true);
    for (const auto& model : {uri, source, artifact}) {
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
    }
    fixture.probes = 0;
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(&result));
    ASSERT_EQ(fixture.probes, 0U);
    ASSERT_EQ(result.models().models_size(), 3);
    for (const auto& model : result.models().models()) {
        ASSERT_TRUE(!model.local_path().empty());
        ASSERT_EQ(model.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    }
    return 0;
}

int test_prune_preserves_directory_downloads_with_directory_blind_adapter() {
    PruneFixture fixture;
    auto model = prune_model("directory", fixture.path("directory"));
    model.mutable_archive();
    PruneFixture::write_file(model.local_path() + "/weights.bin");
    ASSERT_TRUE(register_model_proto(fixture.registry, model));
    auto legacy = prune_model("legacy-directory", fixture.path("legacy-directory"));
    legacy.clear_artifact();
    PruneFixture::write_file(legacy.local_path() + "/weights.bin");
    ASSERT_TRUE(register_model_proto(fixture.registry, legacy));
    ASSERT_EQ(fixture.adapter.file_exists(model.local_path().c_str(), &fixture), RAC_FALSE);
    for (bool listing_available : {true, false}) {
        if (!listing_available) {
            fixture.adapter.file_list_directory = nullptr;
        }
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        ASSERT_EQ(result.models().models_size(), 2);
        for (const auto& refreshed : result.models().models()) {
            ASSERT_TRUE(refreshed.local_path() == model.local_path() ||
                        refreshed.local_path() == legacy.local_path());
            ASSERT_EQ(refreshed.registry_status(),
                      runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
        }
    }
    return 0;
}

int test_prune_preserves_nested_artifacts_and_inconclusive_reads() {
    PruneFixture fixture;
    auto model = build_full_model_proto("nested", "Nested", fixture.path("nested"));
    auto* file = model.mutable_multi_file()->mutable_files(0);
    const std::string relative = "weights/layers/part-0001.gguf";
    file->set_relative_path(relative);
    file->set_destination_path(relative);
    file->set_local_path(model.local_path() + "/" + relative);
    PruneFixture::write_file(file->local_path());
    ASSERT_TRUE(register_model_proto(fixture.registry, model));
    for (const std::string& unreadable :
         {std::string(), model.local_path(), model.local_path() + "/weights"}) {
        fixture.unreadable_path = unreadable;
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        ASSERT_EQ(result.warnings_size(), 0);
        const auto& refreshed = result.models().models(0);
        ASSERT_EQ(refreshed.local_path(), model.local_path());
        ASSERT_EQ(refreshed.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
        ASSERT_EQ(refreshed.multi_file().files(0).local_path(), file->local_path());
    }
    return 0;
}

int test_prune_incomplete_folders_and_stale_descriptor_paths() {
    PruneFixture fixture;
    for (int kind = 0; kind < 4; ++kind) {
        const std::string id = "incomplete-" + std::to_string(kind);
        auto model = build_full_model_proto(id, id, fixture.path(id));
        auto descriptors = model.multi_file().files();
        // Keep a finished companion, but required weights are missing or short.
        PruneFixture::write_file(model.local_path() + "/tokenizer.json");
        PruneFixture::write_file(model.local_path() + "/weights/part-0001.gguf.part");
        PruneFixture::write_file(model.local_path() + "/.rac-manifest.binpb");
        if (kind == 1) {
            *model.mutable_single_file()->mutable_expected_files()->mutable_files() = descriptors;
        } else if (kind == 2) {
            *model.mutable_archive()->mutable_expected_files()->mutable_files() = descriptors;
        } else if (kind == 3) {
            PruneFixture::write_file(model.local_path() + "/part-0001.gguf", 3);
        }
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
        runanywhere::v1::ModelInfo before;
        ASSERT_TRUE(get_model_proto(fixture.registry, id.c_str(), &before));
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        runanywhere::v1::ModelInfo after;
        ASSERT_TRUE(get_model_proto(fixture.registry, id.c_str(), &after));
        ASSERT_TRUE(after.local_path().empty());
        ASSERT_EQ(after.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
        auto expected = before;
        expected.clear_local_path();
        expected.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
        expected.set_is_available(false);
        expected.set_updated_at_unix_ms(after.updated_at_unix_ms());
        auto* files =
            expected.has_multi_file() ? expected.mutable_multi_file()->mutable_files()
            : expected.has_single_file()
                ? expected.mutable_single_file()->mutable_expected_files()->mutable_files()
                : expected.mutable_archive()->mutable_expected_files()->mutable_files();
        for (auto& descriptor : *files) {
            descriptor.clear_local_path();
        }
        ASSERT_EQ(after.SerializeAsString(), expected.SerializeAsString());
        ASSERT_TRUE(std::filesystem::is_regular_file(model.local_path() + "/tokenizer.json"));
    }
    return 0;
}

int test_prune_empty_and_partial_only_directories() {
    PruneFixture fixture;
    for (bool partial : {false, true}) {
        const std::string id = partial ? "partial" : "empty";
        auto model = prune_model(id, fixture.path(id));
        model.mutable_archive();
        std::filesystem::create_directories(model.local_path());
        if (partial) {
            PruneFixture::write_file(model.local_path() + "/nested/weights.bin.part");
            PruneFixture::write_file(model.local_path() + "/.manifest");
        }
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
    }
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(&result));
    ASSERT_EQ(result.models().models_size(), 2);
    for (const auto& model : result.models().models()) {
        ASSERT_TRUE(model.local_path().empty());
        ASSERT_EQ(model.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
    }
    return 0;
}

int test_prune_serialization_failure_preserves_runtime_and_snapshot() {
    PruneFixture fixture;
    auto model = build_full_model_proto("failure", "Failure", fixture.path("failure"));
    ASSERT_TRUE(register_model_proto(fixture.registry, model));
    // Inspect raw storage: get_proto overlays the live struct and could hide
    // divergence between the two copies this transaction must keep in sync.
    std::lock_guard<std::mutex> lock(fixture.registry->mutex);
    auto* live = fixture.registry->models.at(model.id());
    const char* previous_path = live->local_path;
    const int64_t previous_time = live->updated_at;
    const std::string previous_bytes = fixture.registry->model_proto_bytes.at(model.id());
    auto cleared = model;
    cleared.clear_local_path();
    cleared.set_registry_status(runanywhere::v1::MODEL_REGISTRY_STATUS_REGISTERED);
    for (bool allocation_failure : {false, true}) {
        bool called = false;
        const bool committed = rac::infra::model_registry::detail::commit_pruned_download_locked(
            fixture.registry, model.id(), live, previous_time + 1, cleared,
            [&](const auto&, std::string* bytes) -> bool {
                called = true;
                *bytes = "partial serialization";
                if (allocation_failure) {
                    throw std::bad_alloc();
                }
                return false;
            });
        ASSERT_TRUE(called);
        ASSERT_TRUE(!committed);
        ASSERT_TRUE(live->local_path == previous_path);
        ASSERT_EQ(std::string(live->local_path), model.local_path());
        ASSERT_EQ(live->updated_at, previous_time);
        ASSERT_EQ(fixture.registry->model_proto_bytes.at(model.id()), previous_bytes);
    }
    return 0;
}

int test_prune_rechecks_same_path_concurrent_completion() {
    for (bool directory : {false, true}) {
        PruneFixture fixture;
        if (!directory) {
            fixture.adapter.file_list_directory = nullptr;
        }
        auto model = directory
                         ? build_full_model_proto("complete", "Complete", fixture.path("complete"))
                         : prune_model("complete", fixture.path("complete.gguf"));
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
        fixture.probe_hook_path = model.local_path();
        rac_result_t completion = RAC_ERROR_UNKNOWN;
        fixture.probe_hook = [&] {
            // Complete after the initial probe observed a missing path, then
            // return its stale result. No sleeps or scheduler timing required.
            std::thread download([&] {
                PruneFixture::write_file(directory ? model.local_path() + "/part-0001.gguf"
                                                   : model.local_path());
                completion = rac_model_registry_update_download_status(
                    fixture.registry, model.id().c_str(), model.local_path().c_str());
            });
            download.join();
        };
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        ASSERT_EQ(completion, RAC_SUCCESS);
        ASSERT_EQ(result.models().models_size(), 1);
        const auto& refreshed = result.models().models(0);
        ASSERT_EQ(refreshed.local_path(), model.local_path());
        ASSERT_EQ(refreshed.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
        ASSERT_EQ(refreshed.updated_at_unix_ms(), 2000);
        ASSERT_EQ(refreshed.checksum_sha256(), model.checksum_sha256());
        if (directory) {
            ASSERT_EQ(refreshed.multi_file().files(0).local_path(),
                      model.multi_file().files(0).local_path());
        }
        ASSERT_EQ(result.warnings_size(), 1);
        ASSERT_TRUE(result.warnings(0).find("orphan pruning was deferred") != std::string::npos);
    }
    return 0;
}

int test_prune_ignores_non_candidates_during_active_write() {
    PruneFixture fixture;
    auto builtin_uri = prune_model("builtin-uri", "builtin://system");
    auto builtin_source = prune_model("builtin-source", fixture.path("source"));
    builtin_source.set_source(runanywhere::v1::MODEL_SOURCE_BUILT_IN);
    auto empty = prune_model("empty", "");
    for (const auto& model : {builtin_uri, builtin_source, empty}) {
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
    }
    {
        rac::infra::model_registry::ArtifactWriteLease active_write;
        fixture.probes = 0;
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        ASSERT_EQ(fixture.probes, 0U);
        ASSERT_EQ(result.warnings_size(), 0);
        ASSERT_EQ(result.models().models_size(), 3);
    }
    auto existing = prune_model("existing", fixture.path("existing.gguf"));
    PruneFixture::write_file(existing.local_path());
    ASSERT_TRUE(register_model_proto(fixture.registry, existing));
    {
        rac::infra::model_registry::ArtifactWriteLease active_write;
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        ASSERT_EQ(result.warnings_size(), 1);
        ASSERT_TRUE(result.warnings(0).find("orphan pruning was deferred") != std::string::npos);
    }
    return 0;
}

int test_prune_reports_deferred_after_inconclusive_probe() {
    for (bool writer_change : {false, true}) {
        PruneFixture fixture;
        auto model = prune_model("unreadable", fixture.path("unreadable.gguf"));
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
        fixture.unreadable_path = model.local_path();
        fixture.probe_hook_path = model.local_path();
        rac_result_t remove_rc = RAC_ERROR_UNKNOWN;
        fixture.probe_hook = [&] {
            std::thread change([&] {
                if (writer_change) {
                    rac::infra::model_registry::ArtifactWriteLease lease;
                } else {
                    remove_rc = rac_model_registry_remove(fixture.registry, model.id().c_str());
                }
            });
            change.join();
        };
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(&result));
        if (writer_change) {
            ASSERT_EQ(result.models().models_size(), 1);
            ASSERT_EQ(result.models().models(0).local_path(), model.local_path());
        } else {
            ASSERT_EQ(remove_rc, RAC_SUCCESS);
            ASSERT_EQ(result.models().models_size(), 0);
        }
        ASSERT_EQ(result.warnings_size(), 1);
        ASSERT_TRUE(result.warnings(0).find("orphan pruning was deferred") != std::string::npos);
    }
    return 0;
}

int test_refresh_rescan_missing_folders_stay_silent() {
    RefreshRescanFixture fixture;
    {
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result));
        ASSERT_TRUE(!result.has_error());
        ASSERT_EQ(result.warnings_size(), 0);
    }
    ASSERT_TRUE(std::filesystem::create_directories(fixture.models_dir()));
    {
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result));
        ASSERT_EQ(result.warnings_size(), 0);
    }
    ASSERT_TRUE(std::filesystem::create_directories(fixture.framework_dir("LlamaCpp")));
    {
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result));
        ASSERT_EQ(result.warnings_size(), 0);
    }
    return 0;
}

int test_refresh_rescan_models_root_listing_failure_warns() {
    RefreshRescanFixture fixture;
    auto model = prune_model("root-model", fixture.model_dir("LlamaCpp", "root-model"));
    model.mutable_archive();
    ASSERT_TRUE(register_model_proto(fixture.registry, model));
    fixture.failing_path = fixture.models_dir();
    fixture.failing_mode = RescanListingFailure::kError;
    fixture.failing_rc = RAC_ERROR_PERMISSION_DENIED;
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(true, false, &result));
    ASSERT_TRUE(!result.has_error());
    ASSERT_EQ(result.warnings_size(), 1);
    ASSERT_TRUE(has_listing_warning(result, fixture.models_dir(), RAC_ERROR_PERMISSION_DENIED));
    runanywhere::v1::ModelInfo after;
    ASSERT_TRUE(get_model_proto(fixture.registry, model.id().c_str(), &after));
    ASSERT_EQ(after.local_path(), model.local_path());
    ASSERT_EQ(after.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    return 0;
}

int test_refresh_rescan_framework_listing_failure_dedups_across_phases() {
    RefreshRescanFixture fixture;
    const std::string framework = fixture.framework_dir("LlamaCpp");
    ASSERT_TRUE(std::filesystem::create_directories(framework));
    fixture.failing_path = framework;
    fixture.failing_mode = RescanListingFailure::kError;
    fixture.failing_rc = RAC_ERROR_PERMISSION_DENIED;
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(true, false, &result));
    ASSERT_TRUE(!result.has_error());
    // Manifest restoration and adapter rescan both observe the same failure.
    ASSERT_EQ(result.warnings_size(), 1);
    ASSERT_TRUE(has_listing_warning(result, framework, RAC_ERROR_PERMISSION_DENIED));
    return 0;
}

int test_refresh_rescan_reports_each_listing_failure_shape() {
    struct Case {
        RescanListingFailure mode;
        rac_result_t adapter_rc;
        rac_result_t expected_rc;
    };
    const Case cases[] = {
        {RescanListingFailure::kError, RAC_ERROR_PERMISSION_DENIED, RAC_ERROR_PERMISSION_DENIED},
        {RescanListingFailure::kProbeFailure, RAC_ERROR_FILE_READ_FAILED,
         RAC_ERROR_FILE_READ_FAILED},
        {RescanListingFailure::kFillFailure, RAC_ERROR_STORAGE_FULL, RAC_ERROR_STORAGE_FULL},
        {RescanListingFailure::kSaturatedFill, RAC_SUCCESS, RAC_ERROR_FILE_READ_FAILED},
        {RescanListingFailure::kOversizedCount, RAC_SUCCESS, RAC_ERROR_FILE_READ_FAILED},
        {RescanListingFailure::kCapacityExceeded, RAC_SUCCESS, RAC_ERROR_OUT_OF_MEMORY},
    };
    for (const Case& test_case : cases) {
        RefreshRescanFixture fixture;
        const std::string folder = fixture.model_dir("LlamaCpp", "failed-model");
        RefreshRescanFixture::write_file(folder + "/placeholder.bin");
        auto model = prune_model("failed-model", folder);
        model.mutable_archive();
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
        fixture.failing_path = folder;
        fixture.failing_mode = test_case.mode;
        fixture.failing_rc = test_case.adapter_rc;
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result));
        ASSERT_TRUE(!result.has_error());
        ASSERT_EQ(result.warnings_size(), 1);
        ASSERT_TRUE(has_listing_warning(result, folder, test_case.expected_rc));
        runanywhere::v1::ModelInfo after;
        ASSERT_TRUE(get_model_proto(fixture.registry, model.id().c_str(), &after));
        ASSERT_EQ(after.local_path(), model.local_path());
        ASSERT_EQ(after.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    }
    return 0;
}

int test_refresh_rescan_nested_unreadable_directory_reports_actual_path() {
    RefreshRescanFixture fixture;
    const std::string folder = fixture.model_dir("LlamaCpp", "nested-model");
    const std::string nested = folder + "/nested";
    ASSERT_TRUE(std::filesystem::create_directories(nested));
    auto model = prune_model("nested-model", folder);
    model.mutable_archive();
    ASSERT_TRUE(register_model_proto(fixture.registry, model));
    fixture.failing_path = nested;
    fixture.failing_mode = RescanListingFailure::kError;
    fixture.failing_rc = RAC_ERROR_PERMISSION_DENIED;
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(true, false, &result));
    ASSERT_TRUE(!result.has_error());
    ASSERT_EQ(result.warnings_size(), 1);
    ASSERT_TRUE(has_listing_warning(result, nested, RAC_ERROR_PERMISSION_DENIED));
    // The warning names the nested directory, not the collapsed model root.
    ASSERT_TRUE(result.warnings(0).find("'" + folder + "'") == std::string::npos);
    runanywhere::v1::ModelInfo after;
    ASSERT_TRUE(get_model_proto(fixture.registry, model.id().c_str(), &after));
    ASSERT_EQ(after.local_path(), model.local_path());
    ASSERT_EQ(after.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    return 0;
}

int test_refresh_rescan_healthy_sibling_survives_failed_sibling() {
    RefreshRescanFixture fixture;
    const std::string good_folder = fixture.model_dir("LlamaCpp", "good-model");
    const std::string bad_folder = fixture.model_dir("LlamaCpp", "bad-model");
    RefreshRescanFixture::write_file(good_folder + "/weights.bin");
    ASSERT_TRUE(std::filesystem::create_directories(bad_folder));
    auto good = prune_model("good-model", "");
    auto bad = prune_model("bad-model", bad_folder);
    bad.mutable_archive();
    ASSERT_TRUE(register_model_proto(fixture.registry, good));
    ASSERT_TRUE(register_model_proto(fixture.registry, bad));
    fixture.failing_path = bad_folder;
    fixture.failing_mode = RescanListingFailure::kError;
    fixture.failing_rc = RAC_ERROR_PERMISSION_DENIED;
    runanywhere::v1::ModelRegistryRefreshResult result;
    ASSERT_TRUE(fixture.refresh(true, false, &result));
    ASSERT_EQ(result.warnings_size(), 1);
    ASSERT_TRUE(has_listing_warning(result, bad_folder, RAC_ERROR_PERMISSION_DENIED));
    runanywhere::v1::ModelInfo linked;
    ASSERT_TRUE(get_model_proto(fixture.registry, "good-model", &linked));
    ASSERT_EQ(linked.local_path(), good_folder);
    ASSERT_EQ(linked.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    runanywhere::v1::ModelInfo preserved;
    ASSERT_TRUE(get_model_proto(fixture.registry, "bad-model", &preserved));
    ASSERT_EQ(preserved.local_path(), bad_folder);
    ASSERT_EQ(preserved.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
    return 0;
}

int test_refresh_rescan_prune_guard_preserves_model_on_listing_failure() {
    for (bool prune_enabled : {false, true}) {
        RefreshRescanFixture fixture;
        const std::string folder = fixture.model_dir("LlamaCpp", "guarded-model");
        RefreshRescanFixture::write_file(folder + "/weights.bin");
        auto model = prune_model("guarded-model", folder);
        model.mutable_archive();
        ASSERT_TRUE(register_model_proto(fixture.registry, model));
        fixture.failing_path = folder;
        fixture.failing_mode = RescanListingFailure::kError;
        fixture.failing_rc = RAC_ERROR_PERMISSION_DENIED;
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, prune_enabled, &result));
        ASSERT_EQ(result.warnings_size(), 1);
        ASSERT_TRUE(has_listing_warning(result, folder, RAC_ERROR_PERMISSION_DENIED));
        runanywhere::v1::ModelInfo after;
        ASSERT_TRUE(get_model_proto(fixture.registry, "guarded-model", &after));
        ASSERT_EQ(after.local_path(), folder);
        ASSERT_EQ(after.registry_status(), runanywhere::v1::MODEL_REGISTRY_STATUS_DOWNLOADED);
        ASSERT_TRUE(std::filesystem::is_regular_file(folder + "/weights.bin"));
    }
    return 0;
}

int test_refresh_rescan_warnings_coexist_and_do_not_leak_between_requests() {
    RefreshRescanFixture fixture;
    const std::string folder = fixture.model_dir("LlamaCpp", "coexist-model");
    ASSERT_TRUE(std::filesystem::create_directories(folder));
    fixture.failing_path = folder;
    fixture.failing_mode = RescanListingFailure::kError;
    fixture.failing_rc = RAC_ERROR_FILE_READ_FAILED;
    for (int repeat = 0; repeat < 2; ++repeat) {
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result, "test://catalog"));
        ASSERT_EQ(result.warnings_size(), 2);
        bool has_catalog = false;
        for (const std::string& warning : result.warnings()) {
            if (warning.find("catalog_uri") != std::string::npos) {
                has_catalog = true;
            }
        }
        ASSERT_TRUE(has_catalog);
        ASSERT_TRUE(has_listing_warning(result, folder, RAC_ERROR_FILE_READ_FAILED));
    }
    fixture.failing_path.clear();
    fixture.failing_mode = RescanListingFailure::kNone;
    {
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result, "test://catalog"));
        ASSERT_EQ(result.warnings_size(), 1);
        ASSERT_TRUE(result.warnings(0).find("catalog_uri") != std::string::npos);
    }
    {
        runanywhere::v1::ModelRegistryRefreshResult result;
        ASSERT_TRUE(fixture.refresh(true, false, &result));
        ASSERT_EQ(result.warnings_size(), 0);
    }
    return 0;
}

int test_refresh_listing_warnings_order_deterministically() {
    ListingWarningLogCapture logs;
    RefreshWarningCollector collector;
    // Numeric rc order: PERMISSION_DENIED (-186) < FILE_READ_FAILED (-184)
    // < STORAGE_FULL (-181); collect in reverse path/rc order.
    ASSERT_TRUE(collector.add_listing_failure("/models/zeta", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(collector.add_listing_failure("/models/alpha", RAC_ERROR_STORAGE_FULL));
    ASSERT_TRUE(collector.add_listing_failure("/models/alpha", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(collector.add_listing_failure("/models/alpha", RAC_ERROR_FILE_READ_FAILED));
    report_refresh_listing_failure(&collector, "/models/beta", RAC_ERROR_STORAGE_FULL);

    collector.finalize();
    const auto& warnings = collector.warnings();
    ASSERT_EQ(warnings.size(), 5U);
    ASSERT_TRUE(listing_warning_matches(warnings[0], "/models/alpha", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(listing_warning_matches(warnings[1], "/models/alpha", RAC_ERROR_FILE_READ_FAILED));
    ASSERT_TRUE(listing_warning_matches(warnings[2], "/models/alpha", RAC_ERROR_STORAGE_FULL));
    ASSERT_TRUE(listing_warning_matches(warnings[3], "/models/beta", RAC_ERROR_STORAGE_FULL));
    ASSERT_TRUE(listing_warning_matches(warnings[4], "/models/zeta", RAC_ERROR_PERMISSION_DENIED));

    const std::vector<std::string> logged = logs.listing_warnings();
    ASSERT_EQ(logged.size(), warnings.size());
    for (size_t i = 0; i < warnings.size(); ++i) {
        ASSERT_TRUE(logged[i].rfind(warnings[i], 0) == 0);
    }

    const std::vector<std::string> expected = collector.warnings();
    collector.finalize();
    ASSERT_TRUE(collector.warnings() == expected);
    ASSERT_EQ(logs.listing_warnings().size(), expected.size());
    return 0;
}

int test_refresh_listing_warnings_dedup_and_ignore_missing() {
    RefreshWarningCollector collector;
    ASSERT_TRUE(collector.add_listing_failure("/models/a", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(!collector.add_listing_failure("/models/a", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(collector.add_listing_failure("/models/a", RAC_ERROR_FILE_READ_FAILED));
    ASSERT_TRUE(collector.add_listing_failure("/models/b", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(!collector.add_listing_failure("/models/a", RAC_ERROR_FILE_NOT_FOUND));
    ASSERT_TRUE(!collector.add_listing_failure("/models/a", RAC_ERROR_DIRECTORY_NOT_FOUND));

    report_refresh_listing_failure(&collector, "/models/a", RAC_ERROR_PERMISSION_DENIED);
    report_refresh_listing_failure(nullptr, "/models/c", RAC_ERROR_FILE_READ_FAILED);
    report_refresh_listing_failure(&collector, "/models/missing", RAC_ERROR_FILE_NOT_FOUND);

    collector.finalize();
    const auto& warnings = collector.warnings();
    ASSERT_EQ(warnings.size(), 3U);
    ASSERT_TRUE(listing_warning_matches(warnings[0], "/models/a", RAC_ERROR_PERMISSION_DENIED));
    ASSERT_TRUE(listing_warning_matches(warnings[1], "/models/a", RAC_ERROR_FILE_READ_FAILED));
    ASSERT_TRUE(listing_warning_matches(warnings[2], "/models/b", RAC_ERROR_PERMISSION_DENIED));

    RefreshWarningCollector empty;
    empty.finalize();
    ASSERT_TRUE(empty.warnings().empty());
    return 0;
}

int test_update_missing_and_invalid_bytes() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);

    runanywhere::v1::ModelInfo missing = build_minimal_update_proto("missing.test", "Missing");
    std::vector<uint8_t> missing_bytes;
    ASSERT_TRUE(serialize(missing, &missing_bytes));
    ASSERT_EQ(rac_model_registry_update_proto(registry, missing_bytes.data(), missing_bytes.size()),
              RAC_ERROR_NOT_FOUND);

    const uint8_t invalid[] = {0xff, 0xff, 0xff};
    ASSERT_EQ(rac_model_registry_register_proto(registry, invalid, sizeof(invalid)),
              RAC_ERROR_INVALID_FORMAT);

    uint8_t* out_bytes = reinterpret_cast<uint8_t*>(0x1);
    size_t out_size = 99;
    ASSERT_EQ(rac_model_registry_register_proto(registry, nullptr, 0), RAC_ERROR_INVALID_ARGUMENT);
    ASSERT_EQ(rac_model_registry_get_proto(registry, nullptr, &out_bytes, &out_size),
              RAC_ERROR_INVALID_ARGUMENT);
    ASSERT_EQ(rac_model_registry_list_proto(registry, nullptr, &out_size),
              RAC_ERROR_INVALID_ARGUMENT);

    runanywhere::v1::ModelQuery query;
    std::vector<uint8_t> query_bytes;
    ASSERT_TRUE(serialize_query(query, &query_bytes));
    ASSERT_EQ(rac_model_registry_query_proto(registry, nullptr, 0, &out_bytes, &out_size),
              RAC_SUCCESS);
    ASSERT_TRUE(out_bytes != nullptr);
    rac_model_registry_proto_free(out_bytes);
    out_bytes = reinterpret_cast<uint8_t*>(0x1);
    out_size = 99;
    ASSERT_EQ(
        rac_model_registry_query_proto(registry, invalid, sizeof(invalid), &out_bytes, &out_size),
        RAC_ERROR_INVALID_FORMAT);
    ASSERT_EQ(rac_model_registry_query_proto(registry, query_bytes.data(), query_bytes.size(),
                                             nullptr, &out_size),
              RAC_ERROR_INVALID_ARGUMENT);
    ASSERT_EQ(rac_model_registry_list_downloaded_proto(registry, nullptr, &out_size),
              RAC_ERROR_INVALID_ARGUMENT);

    rac_model_registry_destroy(registry);
    return 0;
}

#else

int test_proto_abi_reports_unavailable_without_protobuf() {
    rac_model_registry_handle_t registry = create_registry();
    ASSERT_TRUE(registry != nullptr);
    const uint8_t bytes[] = {0x00};
    ASSERT_EQ(rac_model_registry_register_proto(registry, bytes, sizeof(bytes)),
              RAC_ERROR_FEATURE_NOT_AVAILABLE);
    uint8_t* out = nullptr;
    size_t out_size = 0;
    ASSERT_EQ(rac_model_registry_query_proto(registry, bytes, sizeof(bytes), &out, &out_size),
              RAC_ERROR_FEATURE_NOT_AVAILABLE);
    ASSERT_EQ(rac_model_registry_list_downloaded_proto(registry, &out, &out_size),
              RAC_ERROR_FEATURE_NOT_AVAILABLE);
    rac_model_registry_destroy(registry);
    return 0;
}

#endif

}  // namespace

int main() {
    try {
        int failures = 0;

#define RUN(name)                                \
    do {                                         \
        std::printf("[ RUN  ] %s\n", #name);     \
        int rc = name();                         \
        if (rc == 0)                             \
            std::printf("[  OK  ] %s\n", #name); \
        else {                                   \
            std::printf("[ FAIL ] %s\n", #name); \
            ++failures;                          \
        }                                        \
    } while (0)

#ifdef RAC_HAVE_PROTOBUF
        RUN(test_full_field_round_trip_proto);
        RUN(test_expanded_proto_fields_survive_struct_state_updates);
        RUN(test_update_preserves_proto_only_fields);
        RUN(test_register_proto_preserves_proto_only_fields_on_resave);
        RUN(test_query_filters_and_downloaded_list_proto);
        RUN(test_remove_proto);
        RUN(test_unknown_probe_values_do_not_block_compatibility);
        RUN(test_canonical_result_shapes_and_typed_errors);
        RUN(test_update_missing_and_invalid_bytes);
        RUN(test_prune_missing_and_existing_single_files);
        RUN(test_prune_preserves_builtin_models);
        RUN(test_prune_preserves_directory_downloads_with_directory_blind_adapter);
        RUN(test_prune_preserves_nested_artifacts_and_inconclusive_reads);
        RUN(test_prune_incomplete_folders_and_stale_descriptor_paths);
        RUN(test_prune_empty_and_partial_only_directories);
        RUN(test_prune_serialization_failure_preserves_runtime_and_snapshot);
        RUN(test_prune_rechecks_same_path_concurrent_completion);
        RUN(test_prune_ignores_non_candidates_during_active_write);
        RUN(test_prune_reports_deferred_after_inconclusive_probe);
        RUN(test_refresh_rescan_missing_folders_stay_silent);
        RUN(test_refresh_rescan_models_root_listing_failure_warns);
        RUN(test_refresh_rescan_framework_listing_failure_dedups_across_phases);
        RUN(test_refresh_rescan_reports_each_listing_failure_shape);
        RUN(test_refresh_rescan_nested_unreadable_directory_reports_actual_path);
        RUN(test_refresh_rescan_healthy_sibling_survives_failed_sibling);
        RUN(test_refresh_rescan_prune_guard_preserves_model_on_listing_failure);
        RUN(test_refresh_rescan_warnings_coexist_and_do_not_leak_between_requests);
        RUN(test_refresh_listing_warnings_order_deterministically);
        RUN(test_refresh_listing_warnings_dedup_and_ignore_missing);
#else
        RUN(test_proto_abi_reports_unavailable_without_protobuf);
#endif

        std::printf("\n%d test(s) failed\n", failures);
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FATAL: %s\n", e.what());
        return 1;
    } catch (...) {
        return 1;
    }
}

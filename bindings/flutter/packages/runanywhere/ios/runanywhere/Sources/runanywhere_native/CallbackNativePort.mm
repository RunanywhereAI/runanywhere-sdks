/**
 * CallbackNativePort.mm
 *
 * The callbacks that commons keeps for the life of the process: log, SDK events,
 * download progress and telemetry.
 *
 * A Dart callback (`NativeCallable`, `Pointer.fromFunction`) dies with its
 * isolate. Commons stays in the process and keeps the pointer, so the next call
 * after the Flutter engine has ended aborts the app. These are plain C functions
 * that post to a Dart port instead. The Android half is
 * android/src/main/cpp/NativePortHelpers.cpp.
 */

#include <cstdint>
#include <cstring>

#include "runanywhere_native/RunAnywhereDartNativeApi.h"

namespace {

using DartPostCObjectFn = bool (*)(Dart_Port port_id, Dart_CObject* message);

// Where a process-wide callback posts to. Dart allocates it, passes it to commons
// as user_data and never frees it (see native_callback_port.dart), so it is
// still readable after its isolate has ended. A post to a port that is gone
// returns false, and there is nobody left to tell.
struct CallbackTarget {
    Dart_Port port;
    DartPostCObjectFn post;
};

Dart_CObject text_object(const char* text) {
    // Bytes, not kString: a log line that was cut inside a character is not valid
    // UTF-8, and Dart refuses such a string. The post copies the bytes.
    Dart_CObject object;
    object.type = Dart_CObject_kTypedData;
    object.value.as_typed_data.type = Dart_TypedData_kUint8;
    object.value.as_typed_data.length = static_cast<intptr_t>(std::strlen(text));
    object.value.as_typed_data.values = reinterpret_cast<const uint8_t*>(text);
    return object;
}

void post_wakeup(void* user_data) {
    const auto* target = static_cast<const CallbackTarget*>(user_data);
    if (!target) {
        return;
    }
    Dart_CObject message;
    message.type = Dart_CObject_kNull;
    (void)target->post(target->port, &message);
}

}  // namespace

// rac_platform_adapter_t::log
extern "C" void ra_flutter_log_native_port(int32_t level,
                                           const char* category,
                                           const char* message,
                                           void* user_data) {
    const auto* target = static_cast<const CallbackTarget*>(user_data);
    if (!target || !message) {
        return;
    }

    Dart_CObject level_object;
    level_object.type = Dart_CObject_kInt32;
    level_object.value.as_int32 = level;
    Dart_CObject category_object = text_object(category ? category : "");
    Dart_CObject message_object = text_object(message);

    Dart_CObject* values[] = {&level_object, &category_object, &message_object};
    Dart_CObject line;
    line.type = Dart_CObject_kArray;
    line.value.as_array.length = 3;
    line.value.as_array.values = values;
    (void)target->post(target->port, &line);
}

// Commons callbacks that carry proto bytes. The bytes are not passed on: Dart
// reads the queue that commons keeps, which holds its own copies.
extern "C" void ra_flutter_proto_wakeup_native_port(const uint8_t* /*proto_bytes*/,
                                                    size_t /*proto_size*/,
                                                    void* user_data) {
    post_wakeup(user_data);
}

// rac_telemetry_http_wakeup_callback_t
extern "C" void ra_flutter_wakeup_native_port(void* user_data) {
    post_wakeup(user_data);
}

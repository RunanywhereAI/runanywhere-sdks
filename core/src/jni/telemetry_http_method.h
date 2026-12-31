#ifndef RAC_JNI_TELEMETRY_HTTP_METHOD_H
#define RAC_JNI_TELEMETRY_HTTP_METHOD_H

namespace rac::jni {

/**
 * The onHttpRequest() of a telemetry callback, or null when it has none.
 *
 * Callbacks written before the batch id was added take four arguments. They can be called with
 * five as well: JNI reads as many as the method declares.
 */
template <typename Env, typename Class>
auto find_telemetry_http_method(Env* env, Class callback_class) {
    auto method = env->GetMethodID(callback_class, "onHttpRequest",
                                   "(Ljava/lang/String;Ljava/lang/String;IZI)V");
    if (method == nullptr) {
        env->ExceptionClear();  // the lookup throws, and no other JNI call may follow until then
        method = env->GetMethodID(callback_class, "onHttpRequest",
                                  "(Ljava/lang/String;Ljava/lang/String;IZ)V");
    }
    if (method == nullptr) {
        env->ExceptionClear();
    }
    return method;
}

}  // namespace rac::jni

#endif  // RAC_JNI_TELEMETRY_HTTP_METHOD_H

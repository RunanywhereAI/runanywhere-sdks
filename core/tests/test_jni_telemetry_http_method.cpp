/**
 * @file test_jni_telemetry_http_method.cpp
 * @brief Which onHttpRequest() the Kotlin telemetry callback is called through.
 *
 * A stand-in for JNIEnv, so it runs without a JDK. Like the real one, it throws when a class
 * has no such method, and it must not be asked again before the exception is cleared.
 */

#include <cstdio>
#include <string>
#include <vector>

#include "jni/telemetry_http_method.h"

namespace {

constexpr const char* kWithBatchId = "(Ljava/lang/String;Ljava/lang/String;IZI)V";
constexpr const char* kWithoutBatchId = "(Ljava/lang/String;Ljava/lang/String;IZ)V";

struct FakeClass {
    std::vector<std::string> signatures;  // of its onHttpRequest() methods
};

struct FakeEnv {
    bool exception_pending = false;
    bool called_with_exception = false;

    const std::string* GetMethodID(const FakeClass* cls, const char* name, const char* signature) {
        called_with_exception |= exception_pending;
        if (std::string(name) == "onHttpRequest") {
            for (const auto& candidate : cls->signatures) {
                if (candidate == signature)
                    return &candidate;
            }
        }
        exception_pending = true;
        return nullptr;
    }
    void ExceptionClear() { exception_pending = false; }
};

bool finds(const char* label, const FakeClass& cls, const char* expected) {
    FakeEnv env;
    const std::string* method = rac::jni::find_telemetry_http_method(&env, &cls);
    const bool found = expected == nullptr ? method == nullptr : method && *method == expected;
    const bool ok = found && !env.exception_pending && !env.called_with_exception;
    std::fprintf(ok ? stdout : stderr, "  %s: %s\n", ok ? "ok" : "FAIL", label);
    return ok;
}

}  // namespace

int main() {
    bool ok = finds("a callback that takes the batch id", {{kWithBatchId}}, kWithBatchId);
    ok &= finds("one from before the batch id", {{kWithoutBatchId}}, kWithoutBatchId);
    ok &= finds("the one with the batch id when there are both", {{kWithoutBatchId, kWithBatchId}},
                kWithBatchId);
    ok &= finds("none in an object without the method", {{"()V"}}, nullptr);
    return ok ? 0 : 1;
}

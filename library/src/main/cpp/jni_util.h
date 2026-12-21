#pragma once

#include <jni.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ghostty_android {

void setJavaVm(JavaVM* vm);

JNIEnv* currentEnv();

jstring newStringFromUtf8(JNIEnv* env, std::string_view utf8);
std::string utf8FromString(JNIEnv* env, jstring string);

jbyteArray newByteArray(JNIEnv* env, const void* data, size_t length);

bool clearException(JNIEnv* env, const char* where);

class ScopedLocalRef {
 public:
  ScopedLocalRef(JNIEnv* env, jobject ref) : env_(env), ref_(ref) {}
  ~ScopedLocalRef() {
    if (ref_ != nullptr) env_->DeleteLocalRef(ref_);
  }
  ScopedLocalRef(const ScopedLocalRef&) = delete;
  ScopedLocalRef& operator=(const ScopedLocalRef&) = delete;
  jobject get() const { return ref_; }

 private:
  JNIEnv* env_;
  jobject ref_;
};

constexpr const char* kLogTag = "libghostty";

}

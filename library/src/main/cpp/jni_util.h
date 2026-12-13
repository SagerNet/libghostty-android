#pragma once

#include <jni.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ghostty_android {

void setJavaVm(JavaVM* vm);

// Returns the JNIEnv of the calling thread, attaching it as a daemon thread on
// first use. The thread is detached automatically when it exits.
JNIEnv* currentEnv();

// Java strings cross the boundary as standard UTF-8 here; JNI's NewStringUTF and
// GetStringUTFChars use modified UTF-8, which cannot carry supplementary
// characters.
jstring newStringFromUtf8(JNIEnv* env, std::string_view utf8);
std::string utf8FromString(JNIEnv* env, jstring string);

jbyteArray newByteArray(JNIEnv* env, const void* data, size_t length);

// Clears and logs a pending exception; returns true if there was one.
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

}  // namespace ghostty_android

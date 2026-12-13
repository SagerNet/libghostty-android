#include <jni.h>
#include <android/log.h>

#include "jni_registry.h"
#include "jni_util.h"

using namespace ghostty_android;

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
  setJavaVm(vm);
  if (!registerSessionNatives(env) || !registerRendererNatives(env)) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "native registration failed");
    return JNI_ERR;
  }
  return JNI_VERSION_1_6;
}

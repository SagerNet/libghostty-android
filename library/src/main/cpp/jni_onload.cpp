#include <jni.h>
#include <ghostty/vt.h>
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
  if (ghostty_sys_set(GHOSTTY_SYS_OPT_DECODE_PNG,
                      reinterpret_cast<const void*>(&ghostty_sys_decode_png_wuffs)) != GHOSTTY_SUCCESS) {
    return JNI_ERR;
  }
  return JNI_VERSION_1_6;
}

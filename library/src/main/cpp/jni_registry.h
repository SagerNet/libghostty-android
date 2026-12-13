#pragma once

#include <jni.h>

namespace ghostty_android {

// Each registers the natives of one Kotlin holder and caches the class and
// method ids its module calls back into. Called once from JNI_OnLoad.
bool registerSessionNatives(JNIEnv* env);
bool registerRendererNatives(JNIEnv* env);

}  // namespace ghostty_android

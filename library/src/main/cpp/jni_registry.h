#pragma once

#include <jni.h>

namespace ghostty_android {

bool registerSessionNatives(JNIEnv* env);
bool registerRendererNatives(JNIEnv* env);

}

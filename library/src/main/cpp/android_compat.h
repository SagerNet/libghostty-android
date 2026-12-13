#pragma once

#include <android/choreographer.h>
#include <android/native_window.h>

#include <cstdint>

namespace ghostty_android {

// NDK entry points newer than minSdk 21, resolved once with dlsym. A null
// member means the running platform lacks it.
struct AndroidCompat {
  AChoreographer* (*choreographerGetInstance)();
  void (*choreographerPostFrameCallback64)(AChoreographer*, AChoreographer_frameCallback64,
                                           void*);
  void (*choreographerPostFrameCallback)(AChoreographer*, AChoreographer_frameCallback, void*);
  int32_t (*windowSetFrameRate)(ANativeWindow*, float, int8_t);

  static const AndroidCompat& get();
};

}  // namespace ghostty_android

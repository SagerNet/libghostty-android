#pragma once

#include <android/choreographer.h>
#include <android/native_window.h>

#include <cstdint>

namespace ghostty_android {

struct AndroidCompat {
  AChoreographer* (*choreographerGetInstance)();
  void (*choreographerPostFrameCallback64)(AChoreographer*, AChoreographer_frameCallback64,
                                           void*);
  void (*choreographerPostFrameCallback)(AChoreographer*, AChoreographer_frameCallback, void*);
  int32_t (*windowSetFrameRate)(ANativeWindow*, float, int8_t);

  static const AndroidCompat& get();
};

}

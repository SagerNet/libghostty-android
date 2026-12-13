#include "android_compat.h"

#include <dlfcn.h>

namespace ghostty_android {

namespace {

template <typename T>
T resolve(const char* name) {
  return reinterpret_cast<T>(dlsym(RTLD_DEFAULT, name));
}

AndroidCompat load() {
  AndroidCompat compat{};
  compat.choreographerGetInstance =
      resolve<decltype(compat.choreographerGetInstance)>("AChoreographer_getInstance");
  compat.choreographerPostFrameCallback64 =
      resolve<decltype(compat.choreographerPostFrameCallback64)>(
          "AChoreographer_postFrameCallback64");
  compat.choreographerPostFrameCallback =
      resolve<decltype(compat.choreographerPostFrameCallback)>(
          "AChoreographer_postFrameCallback");
  compat.windowSetFrameRate =
      resolve<decltype(compat.windowSetFrameRate)>("ANativeWindow_setFrameRate");
  return compat;
}

}  // namespace

const AndroidCompat& AndroidCompat::get() {
  static const AndroidCompat compat = load();
  return compat;
}

}  // namespace ghostty_android

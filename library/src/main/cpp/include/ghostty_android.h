#ifndef GHOSTTY_ANDROID_H
#define GHOSTTY_ANDROID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

__attribute__((visibility("default"))) void ghostty_android_session_feed(int64_t handle,
                                                                         const uint8_t* data,
                                                                         size_t len);

#ifdef __cplusplus
}
#endif

#endif

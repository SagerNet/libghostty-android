#ifndef GHOSTTY_ANDROID_H
#define GHOSTTY_ANDROID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Exported by libghostty_android.so for other native libraries in the same
 * process. `handle` is GhosttyTerminalSession.nativeHandle; it stays valid until
 * GhosttyTerminalSession.close() is called, and callers must stop feeding
 * before that. Equivalent to GhosttyTerminalSession.feedOutput from any thread;
 * crossing the backlog high watermark calls the BacklogListener on the calling
 * thread, which is attached to the JVM for that.
 */
__attribute__((visibility("default"))) void ghostty_android_session_feed(int64_t handle,
                                                                         const uint8_t* data,
                                                                         size_t len);

#ifdef __cplusplus
}
#endif

#endif

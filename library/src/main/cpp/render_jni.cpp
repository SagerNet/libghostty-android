#include <jni.h>

#include "glyph_cache.h"
#include "jni_registry.h"
#include "jni_util.h"
#include "render_thread.h"
#include "session_native.h"

namespace ghostty_android {

namespace {

constexpr const char* kRendererNativeClass = "io/github/sagernet/libghostty/RendererNative";

NativeRenderer* renderer(jlong handle) { return reinterpret_cast<NativeRenderer*>(handle); }

jlong create(JNIEnv*, jclass) {
  uiThread.assertCurrent();
  return reinterpret_cast<jlong>(NativeRenderer::create());
}

void destroy(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  renderer(handle)->destroy();
}

void setSession(JNIEnv*, jclass, jlong handle, jlong session) {
  uiThread.assertCurrent();
  renderer(handle)->setSession(session ? *reinterpret_cast<SessionHandle*>(session) : nullptr);
}

void setSurface(JNIEnv* env, jclass, jlong handle, jobject surface) {
  uiThread.assertCurrent();
  renderer(handle)->setSurface(env, surface);
}

void nativeSetFont(JNIEnv* env, jclass, jlong handle, jobject rasterizer, jint fontKey,
                   jint cellWidth, jint cellHeight, jint baseline, jint underlinePosition,
                   jint underlineThickness, jint strikethroughPosition, jint strikethroughThickness,
                   jfloat capHeight, jint leftPx, jint topPx, jfloat pinchScale) {
  uiThread.assertCurrent();
  const CellMetrics metrics{cellWidth, cellHeight, baseline, underlinePosition, underlineThickness,
                            strikethroughPosition, strikethroughThickness, capHeight};
  renderer(handle)->setFont(std::make_unique<GlyphRasterizerBridge>(env, rasterizer, fontKey, metrics),
                            leftPx, topPx, pinchScale);
}

void setPadding(JNIEnv*, jclass, jlong handle, jint leftPx, jint topPx) {
  uiThread.assertCurrent();
  renderer(handle)->setPadding(leftPx, topPx);
}

void setVisible(JNIEnv*, jclass, jlong handle, jboolean visible) {
  uiThread.assertCurrent();
  renderer(handle)->setVisible(visible);
}

void setFocused(JNIEnv*, jclass, jlong handle, jboolean focused) {
  uiThread.assertCurrent();
  renderer(handle)->setFocused(focused);
}

void setPreedit(JNIEnv* env, jclass, jlong handle, jstring text, jint cursor) {
  uiThread.assertCurrent();
  renderer(handle)->setPreedit(utf8FromString(env, text), cursor);
}

void setViewportShift(JNIEnv*, jclass, jlong handle, jint px) {
  uiThread.assertCurrent();
  renderer(handle)->setViewportShift(px);
}

void scrollBy(JNIEnv*, jclass, jlong handle, jfloat deltaPx) {
  uiThread.assertCurrent();
  renderer(handle)->scrollBy(deltaPx);
}

void fling(JNIEnv*, jclass, jlong handle, jfloat velocityPxPerSecond) {
  uiThread.assertCurrent();
  renderer(handle)->fling(velocityPxPerSecond);
}

void releaseScroll(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  renderer(handle)->releaseScroll();
}

void stopScroll(JNIEnv*, jclass, jlong handle) {
  uiThread.assertCurrent();
  renderer(handle)->stopScroll();
}

jlong scrollState(JNIEnv*, jclass, jlong handle) { return static_cast<jlong>(renderer(handle)->scrollState()); }

void setPinchScale(JNIEnv*, jclass, jlong handle, jfloat scale) {
  uiThread.assertCurrent();
  renderer(handle)->setPinchScale(scale);
}

void setFrameRatePolicy(JNIEnv*, jclass, jlong handle, jboolean interacting,
                        jfloat maxFrameRate) {
  uiThread.assertCurrent();
  renderer(handle)->setFrameRatePolicy(interacting, maxFrameRate);
}

void requestFrame(JNIEnv*, jclass, jlong handle) { renderer(handle)->requestFrame(); }

void trimMemory(JNIEnv*, jclass, jint level) { NativeRenderer::trimMemory(level); }

#define NATIVE(name, signature) \
  JNINativeMethod { #name, signature, reinterpret_cast<void*>(&name) }

const JNINativeMethod kMethods[] = {
    NATIVE(create, "()J"),
    NATIVE(destroy, "(J)V"),
    NATIVE(setSession, "(JJ)V"),
    NATIVE(setSurface, "(JLandroid/view/Surface;)V"),
    NATIVE(nativeSetFont, "(JLio/github/sagernet/libghostty/GlyphRasterizer;IIIIIIIIFIIF)V"),
    NATIVE(commitGlyphBatch, "(JLandroid/graphics/Bitmap;II[I[I[I[I[I[I)Z"),
    NATIVE(setPadding, "(JII)V"),
    NATIVE(setVisible, "(JZ)V"),
    NATIVE(setFocused, "(JZ)V"),
    NATIVE(setPreedit, "(JLjava/lang/String;I)V"),
    NATIVE(setViewportShift, "(JI)V"),
    NATIVE(scrollBy, "(JF)V"),
    NATIVE(fling, "(JF)V"),
    NATIVE(releaseScroll, "(J)V"),
    NATIVE(stopScroll, "(J)V"),
    NATIVE(scrollState, "(J)J"),
    NATIVE(setPinchScale, "(JF)V"),
    NATIVE(setFrameRatePolicy, "(JZF)V"),
    NATIVE(requestFrame, "(J)V"),
    NATIVE(trimMemory, "(I)V"),
};

#undef NATIVE

}

bool registerRendererNatives(JNIEnv* env) {
  jclass holder = env->FindClass(kRendererNativeClass);
  if (holder == nullptr) return false;
  const bool registered =
      env->RegisterNatives(holder, kMethods, sizeof(kMethods) / sizeof(kMethods[0])) == JNI_OK;
  env->DeleteLocalRef(holder);
  return registered && registerGlyphRasterizer(env);
}

}

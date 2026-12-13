#include "jni_util.h"

#include <android/log.h>
#include <pthread.h>

#include <vector>

namespace ghostty_android {

namespace {

JavaVM* gVm = nullptr;
pthread_key_t gDetachKey;
pthread_once_t gDetachKeyOnce = PTHREAD_ONCE_INIT;

void detachThread(void*) { gVm->DetachCurrentThread(); }

void createDetachKey() { pthread_key_create(&gDetachKey, detachThread); }

void appendUtf16(std::u16string& out, uint32_t cp) {
  if (cp < 0x10000) {
    out.push_back(static_cast<char16_t>(cp));
  } else {
    cp -= 0x10000;
    out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
    out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
  }
}

void appendUtf8(std::string& out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

}  // namespace

void setJavaVm(JavaVM* vm) { gVm = vm; }

JNIEnv* currentEnv() {
  JNIEnv* env = nullptr;
  if (gVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) return env;
  JavaVMAttachArgs args{JNI_VERSION_1_6, "libghostty", nullptr};
  if (gVm->AttachCurrentThreadAsDaemon(&env, &args) != JNI_OK) return nullptr;
  pthread_once(&gDetachKeyOnce, createDetachKey);
  pthread_setspecific(gDetachKey, env);
  return env;
}

jstring newStringFromUtf8(JNIEnv* env, std::string_view utf8) {
  std::u16string utf16;
  utf16.reserve(utf8.size());
  const auto* p = reinterpret_cast<const uint8_t*>(utf8.data());
  const auto* end = p + utf8.size();
  while (p < end) {
    const uint8_t lead = *p;
    uint32_t cp;
    size_t extra;
    uint32_t min;
    if (lead < 0x80) {
      cp = lead;
      extra = 0;
      min = 0;
    } else if ((lead & 0xE0) == 0xC0) {
      cp = lead & 0x1F;
      extra = 1;
      min = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
      cp = lead & 0x0F;
      extra = 2;
      min = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
      cp = lead & 0x07;
      extra = 3;
      min = 0x10000;
    } else {
      utf16.push_back(u'�');
      p++;
      continue;
    }
    if (static_cast<size_t>(end - p) <= extra) {
      utf16.push_back(u'�');
      break;
    }
    bool valid = true;
    for (size_t i = 1; i <= extra; i++) {
      if ((p[i] & 0xC0) != 0x80) {
        valid = false;
        break;
      }
      cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (!valid || cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      utf16.push_back(u'�');
      p++;
      continue;
    }
    appendUtf16(utf16, cp);
    p += extra + 1;
  }
  return env->NewString(reinterpret_cast<const jchar*>(utf16.data()),
                        static_cast<jsize>(utf16.size()));
}

std::string utf8FromString(JNIEnv* env, jstring string) {
  std::string out;
  if (string == nullptr) return out;
  const jsize length = env->GetStringLength(string);
  const jchar* chars = env->GetStringCritical(string, nullptr);
  if (chars == nullptr) return out;
  out.reserve(static_cast<size_t>(length));
  for (jsize i = 0; i < length; i++) {
    uint32_t cp = chars[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < length && chars[i + 1] >= 0xDC00 &&
        chars[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (chars[i + 1] - 0xDC00);
      i++;
    } else if (cp >= 0xD800 && cp <= 0xDFFF) {
      cp = 0xFFFD;
    }
    appendUtf8(out, cp);
  }
  env->ReleaseStringCritical(string, chars);
  return out;
}

jbyteArray newByteArray(JNIEnv* env, const void* data, size_t length) {
  jbyteArray array = env->NewByteArray(static_cast<jsize>(length));
  if (array != nullptr && length > 0) {
    env->SetByteArrayRegion(array, 0, static_cast<jsize>(length),
                            static_cast<const jbyte*>(data));
  }
  return array;
}

bool clearException(JNIEnv* env, const char* where) {
  if (!env->ExceptionCheck()) return false;
  __android_log_print(ANDROID_LOG_ERROR, kLogTag, "exception in %s", where);
  env->ExceptionDescribe();
  env->ExceptionClear();
  return true;
}

}  // namespace ghostty_android

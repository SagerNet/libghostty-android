#pragma once

#include <mutex>

#if defined(__clang__)
#define GA_THREAD_ANNOTATION(x) __attribute__((x))
#else
#define GA_THREAD_ANNOTATION(x)
#endif

#define CAPABILITY(x) GA_THREAD_ANNOTATION(capability(x))
#define SCOPED_CAPABILITY GA_THREAD_ANNOTATION(scoped_lockable)
#define GUARDED_BY(x) GA_THREAD_ANNOTATION(guarded_by(x))
#define PT_GUARDED_BY(x) GA_THREAD_ANNOTATION(pt_guarded_by(x))
#define ACQUIRED_BEFORE(...) GA_THREAD_ANNOTATION(acquired_before(__VA_ARGS__))
#define ACQUIRED_AFTER(...) GA_THREAD_ANNOTATION(acquired_after(__VA_ARGS__))
#define REQUIRES(...) GA_THREAD_ANNOTATION(requires_capability(__VA_ARGS__))
#define ACQUIRE(...) GA_THREAD_ANNOTATION(acquire_capability(__VA_ARGS__))
#define RELEASE(...) GA_THREAD_ANNOTATION(release_capability(__VA_ARGS__))
#define TRY_ACQUIRE(...) GA_THREAD_ANNOTATION(try_acquire_capability(__VA_ARGS__))
#define EXCLUDES(...) GA_THREAD_ANNOTATION(locks_excluded(__VA_ARGS__))
#define ASSERT_CAPABILITY(x) GA_THREAD_ANNOTATION(assert_capability(x))
#define RETURN_CAPABILITY(x) GA_THREAD_ANNOTATION(lock_returned(x))
#define NO_THREAD_SAFETY_ANALYSIS GA_THREAD_ANNOTATION(no_thread_safety_analysis)

namespace ghostty_android {

class CAPABILITY("mutex") Mutex {
 public:
  void lock() ACQUIRE() { mutex_.lock(); }
  void unlock() RELEASE() { mutex_.unlock(); }
  bool try_lock() TRY_ACQUIRE(true) { return mutex_.try_lock(); }

 private:
  std::mutex mutex_;
};

class SCOPED_CAPABILITY MutexLock {
 public:
  explicit MutexLock(Mutex& mutex) ACQUIRE(mutex) : mutex_(mutex) { mutex_.lock(); }
  ~MutexLock() RELEASE() {
    if (locked_) mutex_.unlock();
  }
  void unlock() RELEASE() {
    mutex_.unlock();
    locked_ = false;
  }
  MutexLock(const MutexLock&) = delete;
  MutexLock& operator=(const MutexLock&) = delete;

 private:
  Mutex& mutex_;
  bool locked_ = true;
};

// A capability held by exactly one thread for its whole life. Entry points
// running on that thread call assertCurrent() once; functions confined to the
// thread declare REQUIRES(role).
class CAPABILITY("role") ThreadRole {
 public:
  void assertCurrent() const ASSERT_CAPABILITY(this) {}
};

// The Android main thread.
inline ThreadRole uiThread;

}  // namespace ghostty_android

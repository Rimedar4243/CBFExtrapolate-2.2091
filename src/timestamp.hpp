#pragma once

#include <Geode/platform/cplatform.h>

using TimestampType = double;

#ifdef GEODE_IS_WINDOWS

#include <Geode/Geode.hpp>

inline LARGE_INTEGER freq = []() {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  return f;
}();

inline TimestampType getCurrentTimestamp() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<TimestampType>(t.QuadPart) /
         static_cast<TimestampType>(freq.QuadPart);
}

#elif defined(GEODE_IS_ANDROID)

#include <time.h>

inline TimestampType getCurrentTimestamp() {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (double)now.tv_sec + ((double)now.tv_nsec / 1'000'000'000.0);
}

#elif defined(GEODE_IS_MACOS) || defined(GEODE_IS_IOS)

#include <time.h>

inline TimestampType getCurrentTimestamp() {
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1'000'000'000.0;
}

#endif

#include <Geode/Geode.hpp>
#include <cmath>

#ifdef GEODE_IS_ANDROID
#include <Geode/cocos/platform/android/jni/JniHelper.h>
#endif

// GD stamps clicks and touches with its own platform clock, which need not be
// the clock above. Adding this offset maps such a timestamp onto
// getCurrentTimestamp(). Only the drawn prediction uses it; GD keeps its own
// timestamps. Called only for a click whose timestamp does not fit the mod's
// clock, not every frame. Not used on macOS and iOS: there the offset is 0,
// and such a click is taken as made just now.
inline TimestampType inputClockOffset() {
#if defined(GEODE_IS_MACOS) || defined(GEODE_IS_IOS)
  return 0.0;
#else
#ifdef GEODE_IS_ANDROID
  // on Android GD's clock lives in JniHelper; CCEGLViewProtocol's is not
  // exported by the game's library
  double platform = cocos2d::JniHelper::getPlatformTimestamp();
#else
  auto view = cocos2d::CCEGLView::get();
  if (!view) {
    return 0.0;
  }
  double platform = view->getPlatformTimestamp();
#endif
  double offset = getCurrentTimestamp() - platform;
  return std::isfinite(offset) ? offset : 0.0;
#endif
}

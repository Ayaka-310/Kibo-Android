#pragma once

// 可移植日志：Android 走 logcat(tag=Kibo) **并且** 追加到 code_cache/kibo/kibo.log
// （蓝原/ACE 环境下该进程的 logcat 往往拿不到，文件日志是唯一可靠的观测手段）。
#if defined(__ANDROID__)
#include <android/log.h>

namespace kibo {
// level 用 ANDROID_LOG_*；同时写 logcat 与 /data/user/0/<包名>/code_cache/kibo/kibo.log
void logf(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
}  // namespace kibo

#define KIBO_TAG "Kibo"
#define LOGI(...) kibo::logf(ANDROID_LOG_INFO, __VA_ARGS__)
#define LOGW(...) kibo::logf(ANDROID_LOG_WARN, __VA_ARGS__)
#define LOGE(...) kibo::logf(ANDROID_LOG_ERROR, __VA_ARGS__)
#define LOGD(...) kibo::logf(ANDROID_LOG_DEBUG, __VA_ARGS__)
#else
#include <cstdio>
#define KIBO_TAG "Kibo"
#define KIBO_DESKTOP_LOG(level, ...)                     \
  do {                                                   \
    std::fprintf(stderr, "[" KIBO_TAG "/" level "] ");   \
    std::fprintf(stderr, __VA_ARGS__);                   \
    std::fprintf(stderr, "\n");                          \
  } while (0)
#define LOGI(...) KIBO_DESKTOP_LOG("I", __VA_ARGS__)
#define LOGW(...) KIBO_DESKTOP_LOG("W", __VA_ARGS__)
#define LOGE(...) KIBO_DESKTOP_LOG("E", __VA_ARGS__)
#define LOGD(...) KIBO_DESKTOP_LOG("D", __VA_ARGS__)
#endif

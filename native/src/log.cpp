// logf：logcat + 文件双写。
// 蓝原进程里 logcat 基本拿不到我们的 tag（ACE/TSS 环境），所以文件日志是主观测渠道：
//   /data/user/0/<包名>/code_cache/kibo/kibo.log（应用私有目录，游戏 uid 可写）
#include "log.hpp"

#if defined(__ANDROID__)
#include <android/log.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace kibo {
namespace {

std::mutex g_mu;
int g_fd = -1;
bool g_inited = false;

std::string PackageName() {
  FILE* f = std::fopen("/proc/self/cmdline", "rb");
  if (f == nullptr) return std::string();
  char buf[256] = {0};
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  if (n == 0) return std::string();
  std::string s(buf, n);
  const size_t colon = s.find(':');
  if (colon != std::string::npos) s.resize(colon);
  return s;
}

namespace {
// 每行日志带时间戳：HH:MM:SS.mmm（手机本地时间）
void NowStamp(char* out, size_t cap) {
  struct timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  struct tm tmv{};
  localtime_r(&ts.tv_sec, &tmv);
  std::snprintf(out, cap, "%02d:%02d:%02d.%03d", tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                static_cast<int>(ts.tv_nsec / 1000000));
}
}  // namespace

void InitLocked() {
  if (g_inited) return;
  g_inited = true;
  const std::string pkg = PackageName();
  if (pkg.empty()) return;
  char dir[320];
  std::snprintf(dir, sizeof(dir), "/data/user/0/%s/code_cache/kibo", pkg.c_str());
  std::string cmd = std::string("mkdir -p '") + dir + "' 2>/dev/null";
  (void)system(cmd.c_str());
  char path[384];
  std::snprintf(path, sizeof(path), "%s/kibo.log", dir);
  g_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
}

}  // namespace

void logf(int level, const char* fmt, ...) {
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  __android_log_print(level, KIBO_TAG, "%s", msg);
  std::lock_guard<std::mutex> lk(g_mu);
  InitLocked();
  if (g_fd < 0) return;
  {
    static bool banner = false;
    if (!banner) {
      banner = true;
      char st[32];
      NowStamp(st, sizeof(st));
      char head[160];
      const int hn = std::snprintf(head, sizeof(head),
                                   "\n==== Kibo session start %s pid=%d ====\n", st,
                                   static_cast<int>(getpid()));
      if (hn > 0) {
        ssize_t ig = write(g_fd, head, static_cast<size_t>(hn));
        (void)ig;
      }
    }
  }
  const char* lv = (level == ANDROID_LOG_ERROR) ? "E"
                   : (level == ANDROID_LOG_WARN) ? "W"
                   : (level == ANDROID_LOG_DEBUG) ? "D"
                                                 : "I";
  char stamp[32];
  NowStamp(stamp, sizeof(stamp));
  char line[1280];
  const int n = std::snprintf(line, sizeof(line), "[%s][%s] %s\n", stamp, lv, msg);
  if (n > 0) {
    ssize_t ignored = write(g_fd, line, static_cast<size_t>(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
    (void)ignored;
  }
}

}  // namespace kibo
#endif

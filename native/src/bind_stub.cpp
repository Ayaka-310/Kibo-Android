// 空实现（Lead 维护）：RVA 表/游戏进程未就绪时，功能层按"不可用"处理，绝不崩。
#include "kibo/game_api.hpp"

#include <android/log.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

namespace kibo {
namespace game {
namespace {
std::map<std::string, bool (*)()>& Registry() {
  static std::map<std::string, bool (*)()> r;
  return r;
}
}  // namespace

__attribute__((weak)) bool Ready() { return false; }
__attribute__((weak)) void* Method(const char*, int) { return nullptr; }
__attribute__((weak)) uintptr_t FieldOffset(const char*) { return 0; }
__attribute__((weak)) bool HasField(const char*) { return false; }

void RegisterFeature(const char* control_id, bool (*available)()) {
  if (control_id && *control_id) Registry()[control_id] = available;
}
bool FeatureAvailable(const char* control_id) {
  if (!control_id || !*control_id) return false;
  auto it = Registry().find(control_id);
  if (it == Registry().end() || it->second == nullptr) return false;
  return it->second();
}

__attribute__((weak)) void LogInfo(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  __android_log_print(3 /* ANDROID_LOG_DEBUG */, "Kibo", "%s", buf);
}

}  // namespace game
}  // namespace kibo

// 游戏进程 native 入口（native/src/game）。
//
// 两条进入路径，都收敛到 StartInternal()（幂等）：
//   1) JNI_OnLoad -> kibo::game::OnJniLoad(vm)（native_bridge.cpp 弱符号调用，
//      只有当前进程是三个游戏包之一时才真正初始化；悬浮窗进程直接 return）；
//   2) Java com.kibo.module.NativeEntry.nativeStart(pkg)（KiboEntry 在目标包
//      Activity 起来后显式调用，作为兜底/确认）。
//
// 初始化内容：读 /proc/self/maps 的 libil2cpp.so 基址/尺寸 + 后台线程打
// "[Kibo] game native ready base=0x..." + 起抽象 socket 服务 kibo.<pkg>。
#include "game.hpp"

#include <link.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "features/driver_egl.hpp"
#include "features/driver_present.hpp"
#include "ipc_server.hpp"
#include "kibo/aceshield.hpp"
#include "json.hpp"
#include "features/world/world_features.hpp"
#include "kibo/features.hpp"
#include "kibo/lua.hpp"
#include "log.hpp"
#include "names/rva_db.hpp"
#ifdef KIBO_HOOKPROBE
#include "hook/probe.hpp"
#endif

namespace kibo {
namespace game {
namespace {

const char* kTargetPackages[] = {
    "com.manjuu.promilia",
    "com.manjuu.promilia.bilibili",
    "com.jimi.azurpromilia",
};

constexpr int kWaitLibMs = 120000;  // Unity 在 Activity.onCreate 里才 dlopen libil2cpp.so

struct LibMap {
  bool found = false;
  uint64_t base = 0;
  uint64_t size = 0;
  std::string path;
};

std::mutex g_mu;
JavaVM* g_vm = nullptr;
std::string g_pkg;
bool g_started = false;
bool g_ready = false;
LibMap g_lib;
uint64_t g_t0_ms = 0;
std::atomic<bool> g_ready_logged{false};

// 功能 tick 线程状态（rva_init.cpp 的 150ms 后台线程）。
std::atomic<bool> g_tick_running{false};
std::atomic<int> g_tick_interval_ms{150};
// features::AvailableJson() 只有一个全局缓存，多 IPC 客户端线程同时取会竞争，这里串行化。
std::mutex g_avail_mu;

uint64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

// /proc/self/maps 里找某个 so：基址=首段起点，尺寸=末段终点-基址，路径取首段路径。
LibMap ReadLibMap(const char* soname) {
  LibMap m;
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return m;
  char line[1024];
  uint64_t hi_last = 0;
  while (fgets(line, sizeof(line), f)) {
    if (strstr(line, soname) == nullptr) continue;
    unsigned long long lo = 0, hi = 0;
    if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
    if (!m.found) {
      m.found = true;
      m.base = static_cast<uint64_t>(lo);
      const char* slash = strchr(line, '/');
      if (slash) {
        std::string s(slash);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        static const char* kDeleted = " (deleted)";
        const size_t dl = strlen(kDeleted);
        if (s.size() > dl && s.compare(s.size() - dl, dl, kDeleted) == 0) s.resize(s.size() - dl);
        m.path = s;
      }
    }
    hi_last = static_cast<uint64_t>(hi);
  }
  fclose(f);
  if (m.found) m.size = hi_last - m.base;
  return m;
}

// dl_iterate_phdr 兜底：extractNativeLibs=false 时 libil2cpp.so 映射自 base.apk，
// /proc/self/maps 里只有 apk 路径、没有 soname；phdr 的 dlpi_name 带 "libil2cpp.so"。
struct PhdrSearch {
  const char* soname;
  LibMap out;
};

int PhdrCallback(struct dl_phdr_info* info, size_t, void* data) {
  PhdrSearch* s = static_cast<PhdrSearch*>(data);
  if (info == nullptr || info->dlpi_name == nullptr) return 0;
  if (strstr(info->dlpi_name, s->soname) == nullptr) return 0;
  uint64_t min_vaddr = static_cast<uint64_t>(-1);
  uint64_t max_end = 0;
  bool has_load = false;
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr)& ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD) continue;
    has_load = true;
    if (ph.p_vaddr < min_vaddr) min_vaddr = ph.p_vaddr;
    const uint64_t end = static_cast<uint64_t>(ph.p_vaddr) + ph.p_memsz;
    if (end > max_end) max_end = end;
  }
  if (!has_load) return 0;
  s->out.found = true;
  s->out.base = static_cast<uint64_t>(info->dlpi_addr) + min_vaddr;
  s->out.size = max_end - min_vaddr;
  s->out.path = info->dlpi_name;
  return 1;  // 命中即停
}

// 先按 /proc/self/maps 找，找不到再走 dl_iterate_phdr。
LibMap FindLib(const char* soname) {
  LibMap m = ReadLibMap(soname);
  if (m.found) return m;
  PhdrSearch s{soname, LibMap()};
  dl_iterate_phdr(PhdrCallback, &s);
  return s.out;
}

// /proc/self/cmdline 第一段（进程名，游戏主进程 == 包名）。
std::string SelfCmdline() {
  std::string out;
  FILE* f = fopen("/proc/self/cmdline", "rb");
  if (!f) return out;
  char buf[256];
  size_t n = fread(buf, 1, sizeof(buf), f);
  fclose(f);
  for (size_t i = 0; i < n; i++) {
    if (buf[i] == '\0') break;
    out.push_back(buf[i]);
  }
  return out;
}

bool IsTargetPackage(const std::string& pkg) {
  for (const char* t : kTargetPackages) {
    if (pkg == t) return true;
  }
  return false;
}

// 只在第一次找到 libil2cpp.so 时打一行成功日志（ready 线程和 IPC 查询谁先到都算）。
void LogReadyOnce(const LibMap& m, const std::string& pkg) {
  if (g_ready_logged.exchange(true)) return;
  LOGI("[Kibo] game native ready base=0x%llx size=0x%llx path=%s pid=%d pkg=%s",
       static_cast<unsigned long long>(m.base), static_cast<unsigned long long>(m.size),
       m.path.c_str(), static_cast<int>(getpid()), pkg.c_str());
}

// 读取 lib 信息；已找到则复用，没找到就重读 maps（游戏可能在 start 之后才 dlopen）。
bool RefreshLibLocked() {
  if (g_ready) return true;
  LibMap m = FindLib("libil2cpp.so");
  if (!m.found) return false;
  g_lib = m;
  g_ready = true;
  return true;
}

void WaitLibThread(std::string pkg) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWaitLibMs);
  for (;;) {
    LibMap m;
    bool ready = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      ready = RefreshLibLocked();
      if (ready) m = g_lib;
    }
    if (ready) {
      LogReadyOnce(m, pkg);
      return;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      LOGW("[Kibo] game native not ready: libil2cpp.so not in /proc/self/maps (%d ms)",
           kWaitLibMs);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

// 幂等启动：IPC 服务 + 等 libil2cpp 的后台线程。
bool StartInternal(const std::string& pkg) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_started) return true;
    g_started = true;
    g_pkg = pkg;
    g_t0_ms = NowMs();
  }
  LOGI("[Kibo] game native start pkg=%s pid=%d", pkg.c_str(), static_cast<int>(getpid()));
  // 反检测第一层：屏蔽 ACE 的 SIGKILL 自毁路径（只改 GOT 数据，不碰代码段）
  {
    const int n = kibo::aceshield::PatchDestroyPath();
    kibo::aceshield::StartWatchdog();
    LOGI("[Kibo] aceshield 启动：补丁槽=%d status=%s", n, kibo::aceshield::Status());
  }
  // Vulkan/EGL Present 拦截必须尽早安装：游戏启动几秒内就会用 vkGetInstanceProcAddr
  // 取走 vkQueuePresentKHR，晚装就再也拦不到；而所有"每帧 Tick"都挂在 Present 回调里。
  kibo::driver::InstallPresentIntercept();
  kibo::driver::Install();
  std::string err;
  if (!StartIpc(pkg, &err)) {
    LOGE("[Kibo] ipc server start failed: %s", err.c_str());
  }
  // Lua 桥：幂等、非阻塞——只起一个轮询线程（PollLoop 等 libxlua.so 出现在 /proc/self/maps
  // 之后才 hook lua_pcallk），不会阻塞 native 启动。armed 后 catalog 在游戏 Lua 线程自动
  // 加载 Kibo 的 10 个 Lua 模块，50 个 Lua 控件的"已接入"从这时开始上报（对应 PC 的
  // application.cpp:InitializeLua 常驻轮询 + lua_pcallk 命中驱动）。
#ifndef KIBO_LITE
  kibo::lua::Start();
#endif
#ifdef KIBO_HOOKPROBE
  // ACE 探测通道（build_apk.sh --hookprobe）：只装 HasHeroClothing 一个 inline hook，
  // 不做功能、不写游戏数据；每 30 秒打一条命中数/心跳，用来看 30 分钟内会不会被 SIGKILL。
  // probe 构建里 rva_init.cpp 的 HOOKPROBE 分支会提前 return（不启动功能 tick）。
  kibo::hook::StartMethodHookProbe();
#endif
  std::thread(WaitLibThread, pkg).detach();
  return true;
}

std::string JStr(JNIEnv* env, jstring s) {
  if (!s) return std::string();
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string out = c ? c : "";
  if (c) env->ReleaseStringUTFChars(s, c);
  return out;
}

}  // namespace
}  // namespace game
}  // namespace kibo

// hook 后端（native/src/hook.cpp 归 hookbe）用弱符号引用：
// 后端换实现/裁剪接口时不连带影响 libkibo.so 的构建。
namespace kibo {
int MH_HookCount() __attribute__((weak));
}  // namespace kibo

namespace kibo {
namespace game {

extern "C" void OnJniLoad(JavaVM* vm) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_vm == nullptr) g_vm = vm;
  }
  const std::string proc = SelfCmdline();
  if (!IsTargetPackage(proc)) {
    return;  // 模块 App 进程 / 游戏子进程：不是游戏主进程，不启动游戏侧 native
  }
  StartInternal(proc);
}

bool Start(JNIEnv* env, const std::string& pkg) {
  if (pkg.empty()) {
    LOGE("[Kibo] nativeStart: empty package name");
    return false;
  }
  JavaVM* vm = nullptr;
  if (env != nullptr && env->GetJavaVM(&vm) != JNI_OK) vm = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_vm == nullptr) g_vm = vm;
  }
  return StartInternal(pkg);
}

bool IsStarted() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_started;
}

std::string PackageName() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_pkg;
}

void LibInfo(uint64_t* base, uint64_t* size, std::string* path) {
  LibMap m;
  bool ready = false;
  std::string pkg;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    ready = RefreshLibLocked();
    if (ready) m = g_lib;
    pkg = g_pkg;
  }
  if (ready) {
    LogReadyOnce(m, pkg);
  } else {
    m = LibMap();
  }
  if (base) *base = m.base;
  if (size) *size = m.size;
  if (path) *path = m.path;
}

void SetFeatureTick(bool running, int interval_ms) {
  if (interval_ms > 0) g_tick_interval_ms.store(interval_ms);
  g_tick_running.store(running);
}

bool FeatureTickRunning() { return g_tick_running.load(); }

int FeatureTickIntervalMs() { return g_tick_interval_ms.load(); }

std::string AvailableJsonSafe() {
  std::lock_guard<std::mutex> lk(g_avail_mu);
  return std::string(kibo::features::AvailableJson());
}

std::string BuildStatusJson() {
  uint64_t base = 0, size = 0;
  std::string path;
  LibInfo(&base, &size, &path);
  std::string pkg;
  uint64_t uptime = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    pkg = g_pkg;
    if (g_t0_ms != 0) uptime = NowMs() - g_t0_ms;
  }
  int hooks = 0;
  if (&kibo::MH_HookCount != nullptr) hooks = kibo::MH_HookCount();

  // names：RVA 表是否已加载（ClassCount>0）；features：已注册且当前可用的控件 id。
  const bool names_ready = kibo::names::ClassCount() > 0;
  const std::string features = AvailableJsonSafe();
  const bool tick_on_bg = FeatureTickRunning();
  const int tick_ms = FeatureTickIntervalMs();

  char buf[512];
  snprintf(buf, sizeof(buf), "\"pid\":%d,\"pkg\":\"%s\",\"il2cppBase\":\"0x%llx\","
                             "\"il2cppSize\":\"0x%llx\",\"hooks\":%d,\"uptimeMs\":%llu,"
                             "\"ready\":%s",
           static_cast<int>(getpid()), kibo::json::Escape(pkg).c_str(),
           static_cast<unsigned long long>(base), static_cast<unsigned long long>(size),
           hooks, static_cast<unsigned long long>(uptime), base != 0 ? "true" : "false");
  std::string out = std::string("{\"ok\":true,") + buf;
  out += ",\"names\":";
  out += names_ready ? "true" : "false";
  out += ",\"features\":";
  out += features;
  out += ",\"tickOnBg\":";
  out += tick_on_bg ? "true" : "false";
  out += ",\"tickMs\":";
  out += std::to_string(tick_ms);
  // 坐标回传：菜单 X/Y/Z 滑块在悬浮窗进程，需要游戏侧推过去
  {
    double px = 0.0, py = 0.0, pz = 0.0;
    if (kibo::world::ConsumeLastPosition(&px, &py, &pz)) {
      char pos[160];
      std::snprintf(pos, sizeof(pos), ",\"posX\":%.3f,\"posY\":%.3f,\"posZ\":%.3f", px, py,
                    pz);
      out += pos;
    }
  }
  // 宿舍换装下拉：hero 列表 + 当前英雄可选项（游戏进程解析，悬浮窗只渲染）
  {
    std::string opts;
    std::string err;
    if (kibo::world::DormSelectionsCsv(&opts, &err) && !opts.empty()) {
      out += ",\"selHero\":";
      out += std::to_string(kibo::world::DormSelectedHero());
      out += ",\"selOpts\":\"";
      out += kibo::json::Escape(opts);
      out += "\"";
    }
  }
  out += "}";
  return out;
}

}  // namespace game
}  // namespace kibo

extern "C" {

// Java com.kibo.module.NativeEntry.nativeStart(packageName)：幂等。
JNIEXPORT jboolean JNICALL
Java_com_kibo_module_NativeEntry_nativeStart(JNIEnv* env, jclass, jstring package_name) {
  const std::string pkg = kibo::game::JStr(env, package_name);
  return kibo::game::Start(env, pkg) ? JNI_TRUE : JNI_FALSE;
}

// Java com.kibo.module.NativeEntry.nativeStarted()：调试/日志用。
JNIEXPORT jboolean JNICALL Java_com_kibo_module_NativeEntry_nativeStarted(JNIEnv*, jclass) {
  return kibo::game::IsStarted() ? JNI_TRUE : JNI_FALSE;
}

}  // extern "C"
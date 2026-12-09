// Java -> native：给游戏进程的 so 指定 RVA 表路径（Java 从模块 APK 的 assets 解出来再传）。
// 加载成功后注册所有功能控件，并起一个 150ms 的驱动线程。
//
// 幂等性（gameproc 核对）：
//   - kibo::names::Init()：已加载时直接返回 true，不会重读；
//   - kibo::features::InitAll()：g_inited 保护，重复调用无副作用；
//   - StartTickThreadOnce()：atomic CAS 保证只起一个线程。
// 重复调用 nativeSetRvaPath 是安全的（换路径也只会用第一次成功加载的那份）。
//
// 已知风险（接口契约保持不变）：TickAll 在后台线程执行，而 battle/world 的 Tick 目前
// 会直接访问 IL2CPP 对象，没有排队到游戏线程。status 里以 tickOnBg=true 标注，
// 后续由各功能模块自己把访问排到游戏线程（movement 已有 g_tick_hook 驱动）。
#include <jni.h>

#include <pthread.h>

#include <atomic>
#include <string>
#include <thread>

#include "game.hpp"
#include "kibo/api.hpp"
#include "kibo/game_api.hpp"
#include "kibo/minhook.hpp"
#include "kibo/features.hpp"
#include "log.hpp"
#include "names/rva_db.hpp"

namespace {

constexpr int kTickIntervalMs = 150;

std::atomic<bool> g_ticking{false};

void StartTickThreadOnce() {
  bool expected = false;
  if (!g_ticking.compare_exchange_strong(expected, true)) return;
  kibo::game::SetFeatureTick(true, kTickIntervalMs);
  std::thread([] {
    pthread_setname_np(pthread_self(), "kibo-features");
    LOGI("[Kibo] features tick thread started (%d ms, background: game-thread ops must queue)",
         kTickIntervalMs);
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(kTickIntervalMs));
      kibo::features::TickAll();
    }
  }).detach();
}

std::string JStr(JNIEnv* env, jstring s) {
  if (s == nullptr) return std::string();
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string out = c ? c : "";
  if (c) env->ReleaseStringUTFChars(s, c);
  return out;
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_com_kibo_module_NativeEntry_nativeSetRvaPath(JNIEnv* env, jclass, jstring path) {
  const std::string p = JStr(env, path);
  if (p.empty()) {
    LOGE("[Kibo] nativeSetRvaPath: empty path");
    return JNI_FALSE;
  }
  const bool already = kibo::names::ClassCount() > 0;
  const bool ok = kibo::names::Init(p.c_str());
#ifdef KIBO_LITE
  LOGI("[Kibo] LITE 模式：跳过功能注册/tick/API 重试（只验证注入与 RVA 表）");
  return ok ? JNI_TRUE : JNI_FALSE;
#endif
#if 0  // 旧 probe 停用：改由 hook/probe.cpp 统一管理（只保留 HasHeroClothing 一个 patch），
       // 避免 rva_init 与 probe 两处同时 patch libil2cpp 代码段干扰归因。
  // ACE 检测测试：只装一个 libil2cpp 内的 inline hook（Time.get_deltaTime），其它什么都不做。
  // 若这样也闪退 → ACE 在扫 libil2cpp 代码段（ScanOpcode），需要换无 hook 方案。
  {
    static float (*orig)(void*) = nullptr;
    auto detour = +[](void* mi) -> float { return orig ? orig(mi) : 0.016f; };
    // 名字层要等 il2cpp 真正映射后才有 base（nativeSetRvaPath 调用时 base 往往还是 0），
    // 这里最多等 20 秒，避免出现 target=0 的空测。
    void* target = nullptr;
    for (int i = 0; i < 40; ++i) {
      if (kibo::names::Ready()) {
        target = kibo::game::Method("UnityEngine.Time::get_deltaTime", 0);
        if (target != nullptr) break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    bool installed = false;
    if (target != nullptr) {
      kibo::MH_Initialize();
      void* original = nullptr;
      installed = kibo::MH_CreateHook(target, reinterpret_cast<void*>(detour), &original) ==
                  kibo::MH_OK;
      if (installed) {
        orig = reinterpret_cast<float (*)(void*)>(original);
        installed = kibo::MH_EnableHook(target) == kibo::MH_OK;
      }
    }
    LOGI("[Kibo] HOOKPROBE: get_deltaTime target=%p installed=%d（仅一个 inline hook）", target,
         installed ? 1 : 0);
  }
  return ok ? JNI_TRUE : JNI_FALSE;
#endif
  // 关键：**等 il2cpp API 就绪后再注册功能**。
  // 之前是立刻 InitAll，那时 il2cpp 还没加载完，所有名字都解析成 null 并被永久标"不可用"
  // （movement 用 call_once，之后不会再重解析）——这是"类能查到但功能全不可用"的根因。
  StartTickThreadOnce();
  // 只做"il2cpp API 就绪"的轻量重试；**不要**在自己线程里枚举类/镜像：
  // HybridCLR(DHE) 加载程序集时会改元数据，并发枚举会 SIGSEGV（22:16 tombstone）。
  // 业务程序集就绪后的注册改在游戏自己的 Present 回调里做（见 driver_present.cpp）。
  std::thread([] {
    for (int i = 0; i < 2400; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      if (kibo::api::Init()) {
        LOGI("[Kibo] il2cpp API 就绪（%d/%d 符号）；注册将在游戏线程首次检查时进行",
             kibo::api::ResolvedCount(), kibo::api::TotalCount());
        return;
      }
    }
    LOGW("[Kibo] il2cpp API 等待超时，功能保持不可用");
  }).detach();
  LOGI("[Kibo] nativeSetRvaPath ok=%d already=%d path=%s", ok ? 1 : 0, already ? 1 : 0, p.c_str());
  return ok ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_kibo_module_NativeEntry_nativeAvailableJson(JNIEnv* env, jclass) {
  // AvailableJson() 返回 features 内部缓存的指针，这里先拷到本地再 NewStringUTF，
  // 避免跨线程重建缓存时指针失效。
  const std::string json = kibo::game::AvailableJsonSafe();
  return env->NewStringUTF(json.c_str());
}

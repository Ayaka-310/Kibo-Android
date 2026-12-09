// 游戏进程 native 入口与 IPC 的内部接口（只被 native/src/game/*.cpp 使用）。
// 进程模型：libkibo.so 在模块 App 进程里做悬浮窗渲染（src/jni），
// 被 LSPosed 注入到游戏进程后又作为游戏侧 native 宿主（本目录）。
#pragma once

#include <jni.h>

#include <cstdint>
#include <string>

namespace kibo {
namespace game {

// JNI_OnLoad 里调用（native_bridge.cpp 用 weak symbol 引用，必须是 C linkage）：
// 缓存 JavaVM；只有当前进程是三个游戏包之一时才启动游戏侧 native，否则直接 return。
extern "C" void OnJniLoad(JavaVM* vm);

// 游戏进程入口（Java com.kibo.module.NativeEntry.nativeStart -> 这里）：
//  1) 起抽象 Unix socket 服务 kibo.<pkg>（悬浮窗进程连进来）
//  2) 后台线程等 libil2cpp.so 映射进 /proc/self/maps，打一行
//     "[Kibo] game native ready base=0x... size=0x... path=..."
// 幂等：重复调用直接返回 true。
bool Start(JNIEnv* env, const std::string& pkg);

bool IsStarted();

std::string PackageName();

// 当前 libil2cpp.so 的基址/尺寸/路径；base==0 时会重新读一次 /proc/self/maps。
void LibInfo(uint64_t* base, uint64_t* size, std::string* path);

// 功能 tick 线程状态：rva_init.cpp 起一个 150ms 后台线程调 kibo::features::TickAll()。
// 注意：该线程不是游戏线程，battle/world 的 Tick 目前会直接碰 IL2CPP 对象（已知风险，
// status 里用 tickOnBg=true 标注；后续由各功能模块自己排队到游戏线程）。
void SetFeatureTick(bool running, int interval_ms);
bool FeatureTickRunning();
int FeatureTickIntervalMs();

// 线程安全地取 kibo::features::AvailableJson()（features 内部只有一个全局 JSON 缓存，
// 多个 IPC 客户端线程同时取会竞争；这里串行化并返回拷贝）。
std::string AvailableJsonSafe();

// IPC {"cmd":"status"} 的响应（单行 JSON，含 names/features/tickOnBg/tickMs）。
std::string BuildStatusJson();

}  // namespace game
}  // namespace kibo

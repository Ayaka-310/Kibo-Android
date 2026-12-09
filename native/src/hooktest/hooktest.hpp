// 进程内 hook 自检（ShadowHook 后端）。
//
// 用途：
//   1) nativeInit / MH_SelfTest 里跑本地部分（不依赖外部 so）；
//   2) gameproc 的 IPC 收到 {"cmd":"hooktest"} 时调用 HandleIpcCommand()，
//      把返回的单行 JSON 直接回写给悬浮窗，同时打一行 logcat。
//
// 自检内容：
//   [init]      MH_Initialize
//   [entry]     本地函数入口 hook：detour 命中 + trampoline 回原函数 + Disable 还原 + Remove
//   [mid]       自己生成的 AArch64 代码页中间地址 hook（说明不要求函数首指令）
//   [libc]      dlsym 到 libc 的 getpid 后 hook，调用一次确认 detour 命中、原函数仍可用
//   [batch]     MH_EnableHook/DisableHook/RemoveHook(MH_ALL_HOOKS) 批量操作
#pragma once

#include <string>

namespace kibo {
namespace hooktest {

// 完整自检（含 libc 真实函数 hook）。返回 true 表示全部通过。
bool Run();

// 只跑本地部分（本地函数入口 / 函数中间 / 批量卸载），不碰外部符号。
bool RunLocal();

// 最近一次 Run()/RunLocal() 的 JSON 报告（单行，无换行）。
std::string LastReport();

// gameproc: 收到的 IPC 行里是否含 "hooktest" 命令。
bool IsHooktestCommand(const std::string& request);

// gameproc: {"cmd":"hooktest"} -> 单行 JSON 结果；不是 hooktest 命令时返回错误 JSON。
std::string HandleIpcCommand(const std::string& request);

}  // namespace hooktest
}  // namespace kibo

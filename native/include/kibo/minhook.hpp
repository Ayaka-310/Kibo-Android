// MinHook 风格 hook API（底层 Dobby 实现）。
// 用法与 MinHook 一致：
//   kibo::MH_Initialize();
//   kibo::MH_CreateHook(target, detour, &original);
//   kibo::MH_EnableHook(target);      // 或 MH_ALL_HOOKS 启用全部
// 说明：M1 骨架阶段不注册任何游戏 hook，接口只做自检（见 nativeSelfTest）。
#pragma once

#include <cstdint>

namespace kibo {

enum MH_STATUS {
  MH_OK = 0,
  MH_ERROR_ALREADY_INITIALIZED,
  MH_ERROR_NOT_INITIALIZED,
  MH_ERROR_ALREADY_CREATED,
  MH_ERROR_NOT_CREATED,
  MH_ERROR_ENABLED,
  MH_ERROR_DISABLED,
  MH_ERROR_NOT_EXECUTABLE,
  MH_ERROR_UNSUPPORTED_FUNCTION,
  MH_ERROR_MEMORY_ALLOC,
  MH_ERROR_MEMORY_PROTECT,
  MH_ERROR_UNKNOWN
};

// 传给 MH_EnableHook / MH_DisableHook / MH_RemoveHook 表示全部 hook。
#define MH_ALL_HOOKS ((void*)(intptr_t)-1)

MH_STATUS MH_Initialize();
MH_STATUS MH_Uninitialize();
MH_STATUS MH_CreateHook(void* target, void* detour, void** original);
MH_STATUS MH_EnableHook(void* target);
MH_STATUS MH_DisableHook(void* target);
MH_STATUS MH_RemoveHook(void* target);
const char* MH_StatusToString(MH_STATUS status);
int MH_HookCount();

// 自检：hook 一个本地函数，验证 trampoline 与原函数都正确（返回 MH_OK 表示可用）。
MH_STATUS MH_SelfTest();

}  // namespace kibo

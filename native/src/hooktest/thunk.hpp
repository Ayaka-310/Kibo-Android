// AArch64 "gate" 蹦床：ShadowHook 后端用来实现 MinHook 的 Enable/Disable 语义。
//
// MH_CreateHook 时 ShadowHook 会立刻在 target 处安装跳转，并把原始 trampoline
// 返回给我们。本文件生成的 gate 就是 ShadowHook 的 new_addr：
//
//       target  --分支-->  gate  --flag=1--> 用户 detour
//                             \--flag=0--> ShadowHook trampoline（原函数）
//
// 这样 CreateHook 之后 *original 立刻可用（与 MinHook 一致），而 Enable/Disable
// 只需要改一个 32 位标志，不需要再改写函数代码。
//
// 机器码布局（每 hook 一页，mmap RWX 后写入，和 ShadowHook 自己的跳板页一致）：
//   0x00  adr  x16, #0x38      ; x16 = &flag
//   0x04  ldr  w17, [x16]
//   0x08  cbz  w17, #0x18      ; flag==0 -> 走原函数 trampoline
//   0x0c  ldr  x16, #0x28      ; = detour 绝对地址（LDR literal）
//   0x10  br   x16
//   0x14  nop
//   0x18  ldr  x16, #0x30      ; = ShadowHook trampoline 绝对地址
//   0x1c  br   x16
//   0x20  (保留 8 字节)
//   0x28  detour  (u64)
//   0x30  orig    (u64)
//   0x38  flag    (u32, 0=停用 1=启用)
//
// 分支都是尾跳转：不碰栈、不改任何通用寄存器（x16/x17 由被跳转方按 AAPCS64
// 视为临时寄存器），所以对任意函数签名都成立。
#pragma once

#include <cstddef>
#include <cstdint>

#if !defined(__aarch64__)
#error "kibo hook gate thunk 仅支持 aarch64"
#endif

namespace kibo {
namespace detail {

constexpr size_t kThunkPageSize = 4096;
constexpr size_t kThunkSize = 0x40;
constexpr size_t kThunkDetourOffset = 0x28;
constexpr size_t kThunkOrigOffset = 0x30;
constexpr size_t kThunkFlagOffset = 0x38;

// 上面布局对应的 AArch64 指令字（已用 llvm-mc 对拍）：
constexpr uint32_t kInsnAdrX16Flag = 0x100001D0;  // adr  x16, #0x38
constexpr uint32_t kInsnLdrW17X16 = 0xB9400211;   // ldr  w17, [x16]
constexpr uint32_t kInsnCbzW17Orig = 0x34000091;  // cbz  w17, #0x18
constexpr uint32_t kInsnLdrX16Detour = 0x580000F0;  // ldr x16, #0x28
constexpr uint32_t kInsnBrX16 = 0xD61F0200;       // br   x16
constexpr uint32_t kInsnNop = 0xD503201F;         // nop
constexpr uint32_t kInsnLdrX16Orig = 0x580000D0;  // ldr x16, #0x30

inline void ThunkFlush(uint8_t* page) {
  __builtin___clear_cache(reinterpret_cast<char*>(page), reinterpret_cast<char*>(page) + kThunkSize);
}

// detour: 用户 detour；orig: ShadowHook trampoline（创建时还不知道时传安全空桩）。
inline void ThunkBuild(uint8_t* page, void* detour, void* orig) {
  uint32_t* code = reinterpret_cast<uint32_t*>(page);
  code[0] = kInsnAdrX16Flag;
  code[1] = kInsnLdrW17X16;
  code[2] = kInsnCbzW17Orig;
  code[3] = kInsnLdrX16Detour;
  code[4] = kInsnBrX16;
  code[5] = kInsnNop;
  code[6] = kInsnLdrX16Orig;
  code[7] = kInsnBrX16;
  *reinterpret_cast<uint64_t*>(page + 0x20) = 0;
  *reinterpret_cast<uint64_t*>(page + kThunkDetourOffset) = reinterpret_cast<uint64_t>(detour);
  *reinterpret_cast<uint64_t*>(page + kThunkOrigOffset) = reinterpret_cast<uint64_t>(orig);
  *reinterpret_cast<uint32_t*>(page + kThunkFlagOffset) = 0;
  ThunkFlush(page);
}

// 安装完 ShadowHook 后把真正的 trampoline 地址写进 gate（8 字节对齐原子写）。
inline void ThunkSetOrig(uint8_t* page, void* orig) {
  __atomic_store_n(reinterpret_cast<uint64_t*>(page + kThunkOrigOffset),
                   reinterpret_cast<uint64_t>(orig), __ATOMIC_RELEASE);
  ThunkFlush(page);
}

inline void ThunkSetEnabled(uint8_t* page, bool enabled) {
  __atomic_store_n(reinterpret_cast<uint32_t*>(page + kThunkFlagOffset), enabled ? 1u : 0u,
                   __ATOMIC_RELEASE);
}

inline bool ThunkEnabled(uint8_t* page) {
  return __atomic_load_n(reinterpret_cast<uint32_t*>(page + kThunkFlagOffset), __ATOMIC_ACQUIRE) != 0;
}

}  // namespace detail
}  // namespace kibo

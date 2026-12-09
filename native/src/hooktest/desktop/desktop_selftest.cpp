// 桌面侧（宿主 aarch64 Linux）gate 蹦床自检：不需要 Android/ShadowHook，
// 直接 mmap 一页 RWX 写入 gate 机器码，来回切 flag 验证分支逻辑与字面量地址。
//
// 构建 + 运行见 native/src/hooktest/verify.sh。
#include <cstdio>
#include <cstring>
#include <sys/mman.h>

#include "hooktest/thunk.hpp"

namespace {

volatile int g_hits = 0;
int (*g_orig)(int) = nullptr;

int RealFn(int x) { return x + 100; }

int DetourFn(int x) {
  g_hits = g_hits + 1;
  return g_orig ? g_orig(x) * 2 : -1;
}

int Fail(const char* what) {
  std::fprintf(stderr, "desktop thunk selftest: FAIL %s\n", what);
  return 1;
}

}  // namespace

int main() {
  void* mem = mmap(nullptr, kibo::detail::kThunkPageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return Fail("mmap RWX");

  uint8_t* page = static_cast<uint8_t*>(mem);
  g_orig = &RealFn;
  kibo::detail::ThunkBuild(page, reinterpret_cast<void*>(&DetourFn),
                           reinterpret_cast<void*>(&RealFn));

  // 机器码对拍：布局常量必须和 thunk.hpp 注释一致。
  const uint32_t* code = reinterpret_cast<const uint32_t*>(page);
  if (code[0] != kibo::detail::kInsnAdrX16Flag) return Fail("adr");
  if (code[1] != kibo::detail::kInsnLdrW17X16) return Fail("ldr w17");
  if (code[2] != kibo::detail::kInsnCbzW17Orig) return Fail("cbz");
  if (code[3] != kibo::detail::kInsnLdrX16Detour) return Fail("ldr detour");
  if (code[4] != kibo::detail::kInsnBrX16) return Fail("br #1");
  if (code[5] != kibo::detail::kInsnNop) return Fail("nop");
  if (code[6] != kibo::detail::kInsnLdrX16Orig) return Fail("ldr orig");
  if (code[7] != kibo::detail::kInsnBrX16) return Fail("br #2");
  if (*reinterpret_cast<uint64_t*>(page + kibo::detail::kThunkDetourOffset) !=
      reinterpret_cast<uint64_t>(&DetourFn))
    return Fail("detour literal");
  if (*reinterpret_cast<uint64_t*>(page + kibo::detail::kThunkOrigOffset) !=
      reinterpret_cast<uint64_t>(&RealFn))
    return Fail("orig literal");

  int (*thunk)(int) = reinterpret_cast<int (*)(int)>(page);
  if (thunk(5) != 105) return Fail("disabled path");        // 停用 -> 原函数
  kibo::detail::ThunkSetEnabled(page, true);
  if (!kibo::detail::ThunkEnabled(page)) return Fail("flag set");
  if (thunk(5) != 210) return Fail("enabled path");         // detour -> orig(5)*2
  if (g_hits != 1) return Fail("detour hits");
  kibo::detail::ThunkSetEnabled(page, false);
  if (thunk(5) != 105) return Fail("re-disabled path");
  if (g_hits != 1) return Fail("detour hits after disable");
  kibo::detail::ThunkSetOrig(page, reinterpret_cast<void*>(&RealFn));

  munmap(mem, kibo::detail::kThunkPageSize);
  std::printf("desktop thunk selftest OK\n");
  return 0;
}

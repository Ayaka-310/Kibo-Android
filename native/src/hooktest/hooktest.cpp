// 进程内 hook 自检实现（ShadowHook 后端）。
#include "hooktest/hooktest.hpp"

#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <mutex>
#include <string>

#include "hooktest/thunk.hpp"
#include "kibo/minhook.hpp"
#include "log.hpp"

namespace kibo {
// hook.cpp 提供（ShadowHook 版本串），避免 hooktest 直接依赖 ShadowHook 私有头。
const char* HookBackendName();

namespace hooktest {
namespace {

std::mutex g_mu;
std::string g_last_json = "{\"ok\":false,\"error\":\"not run\"}";

// ---------------------------------------------------------------- 被 hook 的本地函数
// noinline + 通过 volatile 函数指针调用：避免编译器内联/常量折叠掉真实调用。
__attribute__((noinline)) int TestAdd(int a, int b) { return a + b; }
__attribute__((noinline)) int TestSub(int a, int b) { return a - b; }
__attribute__((noinline)) int TestMul(int a, int b) { return a * b; }

typedef int (*BinFn)(int, int);
BinFn volatile g_add_call = TestAdd;
BinFn volatile g_sub_call = TestSub;
BinFn volatile g_mul_call = TestMul;
BinFn volatile g_add_orig = nullptr;
BinFn volatile g_sub_orig = nullptr;
BinFn volatile g_mul_orig = nullptr;
volatile int g_add_hits = 0;
volatile int g_sub_hits = 0;
volatile int g_mul_hits = 0;

int AddDetour(int a, int b) {
  BinFn f = g_add_orig;
  g_add_hits = g_add_hits + 1;
  return f ? f(a, b) * 10 : -1;
}
int SubDetour(int a, int b) {
  BinFn f = g_sub_orig;
  g_sub_hits = g_sub_hits + 1;
  return f ? f(a, b) - 100 : -1;
}
int MulDetour(int a, int b) {
  BinFn f = g_mul_orig;
  g_mul_hits = g_mul_hits + 1;
  return f ? f(a, b) + 1000 : -1;
}

// ---------------------------------------------------------------- 函数中间 hook 用的代码页
// blob:  add w0, w0, #10
//        add w0, w0, #100     <- 在这一条（blob+4）上 hook，不是函数首指令
//        ret
constexpr uint32_t kBlobInsn0 = 0x11002800;  // add w0, w0, #10
constexpr uint32_t kBlobInsn1 = 0x11019000;  // add w0, w0, #100
constexpr uint32_t kBlobInsn2 = 0xD65F03C0;  // ret
constexpr int kBlobInput = 5;
constexpr int kBlobDisabled = 115;  // 5 + 10 + 100
constexpr int kBlobHooked = 116;    // detour: orig(15) + 1
constexpr int kBlobTrampoline = 105;  // 直接调 trampoline: 5 + 100

typedef int (*BlobFn)(int);
BlobFn volatile g_mid_orig = nullptr;
volatile int g_mid_hits = 0;
int MidDetour(int x) {
  BlobFn f = g_mid_orig;
  g_mid_hits = g_mid_hits + 1;
  return f ? f(x) + 1 : -1;
}

uint8_t* AllocBlobPage() {
  void* p = mmap(nullptr, detail::kThunkPageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  uint8_t* page = static_cast<uint8_t*>(p);
  uint32_t* code = reinterpret_cast<uint32_t*>(page);
  code[0] = kBlobInsn0;
  code[1] = kBlobInsn1;
  code[2] = kBlobInsn2;
  __builtin___clear_cache(reinterpret_cast<char*>(page), reinterpret_cast<char*>(page) + 16);
  return page;
}

// ---------------------------------------------------------------- libc 真实函数 hook
// 选 getpid：非变参、库里真实存在、调用一次无副作用；hook 窗口内其它线程调用它
// 也只会多返回 +100000，不会崩。
typedef pid_t (*GetpidFn)();
GetpidFn volatile g_getpid = nullptr;
GetpidFn volatile g_getpid_orig = nullptr;
volatile int g_getpid_hits = 0;
pid_t GetpidDetour() {
  GetpidFn f = g_getpid_orig;
  g_getpid_hits = g_getpid_hits + 1;
  return f ? f() + 100000 : -1;
}

// ---------------------------------------------------------------- JSON 报告
void AppendEscaped(std::string& out, const char* s) {
  for (const char* p = s; p && *p; ++p) {
    const unsigned char c = static_cast<unsigned char>(*p);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
}

struct Report {
  std::string tests;
  bool ok = true;

  void Add(const char* name, bool pass, const char* fmt, ...) {
    char info[256];
    info[0] = '\0';
    if (fmt && *fmt) {
      va_list ap;
      va_start(ap, fmt);
      vsnprintf(info, sizeof(info), fmt, ap);
      va_end(ap);
    }
    if (!tests.empty()) tests += ',';
    tests += "{\"name\":\"";
    tests += name;
    tests += "\",\"ok\":";
    tests += pass ? "true" : "false";
    if (info[0]) {
      tests += ",\"info\":\"";
      AppendEscaped(tests, info);
      tests += '"';
    }
    tests += '}';
    ok = ok && pass;
  }
};

// 本地函数入口 hook。
void TestEntryHook(Report& rep) {
  void* orig = nullptr;
  MH_STATUS st = MH_CreateHook(reinterpret_cast<void*>(&TestAdd),
                               reinterpret_cast<void*>(&AddDetour), &orig);
  if (st != MH_OK || !orig) {
    rep.Add("entry", false, "MH_CreateHook=%s", MH_StatusToString(st));
    return;
  }
  g_add_orig = reinterpret_cast<BinFn>(orig);

  const int disabled = g_add_call(3, 4);  // 7
  const MH_STATUS en = MH_EnableHook(reinterpret_cast<void*>(&TestAdd));
  const int hooked = g_add_call(3, 4);     // 70
  const int via_tramp = g_add_orig(3, 4);  // 7，启用状态下 trampoline 仍可回原函数
  const MH_STATUS dis = MH_DisableHook(reinterpret_cast<void*>(&TestAdd));
  const int restored = g_add_call(3, 4);  // 7
  const int hits_disabled = g_add_hits;
  const int after_disable = g_add_call(3, 4);  // 7，且 detour 不应再命中
  const MH_STATUS rm = MH_RemoveHook(reinterpret_cast<void*>(&TestAdd));
  const int after_remove = g_add_call(3, 4);  // 7

  const bool pass = en == MH_OK && dis == MH_OK && rm == MH_OK && disabled == 7 && hooked == 70 &&
                    via_tramp == 7 && restored == 7 && after_disable == 7 && after_remove == 7 &&
                    hits_disabled == 1 && g_add_hits == 1;
  rep.Add("entry", pass, "disabled=%d hooked=%d tramp=%d restored=%d remove=%d hits=%d",
          disabled, hooked, via_tramp, restored, after_remove, static_cast<int>(g_add_hits));
}

// 函数中间地址 hook（自己生成的代码页，hook 点不是首指令）。
void TestMidFunctionHook(Report& rep) {
  uint8_t* page = AllocBlobPage();
  if (!page) {
    rep.Add("mid", false, "mmap RWX failed");
    return;
  }
  BlobFn blob = reinterpret_cast<BlobFn>(page);
  void* hook_at = reinterpret_cast<void*>(page + 4);
  void* orig = nullptr;

  const int before = blob(kBlobInput);
  MH_STATUS st = MH_CreateHook(hook_at, reinterpret_cast<void*>(&MidDetour), &orig);
  if (st != MH_OK || !orig) {
    rep.Add("mid", false, "MH_CreateHook(+4)=%s", MH_StatusToString(st));
    munmap(page, detail::kThunkPageSize);
    return;
  }
  g_mid_orig = reinterpret_cast<BlobFn>(orig);
  const int disabled = blob(kBlobInput);
  const MH_STATUS en = MH_EnableHook(hook_at);
  const int hooked = blob(kBlobInput);
  const int via_tramp = g_mid_orig(kBlobInput);
  const MH_STATUS dis = MH_DisableHook(hook_at);
  const int restored = blob(kBlobInput);
  const MH_STATUS rm = MH_RemoveHook(hook_at);
  munmap(page, detail::kThunkPageSize);

  const bool pass = before == kBlobDisabled && en == MH_OK && dis == MH_OK && rm == MH_OK &&
                    disabled == kBlobDisabled && hooked == kBlobHooked &&
                    via_tramp == kBlobTrampoline && restored == kBlobDisabled && g_mid_hits == 1;
  rep.Add("mid", pass, "before=%d hooked=%d tramp=%d restored=%d hits=%d", before, hooked,
          via_tramp, restored, static_cast<int>(g_mid_hits));
}

// 真实共享库函数 hook（libc getpid）。
void TestLibcHook(Report& rep) {
  g_getpid = reinterpret_cast<GetpidFn>(dlsym(RTLD_DEFAULT, "getpid"));
  if (!g_getpid) {
    void* h = dlopen("libc.so", RTLD_NOW | RTLD_NOLOAD);
    if (h) g_getpid = reinterpret_cast<GetpidFn>(dlsym(h, "getpid"));
  }
  if (!g_getpid) {
    rep.Add("libc", false, "dlsym(getpid) miss");
    return;
  }
  void* target = reinterpret_cast<void*>(g_getpid);
  const pid_t real0 = g_getpid();
  void* orig = nullptr;
  MH_STATUS st = MH_CreateHook(target, reinterpret_cast<void*>(&GetpidDetour), &orig);
  if (st != MH_OK || !orig) {
    rep.Add("libc", false, "MH_CreateHook(getpid)=%s", MH_StatusToString(st));
    return;
  }
  g_getpid_orig = reinterpret_cast<GetpidFn>(orig);
  const int hits_before = g_getpid_hits;
  const MH_STATUS en = MH_EnableHook(target);
  const pid_t hooked = g_getpid();
  const int hits_after = g_getpid_hits;
  const MH_STATUS dis = MH_DisableHook(target);
  const pid_t restored = g_getpid();
  const int hits_restored = g_getpid_hits;
  const pid_t via_tramp = g_getpid_orig();
  const MH_STATUS rm = MH_RemoveHook(target);

  const bool pass = en == MH_OK && dis == MH_OK && rm == MH_OK && hits_after > hits_before &&
                    hooked == real0 + 100000 && restored == real0 && via_tramp == real0 &&
                    hits_restored == hits_after;
  rep.Add("libc", pass, "pid=%d hooked=%d restored=%d tramp=%d hits=%d", static_cast<int>(real0),
          static_cast<int>(hooked), static_cast<int>(restored), static_cast<int>(via_tramp),
          hits_after - hits_before);
}

// 批量 enable / disable / remove。
void TestBatch(Report& rep) {
  void* sub_orig = nullptr;
  void* mul_orig = nullptr;
  MH_STATUS st1 = MH_CreateHook(reinterpret_cast<void*>(&TestSub),
                                reinterpret_cast<void*>(&SubDetour), &sub_orig);
  MH_STATUS st2 = MH_CreateHook(reinterpret_cast<void*>(&TestMul),
                                reinterpret_cast<void*>(&MulDetour), &mul_orig);
  if (st1 != MH_OK || st2 != MH_OK || !sub_orig || !mul_orig) {
    rep.Add("batch", false, "create=%s/%s", MH_StatusToString(st1), MH_StatusToString(st2));
    MH_RemoveHook(MH_ALL_HOOKS);
    return;
  }
  g_sub_orig = reinterpret_cast<BinFn>(sub_orig);
  g_mul_orig = reinterpret_cast<BinFn>(mul_orig);

  const MH_STATUS en = MH_EnableHook(MH_ALL_HOOKS);
  const int sub_hooked = g_sub_call(10, 3);  // (10-3)-100 = -93
  const int mul_hooked = g_mul_call(6, 7);   // (6*7)+1000 = 1042
  const MH_STATUS dis = MH_DisableHook(MH_ALL_HOOKS);
  const int sub_restored = g_sub_call(10, 3);  // 7
  const int mul_restored = g_mul_call(6, 7);   // 42
  const MH_STATUS rm = MH_RemoveHook(MH_ALL_HOOKS);
  const int left = MH_HookCount();

  const bool pass = en == MH_OK && dis == MH_OK && rm == MH_OK && sub_hooked == -93 &&
                    mul_hooked == 1042 && sub_restored == 7 && mul_restored == 42 && left == 0;
  rep.Add("batch", pass, "sub=%d/%d mul=%d/%d left=%d", sub_hooked, sub_restored, mul_hooked,
          mul_restored, left);
}

bool RunInternal(bool with_libc) {
  std::lock_guard<std::mutex> lk(g_mu);
  const auto t0 = std::chrono::steady_clock::now();
  Report rep;

  // 可重复调用（IPC hooktest 可能被点多次）：每次从干净计数开始。
  g_add_hits = 0;
  g_sub_hits = 0;
  g_mul_hits = 0;
  g_mid_hits = 0;
  g_getpid_hits = 0;
  g_add_orig = nullptr;
  g_sub_orig = nullptr;
  g_mul_orig = nullptr;
  g_mid_orig = nullptr;
  g_getpid_orig = nullptr;

  MH_STATUS st = MH_Initialize();
  const bool inited = (st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED);
  rep.Add("init", inited, "MH_Initialize=%s", MH_StatusToString(st));
  if (!inited) {
    g_last_json = std::string("{\"ok\":false,\"backend\":\"") + HookBackendName() +
                  "\",\"tests\":[" + rep.tests + "]}";
    return false;
  }

  TestEntryHook(rep);
  TestMidFunctionHook(rep);
  if (with_libc) TestLibcHook(rep);
  TestBatch(rep);

  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
  char head[256];
  snprintf(head, sizeof(head), "{\"ok\":%s,\"backend\":\"%s\",\"pid\":%d,\"ms\":%lld,\"hooks\":%d,",
           rep.ok ? "true" : "false", HookBackendName(), static_cast<int>(getpid()),
           static_cast<long long>(ms), MH_HookCount());
  g_last_json = std::string(head) + "\"tests\":[" + rep.tests + "]}";

  if (!rep.ok)
    LOGW("hooktest FAILED: %s", g_last_json.c_str());
  else
    LOGI("hooktest OK: %s", g_last_json.c_str());
  return rep.ok;
}

}  // namespace

bool Run() { return RunInternal(true); }

bool RunLocal() { return RunInternal(false); }

std::string LastReport() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_last_json;
}

bool IsHooktestCommand(const std::string& request) {
  return request.find("hooktest") != std::string::npos;
}

std::string HandleIpcCommand(const std::string& request) {
  if (!IsHooktestCommand(request)) return "{\"ok\":false,\"error\":\"not_hooktest\"}";
  Run();
  return LastReport();
}

}  // namespace hooktest
}  // namespace kibo

// 传送/世界/拾取/解密 模块的公共运行时：
//   绑定槽解析、裸调用、托管字符串、命令队列、分帧 Tick、控件可用性注册。
// 设计原则：RVA 表/游戏没就绪时一切"不可用"，不做任何游戏调用，不崩。
#include "features/world/common.hpp"

#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "kibo/api.hpp"
#include "kibo/features.hpp"

namespace kibo {
namespace world {

// 皮肤/衣装/角色解锁模块（unlock.cpp；定义在这里声明，避免改 common.hpp）。
const Module& UnlockModule();
// 家园自动化（home.cpp）/ 大世界收集（collect.cpp）：同样在这里声明，避免改 common.hpp。
const Module& HomeModule();
const Module& CollectModule();

namespace {

std::mutex g_mu;  // 命令队列 / 文本 / 坐标
struct Command {
  int kind;  // 0=set num, 1=set text, 2=action
  std::string id;
  double value = 0;
  std::string text;
};
std::deque<Command> g_queue;

std::string g_message;           // 最近一次动作输出
bool g_have_position = false;
Vec3 g_position{};
std::vector<std::string> g_logged;
std::mutex g_log_mu;

// 函数局部静态：避免跨翻译单元的静态初始化顺序问题。
const Module* const* Modules() {
  static const Module* const kList[] = {
      &TeleportModule(),
      &PickupModule(),
      &PuzzleModule(),
      &MapModule(),
      &UnlockModule(),
      &HomeModule(),
      &CollectModule(),
  };
  return kList;
}
constexpr int kModuleCount = 7;

const Module* OwnerOf(const char* id) {
  if (id == nullptr || *id == 0) return nullptr;
  const Module* const* list = Modules();
  for (int i = 0; i < kModuleCount; ++i) {
    const Module* m = list[i];
    if (m->owns != nullptr && m->owns(id)) return m;
  }
  return nullptr;
}

}  // namespace

uint64_t NowMs() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void LogOnce(const char* key, const char* fmt, ...) {
  if (key != nullptr) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    for (const auto& k : g_logged) {
      if (k == key) return;
    }
    if (g_logged.size() < 64) g_logged.emplace_back(key);
  }
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  game::LogInfo("%s", buf);
}

void LogAction(const char* key, const char* fmt, ...) {
  static std::mutex mu;
  static std::unordered_map<std::string, uint64_t> last;
  const uint64_t now = NowMs();
  {
    std::lock_guard<std::mutex> lk(mu);
    auto it = last.find(key != nullptr ? key : "");
    if (it != last.end() && now - it->second < 900) return;
    if (last.size() > 96) last.clear();
    last[key != nullptr ? key : ""] = now;
  }
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  game::LogInfo("%s", buf);
}

// ---------------------------------------------------------------- List<T> 布局
// IL2CPP arm64 的 List<T> 标准布局（dump.cs 对泛型定义给 0x0，用 .NET 布局）：
//   Il2CppObject 头 0x10 | T[] _items @0x10 | int _size @0x18 | int _version @0x1C
//   数组：头 0x10 | bounds 0x10 | max_length 0x18 | 元素从 0x20 开始
constexpr uintptr_t kListItemsOff = 0x10;
constexpr uintptr_t kListSizeOff = 0x18;
constexpr uintptr_t kArrayDataOff = 0x20;

// 用样本 List<int> 的托管类分配新 List<int>。
// List<T> 布局与 ListApi 回退一致：_items @0x10 / _size @0x18 / _version @0x1C，
// 数组元素 @0x20（int32）。PC world_puzzle.cpp Claim() 用 object_new(klass)+ctor+Add。
void* AllocIntList(void* sample_list, const int32_t* values, int count) {
  if (sample_list == nullptr || values == nullptr || count <= 0) return nullptr;
  if (!api::Ready()) return nullptr;
  api::Table& t = api::Get();
  if (t.object_new == nullptr || t.array_new == nullptr) return nullptr;
  void* klass = *reinterpret_cast<void**>(sample_list);  // Il2CppObject 头 = klass*
  void* sample_items = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(sample_list) + kListItemsOff);
  void* array_klass = sample_items != nullptr ? *reinterpret_cast<void**>(sample_items) : nullptr;
  if (klass == nullptr || array_klass == nullptr) return nullptr;
  void* list = t.object_new(klass);
  if (list == nullptr) return nullptr;
  void* arr = t.array_new(array_klass, static_cast<size_t>(count));
  if (arr == nullptr) return nullptr;
  int32_t* dst = reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(arr) + kArrayDataOff);
  for (int i = 0; i < count; ++i) dst[i] = values[i];
  *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(list) + kListItemsOff) = arr;
  *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(list) + kListSizeOff) = count;
  *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(list) + kListSizeOff + 4) = 1;
  return list;
}

bool IsClassNamed(void* obj, const char* full_class_name) {
  if (obj == nullptr || full_class_name == nullptr || *full_class_name == 0) return false;
  void* klass = *reinterpret_cast<void**>(obj);
  if (klass == nullptr) return false;
  if (api::Ready()) {
    if (void* target = api::FindClass(full_class_name)) return klass == target;
  }
  api::Table& t = api::Get();
  if (t.class_get_name == nullptr) return false;
  const char* name = t.class_get_name(klass);
  if (name == nullptr) return false;
  const char* dot = std::strrchr(full_class_name, '.');
  return std::strcmp(name, dot != nullptr ? dot + 1 : full_class_name) == 0;
}

// ---------------------------------------------------------------- 绑定槽
void* MethodSlot::Get() {
  if (fn != nullptr) return fn;
  if (!game::Ready()) return nullptr;
  const uint32_t now = static_cast<uint32_t>(NowMs());
  if (now < retry_at) return nullptr;
  if (names != nullptr) {
    for (const char* const* p = names; *p != nullptr; ++p) {
      fn = game::Method(*p, argc);
      if (fn != nullptr) return fn;
    }
  }
  retry_at = now + 1000;
  return nullptr;
}

bool FieldSlot::Get(uintptr_t* out) {
  if (found) {
    if (out != nullptr) *out = off;
    return true;
  }
  if (!game::Ready()) return false;
  const uint32_t now = static_cast<uint32_t>(NowMs());
  if (now < retry_at) return false;
  tried = true;
  if (name != nullptr && game::HasField(name)) {
    off = game::FieldOffset(name);
    found = true;
    if (out != nullptr) *out = off;
    return true;
  }
  retry_at = now + 1000;
  return false;
}

void SetLastMessage(const std::string& text) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_message = text;
}

const char* LastMessage() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_message.c_str();
}

void SetLastPosition(const Vec3& p) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_position = p;
  g_have_position = true;
}

bool GetLastPosition(Vec3* out) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_have_position || out == nullptr) return false;
  *out = g_position;
  return true;
}

// ---------------------------------------------------------------- 托管字符串
void* MakeString(const char* utf8) {
  if (utf8 == nullptr) return nullptr;
  // 优先用运行时 API：il2cpp_string_new(const char*) —— 最可靠，
  // 手写 CreateStringFromEncoding(byte[],int,Encoding) 参数容易错，错字符串会让 UIManager.Close 崩。
  {
    using StrNewFn = void* (*)(const char*);
    static StrNewFn s_new = reinterpret_cast<StrNewFn>(kibo::api::RawExport("il2cpp_string_new"));
    if (s_new != nullptr) {
      void* str = s_new(utf8);
      if (str != nullptr) return str;
    }
  }
  static const char* kCreateNames[] = {"System.String::CreateStringFromEncoding", nullptr};
  static const char* kUtf8Names[] = {"System.Text.Encoding::get_UTF8", nullptr};
  static const char* kCtorNames[] = {"System.String::Ctor", nullptr};
  static MethodSlot create{kCreateNames, 3};
  static MethodSlot utf8_enc{kUtf8Names, 0};
  static MethodSlot ctor{kCtorNames, 3};
  void* bytes = const_cast<char*>(utf8);
  const int len = static_cast<int>(std::strlen(utf8));
  if (create.Ok() && utf8_enc.Ok()) {
    void* enc = CallStatic<void*>(utf8_enc.Get());
    if (enc != nullptr) {
      void* s = CallStatic<void*>(create.Get(), bytes, len, enc);
      if (s != nullptr) return s;
    }
  }
  if (ctor.Ok()) return CallStatic<void*>(ctor.Get(), bytes, 0, len);
  return nullptr;
}

bool CanMakeString() {
  static const char* kCreateNames[] = {"System.String::CreateStringFromEncoding", nullptr};
  static const char* kUtf8Names[] = {"System.Text.Encoding::get_UTF8", nullptr};
  static const char* kCtorNames[] = {"System.String::Ctor", nullptr};
  static MethodSlot create{kCreateNames, 3};
  static MethodSlot utf8_enc{kUtf8Names, 0};
  static MethodSlot ctor{kCtorNames, 3};
  return (create.Ok() && utf8_enc.Ok()) || ctor.Ok();
}

void* MakeString16(const char16_t* utf16, int length) {
  if (utf16 == nullptr || length <= 0) return nullptr;
  static const char* kCtorNames[] = {"System.String::Ctor", nullptr};
  static MethodSlot ctor{kCtorNames, 3};
  if (!ctor.Ok()) return nullptr;
  return CallStatic<void*>(ctor.Get(), const_cast<char16_t*>(utf16), 0, length);
}

bool ListApi::Ready() { return true; }  // 名字或布局回退都可用

int ListApi::Size(void* list) {
  if (list == nullptr) return -1;
  if (void* fn = count.Get()) {
    const int n = Call<int>(fn, list);
    if (n >= 0 && n <= 200000) return n;
  }
  const int32_t n = *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(list) + kListSizeOff);
  if (n < 0 || n > 200000) return -1;
  return n;
}

void* ListApi::At(void* list, int index) {
  if (list == nullptr || index < 0) return nullptr;
  if (void* fn = item.Get()) return Call<void*>(fn, list, index);
  if (index >= Size(list)) return nullptr;
  void* items = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(list) + kListItemsOff);
  if (items == nullptr) return nullptr;
  void** slot = reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(items) + kArrayDataOff +
                                         static_cast<uintptr_t>(index) * 8);
  return *slot;
}

int32_t ListApi::AtI32(void* list, int index) {
  if (list == nullptr || index < 0 || index >= Size(list)) return 0;
  if (void* fn = item.Get()) return Call<int32_t>(fn, list, index);
  void* items = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(list) + kListItemsOff);
  if (items == nullptr) return 0;
  const int32_t* slot = reinterpret_cast<const int32_t*>(
      reinterpret_cast<uintptr_t>(items) + kArrayDataOff + static_cast<uintptr_t>(index) * 4);
  return *slot;
}


const char* MissingMethodReason(MethodSlot& slot) {
  static thread_local char buf[320];
  if (!game::Ready()) {
    std::snprintf(buf, sizeof(buf), "RVA 名字表未就绪（等 native/src/names）");
    return buf;
  }
  const char* first = (slot.names != nullptr && slot.names[0] != nullptr) ? slot.names[0] : "(unnamed)";
  std::snprintf(buf, sizeof(buf), "缺少名字: %s (argc=%d)", first, slot.argc);
  return buf;
}

const char* MissingFieldReason(FieldSlot& slot) {
  static thread_local char buf[320];
  if (!game::Ready()) {
    std::snprintf(buf, sizeof(buf), "RVA 名字表未就绪（等 native/src/names）");
    return buf;
  }
  std::snprintf(buf, sizeof(buf), "缺少字段: %s", slot.name != nullptr ? slot.name : "(unnamed)");
  return buf;
}

// ---------------------------------------------------------------- 注册 / 生命周期
void RegisterAll() {
  static std::once_flag once;
  std::call_once(once, [] {
    const Module* const* list = Modules();
    for (int i = 0; i < kModuleCount; ++i) {
      if (list[i]->reg != nullptr) list[i]->reg();
    }
  });
}

bool InitAll(std::string* error) {
  RegisterAll();
  if (!game::Ready()) {
    if (error != nullptr) *error = "RVA 名字表未就绪（等 native/src/names）";
    return false;
  }
  bool ok = true;
  const Module* const* list = Modules();
  for (int i = 0; i < kModuleCount; ++i) {
    const Module* m = list[i];
    if (m->init == nullptr) continue;
    std::string e;
    if (!m->init(&e) && ok) {
      ok = false;
      if (error != nullptr) *error = e;
    }
  }
  return ok;
}

void TickAll(uint64_t now_ms) {
  const Module* const* list = Modules();
  for (int i = 0; i < kModuleCount; ++i) {
    const Module* m = list[i];
    if (m->tick != nullptr) m->tick(now_ms);
  }
}

// ---------------------------------------------------------------- 菜单命令
namespace {

void Enqueue(int kind, const char* id, double value, const char* text) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_queue.size() >= 64) return;  // 队列满就丢新命令，避免无界增长
  Command c;
  c.kind = kind;
  c.id = id != nullptr ? id : "";
  c.value = value;
  c.text = text != nullptr ? text : "";
  g_queue.push_back(std::move(c));
}

// memory_only=true 时只执行 set（纯内存）命令，action 留在队列里。
void DrainImpl(bool memory_only) {
  std::deque<Command> requeue;
  for (int i = 0; i < 16; ++i) {
    Command c;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_queue.empty()) break;
      c = std::move(g_queue.front());
      g_queue.pop_front();
    }
    if (memory_only && c.kind == 2) {
      requeue.push_back(std::move(c));
      continue;
    }
    const Module* m = OwnerOf(c.id.c_str());
    if (m == nullptr) continue;
    std::string error;
    bool ok = false;
    if (c.kind == 0 && m->set != nullptr) ok = m->set(c.id.c_str(), c.value, &error);
    if (c.kind == 1 && m->set_text != nullptr) ok = m->set_text(c.id.c_str(), c.text.c_str(), &error);
    if (c.kind == 2 && m->action != nullptr) ok = m->action(c.id.c_str(), &error);
    if (!ok) {
      LogOnce(c.id.c_str(), "[Kibo] world: %s 失败: %s", c.id.c_str(), error.c_str());
      SetLastMessage(error);
    }
  }
  if (!requeue.empty()) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& cmd : requeue) {
      if (g_queue.size() < 64) g_queue.push_back(std::move(cmd));
    }
  }
}

void DrainAll() { DrainImpl(false); }
void DrainMemoryOnly() { DrainImpl(true); }

bool Reject(const char* id, std::string* error) {
  // 归属必须第一时间判断：不吃别的模块（battle/movement/lua）的 id，
  // 否则 world::Set 会"接受但什么都不做"，表现为功能显示已接入却无效。
  if (OwnerOf(id) == nullptr) {
    if (error != nullptr) *error = "控件不属于传送/世界模块";
    return true;
  }
  // 可用性检查需要解析名字，只能在游戏帧线程做（il2cpp 元数据被游戏线程改 → SIGSEGV）。
  // 非游戏帧线程先放行，真正执行时在 DrainImpl（游戏线程）再校验。
  if (!kibo::features::OnFrameThread()) return false;
  const Module* m = OwnerOf(id);
  if (m == nullptr) {
    if (error != nullptr) *error = "控件不属于传送/世界模块";
    return true;
  }
  if (!game::FeatureAvailable(id)) {
    if (error != nullptr) {
      const char* why = (m->reason != nullptr) ? m->reason(id) : nullptr;
      *error = (why != nullptr && *why != 0) ? why : "功能当前不可用";
    }
    return true;
  }
  return false;
}

}  // namespace

const char* ReasonFor(const char* id) {
  const Module* m = OwnerOf(id);
  if (m == nullptr) return "该控件不属于 world/传送 模块";
  if (m->reason == nullptr) return "模块未提供原因";
  const char* why = m->reason(id);
  return (why != nullptr && *why != 0) ? why : "功能当前不可用";
}

void RegisterFeatures() { RegisterAll(); }

bool OnUnityGameThread() {
  static thread_local int8_t cached = -1;  // -1 未探测, 0 否, 1 是
  if (cached >= 0) return cached == 1;
  cached = 0;
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", static_cast<int>(gettid()));
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) return false;  // 探测失败：保守不调游戏方法
  char buf[32] = {0};
  const bool ok = std::fgets(buf, sizeof(buf) - 1, f) != nullptr;
  std::fclose(f);
  if (!ok) return false;
  if (std::strncmp(buf, "UnityMain", 9) == 0 || std::strncmp(buf, "main", 4) == 0) {
    cached = 1;
    return true;
  }
  return false;
}

void Tick() {
  RegisterAll();
  if (OnUnityGameThread()) {
    DrainAll();
    TickAll(NowMs());
    return;
  }
  // 后台线程（宿主 150ms 驱动线程）：只处理纯内存设置，绝不调用游戏方法。
  // 按钮动作留在队列里，等游戏线程入口（TickGameThread）排空。
  LogOnce("world.tick.no_game_thread",
          "[Kibo] world: 当前驱动线程不是 Unity 主线程，功能保持惰性；"
          "需要在游戏线程调用 kibo::world::TickGameThread()（等游戏线程 hook）");
  DrainMemoryOnly();
}

void TickGameThread() {
  RegisterAll();
  DrainAll();
  TickAll(NowMs());
}

bool Initialize(std::string* error) {
  if (error != nullptr) error->clear();
  return InitAll(error);
}

bool Set(const char* id, double value, std::string* error) {
  if (error != nullptr) error->clear();
  if (Reject(id, error)) return false;
  Enqueue(0, id, value, nullptr);
  return true;
}

bool SetText(const char* id, const char* text, std::string* error) {
  if (error != nullptr) error->clear();
  if (Reject(id, error)) return false;
  Enqueue(1, id, 0, text);
  return true;
}

bool Execute(const char* id, std::string* error) {
  if (error != nullptr) error->clear();
  if (Reject(id, error)) return false;
  Enqueue(2, id, 0, nullptr);
  return true;
}

bool IsGameThread() { return OnUnityGameThread(); }

bool Available(const char* id) { return game::FeatureAvailable(id); }

const char* Reason(const char* id) {
  const Module* m = OwnerOf(id);
  if (m == nullptr) return "未实现（不在传送/世界模块）";
  const char* why = (m->reason != nullptr) ? m->reason(id) : nullptr;
  return (why != nullptr) ? why : "";
}

bool LastPosition(double* x, double* y, double* z) {
  Vec3 p{};
  if (!GetLastPosition(&p)) return false;
  if (x != nullptr) *x = p.x;
  if (y != nullptr) *y = p.y;
  if (z != nullptr) *z = p.z;
  return true;
}

void Shutdown() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_queue.clear();
  g_message.clear();
}

}  // namespace world
}  // namespace kibo
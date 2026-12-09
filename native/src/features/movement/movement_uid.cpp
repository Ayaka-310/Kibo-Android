// movement.customUid / movement.customUidText 实现（安卓版，按 PC 重写：文本 setter hook 方案）。
//
// 对应 PC：/storage/emulated/0/Kibo-main/src/features/movement.cpp
//   * 493-696      UID 文本 hook / label 台账 / 每秒重扫 / 关闭还原
//   * 1112-1119    绑定清单（set_text / SetTextInternal / UI.Text.set_text / get_text / OnEnable）
//   * 1200-1276    开关与文本下发（customUid / customUidText）
//   * 1332         每 1000ms RefreshUidLabels
//
// 旧实现（hook PlayerManager::get_myDisplayPlayerId 返回自定义数值）方向错误：
// 界面上的 UID 是**文本**渲染的；改数据源返回值既不覆盖已渲染的 label，也会被 UI 缓存吃掉。
// PC 的做法是拦文本 setter、把数字段换成自定义文本，所以这里逐段照抄 PC。
//
// 做法（android arm64 / IL2CPP）：
//   1) MethodHook 装 6 个 hook（PC EnableUid 615-635）：
//        TMPro.TMP_Text::set_text(System.String)
//        TMPro.TMP_Text::SetTextInternal(System.String)
//        UnityEngine.UI.Text::set_text(System.String)
//        TMPro.TextMeshPro::OnEnable / TMPro.TextMeshProUGUI::OnEnable / UnityEngine.UI.Text::OnEnable
//   2) setter detour（PC DispatchUid 552-585）：开关打开 + 非重入 + MatchesMethod 时读入 System.String；
//      文本命中 "uid" / "id:" / "id：" 标记（或对象名含 uid），且后面有连续 6+ 位数字时，
//      把数字段换成 customUidText，用 il2cpp_string_new 造新串后再调原 setter；
//      其余情况原样转发（不写任何游戏字段）。
//   3) OnEnable detour（PC DispatchUidEnable / ObserveUidLabel 586-614）：先调原方法，再读 get_text；
//      含 6+ 位数字就记录原值并立刻 set 成替换值（序列化/克隆出来的文本不走 set_text）。
//   4) 开启时按 PC ApplyUid 扫一遍已有（含 inactive）label；之后每 1s 重扫台账（PC RefreshUidLabels）。
//   5) 关闭：只在「当前文本仍是我们写的替换值」时写回原值，然后清台账（PC RestoreUid 636-646）。
//
// 字符串读写按任务书给定布局直接读内存：
//   System.String.length @0x10 (int32)、chars @0x14 (UTF-16LE)；
//   造字符串用 kibo::api::RawExport("il2cpp_string_new")（UTF-8 入参）。
//
// 日志 tag：[Kibo/movement]
#include "features/movement/movement_uid.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "features/movement/common.hpp"
#include "hook/method_hook.hpp"
#include "kibo/api.hpp"
#include "kibo/game_api.hpp"
#include "log.hpp"

namespace kibo {
namespace features {
namespace movement {
namespace uid {
namespace {

// ============================================================ 常量与布局
constexpr const char* kDefaultText = "123456789";  // PC: std::string uid_text{"123456789"}
constexpr std::size_t kMaxTextBytes = 255;         // PC SetText: UID 文本 1..255 UTF-8 字节
constexpr int32_t kMaxTextChars = 256;             // PC: string_length <= 256 才处理
constexpr int32_t kMaxArrayElements = 200000;      // FindObjectsOfType 结果上限（防脏数组）
constexpr uintptr_t kStringLenOff = 0x10;          // System.String.length (int32)
constexpr uintptr_t kStringCharsOff = 0x14;        // System.String.chars  (UTF-16LE)
constexpr uintptr_t kArrayLenOff = 0x18;           // Il2CppArray.max_length
constexpr uintptr_t kArrayDataOff = 0x20;          // Il2CppArray.vector（引用元素 8 字节）
constexpr std::uint64_t kRescanMs = 1000;          // PC 1332: next_uid = time + 1000
constexpr std::uint64_t kReportMs = 30000;         // 累计改写汇总（30s 一条）
constexpr std::uint64_t kBindRetryMs = 1000;       // 名字没就绪时 1s 重试

// ============================================================ 小工具
char LowerAscii(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

// PC HasUidDigits（543-551）：是否含连续 6+ 位数字。
bool HasUidDigits(std::string_view text) {
  if (text.size() > static_cast<std::size_t>(kMaxTextChars)) return false;
  unsigned digits = 0;
  for (char c : text) {
    digits = IsDigit(c) ? digits + 1 : 0;
    if (digits >= 6) return true;
  }
  return false;
}

// 同一个判断的免分配版本：直接扫托管字符串的 UTF-16 数据（setter 热路径用）。
bool HasUidDigits16(void* str) {
  if (str == nullptr) return false;
  const auto base = reinterpret_cast<uintptr_t>(str);
  const int32_t length = *reinterpret_cast<const int32_t*>(base + kStringLenOff);
  if (length < 6 || length > kMaxTextChars) return false;
  const auto* chars = reinterpret_cast<const uint16_t*>(base + kStringCharsOff);
  unsigned digits = 0;
  for (int32_t i = 0; i < length; ++i) {
    const std::uint32_t c = chars[i];
    digits = (c >= '0' && c <= '9') ? digits + 1 : 0;
    if (digits >= 6) return true;
  }
  return false;
}

// ============================================================ 托管字符串
// System.String -> UTF-8（length@0x10 / chars@0x14）。空指针或超长返回 false。
bool ReadManagedString(void* str, std::string* out) {
  if (out == nullptr) return false;
  out->clear();
  if (str == nullptr) return false;
  const auto base = reinterpret_cast<uintptr_t>(str);
  const int32_t length = *reinterpret_cast<const int32_t*>(base + kStringLenOff);
  if (length < 0 || length > kMaxTextChars) return false;
  if (length == 0) return true;
  const auto* chars = reinterpret_cast<const uint16_t*>(base + kStringCharsOff);
  out->reserve(static_cast<std::size_t>(length) * 3);
  for (int32_t i = 0; i < length; ++i) {
    std::uint32_t c = chars[i];
    if (c < 0x80) {
      out->push_back(static_cast<char>(c));
    } else if (c < 0x800) {
      out->push_back(static_cast<char>(0xC0u | (c >> 6)));
      out->push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
    } else if (c >= 0xD800u && c <= 0xDBFFu && i + 1 < length) {
      const std::uint32_t low = chars[++i];
      if (low >= 0xDC00u && low <= 0xDFFFu) {
        c = 0x10000u + ((c - 0xD800u) << 10) + (low - 0xDC00u);
        out->push_back(static_cast<char>(0xF0u | (c >> 18)));
        out->push_back(static_cast<char>(0x80u | ((c >> 12) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | ((c >> 6) & 0x3Fu)));
        out->push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
      } else {
        out->push_back('?');  // 孤立高位代理
      }
    } else if (c >= 0xDC00u && c <= 0xDFFFu) {
      out->push_back('?');  // 孤立低位代理
    } else {
      out->push_back(static_cast<char>(0xE0u | (c >> 12)));
      out->push_back(static_cast<char>(0x80u | ((c >> 6) & 0x3Fu)));
      out->push_back(static_cast<char>(0x80u | (c & 0x3Fu)));
    }
  }
  return true;
}

// 造托管字符串：任务书指定 il2cpp_string_new(UTF-8)；拿不到时退回 api::Table 的同名槽。
using StringNewFn = void* (*)(const char*);
StringNewFn StringNew() {
  static std::atomic<void*> cached{nullptr};
  void* raw = cached.load(std::memory_order_acquire);
  if (raw != nullptr) return reinterpret_cast<StringNewFn>(raw);
  StringNewFn fn = reinterpret_cast<StringNewFn>(kibo::api::RawExport("il2cpp_string_new"));
  if (fn == nullptr) {
    auto& table = kibo::api::Get();
    if (table.string_new != nullptr) fn = reinterpret_cast<StringNewFn>(table.string_new);
  }
  if (fn != nullptr) cached.store(reinterpret_cast<void*>(fn), std::memory_order_release);
  return fn;
}

void* MakeManagedString(const std::string& utf8) {
  StringNewFn fn = StringNew();
  if (fn == nullptr) {
    LogOnce("uid:string:noexport",
            "[Kibo/movement] customUid：il2cpp_string_new 不可用，无法生成替换字符串");
    return nullptr;
  }
  return fn(utf8.c_str());
}

// ============================================================ GC 根
// PC 用 ManagedRoot 保活 label 对象；这里用运行时导出的 gchandle 配对实现。
// 目的：1s 重扫 / 还原时对象可能已被 Unity 销毁，裸指针会 use-after-free。
using GcHandleNewFn = std::uint32_t (*)(void*, int);
using GcHandleFreeFn = void (*)(std::uint32_t);

GcHandleNewFn GcHandleNew() {
  static std::atomic<void*> cached{nullptr};
  void* raw = cached.load(std::memory_order_acquire);
  if (raw != nullptr) return reinterpret_cast<GcHandleNewFn>(raw);
  GcHandleNewFn fn = reinterpret_cast<GcHandleNewFn>(kibo::api::RawExport("il2cpp_gchandle_new"));
  if (fn != nullptr) cached.store(reinterpret_cast<void*>(fn), std::memory_order_release);
  return fn;
}

GcHandleFreeFn GcHandleFree() {
  static std::atomic<void*> cached{nullptr};
  void* raw = cached.load(std::memory_order_acquire);
  if (raw != nullptr) return reinterpret_cast<GcHandleFreeFn>(raw);
  GcHandleFreeFn fn = reinterpret_cast<GcHandleFreeFn>(kibo::api::RawExport("il2cpp_gchandle_free"));
  if (fn != nullptr) cached.store(reinterpret_cast<void*>(fn), std::memory_order_release);
  return fn;
}

class GcRoot final {
 public:
  GcRoot() = default;
  explicit GcRoot(void* object) { Reset(object); }
  ~GcRoot() { Reset(nullptr); }
  GcRoot(const GcRoot&) = delete;
  GcRoot& operator=(const GcRoot&) = delete;
  GcRoot(GcRoot&& other) noexcept : object_(other.object_), handle_(other.handle_) {
    other.object_ = nullptr;
    other.handle_ = 0;
  }
  GcRoot& operator=(GcRoot&& other) noexcept {
    if (this != &other) {
      Reset(nullptr);
      object_ = other.object_;
      handle_ = other.handle_;
      other.object_ = nullptr;
      other.handle_ = 0;
    }
    return *this;
  }

  void Reset(void* object) {
    if (handle_ != 0) {
      if (GcHandleFreeFn free_fn = GcHandleFree()) free_fn(handle_);
      handle_ = 0;
    }
    object_ = object;
    if (object != nullptr) {
      if (GcHandleNewFn new_fn = GcHandleNew()) {
        handle_ = new_fn(object, 0);
      } else {
        LogOnce("uid:nogcroot",
                "[Kibo/movement] customUid：缺 il2cpp_gchandle_new，label 对象不能保活"
                "（对象销毁后重扫可能读到坏指针）");
      }
    }
  }

  void* Get() const { return object_; }

 private:
  void* object_ = nullptr;
  std::uint32_t handle_ = 0;
};

// ============================================================ 状态
// 锁序：g_bind_mu -> g_mu。g_mu 内只做纯内存操作，绝不调用游戏方法。
std::mutex g_mu;                     // 保护 g_labels / g_known_uids / g_uid_text / g_reason
std::set<std::string> g_known_uids;  // PC known_uids：见过的原始 UID 串

struct Label {
  GcRoot root;              // 保活 + Get() 取组件指针
  void* get = nullptr;      // 该组件对应的 get_text（TMP_Text 或 UI.Text）
  bool tmp = true;          // true=TMP_Text 系，false=UnityEngine.UI.Text
  std::string original;     // 游戏原本的文本（含标记，例如 "UID: 1234567890"）
  std::string replacement;  // 我们写进去的文本
  std::string name;         // PC Label.name（UnityEngine.Object.get_name）
};
std::vector<std::unique_ptr<Label>> g_labels;  // g_mu

std::string g_uid_text = kDefaultText;  // g_mu（PC uid_text）
std::atomic<bool> g_on{false};          // PC uid_override
std::atomic<std::uint64_t> g_rewrites{0};
std::atomic<std::uint64_t> g_next_report_ms{0};
std::atomic<std::uint64_t> g_next_rescan_ms{0};
std::atomic<std::uint64_t> g_enabled_ms{0};   // 开启时刻（用于「开了但 0 命中」诊断）
std::atomic<bool> g_no_hit_warned{false};     // 「0 命中」警告只打一次
char g_reason[512] = "customUid 尚未初始化";  // g_mu

// 重入标记（PC UidPass / uid_rewriting）：我们自己写 setter 时不再二次改写。
thread_local bool t_rewriting = false;
struct RewriteGuard final {
  bool previous = t_rewriting;
  RewriteGuard() { t_rewriting = true; }
  ~RewriteGuard() { t_rewriting = previous; }
  RewriteGuard(const RewriteGuard&) = delete;
  RewriteGuard& operator=(const RewriteGuard&) = delete;
};

void SetReason(const char* why) {
  std::lock_guard<std::mutex> lk(g_mu);
  std::snprintf(g_reason, sizeof(g_reason), "%s", why != nullptr ? why : "未知原因");
}

// ============================================================ 绑定（PC 1112-1119）
struct Bindings {
  void* tmp_set = nullptr;        // TMPro.TMP_Text::set_text(1)
  void* tmp_internal = nullptr;   // TMPro.TMP_Text::SetTextInternal(1)
  void* ui_set = nullptr;         // UnityEngine.UI.Text::set_text(1)
  void* tmp_get = nullptr;        // TMPro.TMP_Text::get_text(0)
  void* ui_get = nullptr;         // UnityEngine.UI.Text::get_text(0)
  void* tmp_enable = nullptr;     // TMPro.TextMeshPro::OnEnable(0)
  void* tmp_ui_enable = nullptr;  // TMPro.TextMeshProUGUI::OnEnable(0)
  void* ui_enable = nullptr;      // UnityEngine.UI.Text::OnEnable(0)
  void* find_objects = nullptr;   // UnityEngine.Object::FindObjectsOfType(Type,bool)
  void* object_alive = nullptr;   // UnityEngine.Object::op_Implicit(Object)->bool
  void* object_name = nullptr;    // UnityEngine.Object::get_name(0)
  void* tmp_class = nullptr;      // class TMPro.TMP_Text（kibo::api::FindClass）
  void* ui_class = nullptr;       // class UnityEngine.UI.Text（kibo::api::FindClass）
};
Bindings g_bind;  // 只有 kReady 之前写；之后只读（g_on release 之后才被 detour 读）

enum class BindState { kUnknown = 0, kReady, kMissing };
BindState g_bind_state = BindState::kUnknown;
std::mutex g_bind_mu;
std::uint64_t g_next_bind_try_ms = 0;

bool EnsureBindings() {
  {
    std::lock_guard<std::mutex> lk(g_bind_mu);
    if (g_bind_state == BindState::kReady) return true;
    const std::uint64_t now = NowMs();
    if (now < g_next_bind_try_ms) return false;
    g_next_bind_try_ms = now + kBindRetryMs;
  }
  if (!kibo::game::Ready()) {
    SetReason("RVA 表/游戏进程未就绪（等 names 表加载）");
    return false;
  }
  Bindings resolved;
  resolved.tmp_set = kibo::game::Method("TMPro.TMP_Text::set_text", 1);
  resolved.tmp_internal = kibo::game::Method("TMPro.TMP_Text::SetTextInternal", 1);
  resolved.ui_set = kibo::game::Method("UnityEngine.UI.Text::set_text", 1);
  resolved.tmp_get = kibo::game::Method("TMPro.TMP_Text::get_text", 0);
  resolved.ui_get = kibo::game::Method("UnityEngine.UI.Text::get_text", 0);
  resolved.tmp_enable = kibo::game::Method("TMPro.TextMeshPro::OnEnable", 0);
  resolved.tmp_ui_enable = kibo::game::Method("TMPro.TextMeshProUGUI::OnEnable", 0);
  resolved.ui_enable = kibo::game::Method("UnityEngine.UI.Text::OnEnable", 0);
  resolved.find_objects = kibo::game::Method("UnityEngine.Object::FindObjectsOfType", 2);
  resolved.object_alive = kibo::game::Method("UnityEngine.Object::op_Implicit", 1);
  resolved.object_name = kibo::game::Method("UnityEngine.Object::get_name", 0);
  resolved.tmp_class = kibo::api::FindClass("TMPro.TMP_Text");
  resolved.ui_class = kibo::api::FindClass("UnityEngine.UI.Text");

  std::string missing;
  const auto need = [&missing](const void* fn, const char* name) {
    if (fn != nullptr) return;
    if (!missing.empty()) missing += ", ";
    missing += name;
  };
  need(resolved.tmp_set, "TMP_Text::set_text");
  need(resolved.tmp_internal, "TMP_Text::SetTextInternal");
  need(resolved.ui_set, "UI.Text::set_text");
  need(resolved.tmp_get, "TMP_Text::get_text");
  need(resolved.ui_get, "UI.Text::get_text");
  need(resolved.tmp_enable, "TextMeshPro::OnEnable");
  need(resolved.tmp_ui_enable, "TextMeshProUGUI::OnEnable");
  need(resolved.ui_enable, "UI.Text::OnEnable");
  need(resolved.find_objects, "Object::FindObjectsOfType(Type,bool)");
  need(resolved.object_alive, "Object::op_Implicit");
  need(resolved.object_name, "Object::get_name");
  need(resolved.tmp_class, "class TMPro.TMP_Text");
  need(resolved.ui_class, "class UnityEngine.UI.Text");
  need(reinterpret_cast<const void*>(StringNew()), "il2cpp_string_new");

  {
    std::lock_guard<std::mutex> lk(g_bind_mu);
    if (!missing.empty()) {
      g_bind_state = BindState::kMissing;
      char reason[512];
      std::snprintf(reason, sizeof(reason),
                    "customUid 绑定不完整（缺 %s）｜建议：确认游戏版本与 rva 表匹配",
                    missing.c_str());
      SetReason(reason);
      LogOnce("uid:bind:missing", "[Kibo/movement] %s", reason);
      return false;
    }
    g_bind = resolved;
    g_bind_state = BindState::kReady;
  }
  SetReason("customUid 未开启");
  LOGI("[Kibo/movement] customUid 绑定就绪（文本 setter hook 方案）："
       "TMP_Text.set_text/SetTextInternal、UI.Text.set_text、TextMeshPro(UGUI).OnEnable、"
       "FindObjectsOfType、get_text、il2cpp_string_new 全部可用");
  return true;
}

// ============================================================ PC ReplaceUid（509-534）
// 调用时必须持有 g_mu（读 g_uid_text / 写 g_known_uids）。返回空串 = 不该改。
std::string ReplaceUid(const std::string& text, std::string_view object_name) {
  if (text.empty() || text.size() > static_cast<std::size_t>(kMaxTextChars)) return {};
  std::string lower;
  lower.reserve(text.size());
  for (char c : text) lower.push_back(LowerAscii(c));
  std::string lower_name;
  lower_name.reserve(object_name.size());
  for (char c : object_name) lower_name.push_back(LowerAscii(c));

  auto marker = lower.find("uid");
  if (marker == std::string::npos) marker = lower.find("id:");
  if (marker == std::string::npos) marker = lower.find("id\xef\xbc\x9a");  // "id："（全角冒号）
  std::string out = text;
  if (marker == std::string::npos && lower_name.find("uid") == std::string::npos) {
    // 文本和对象名都没有 uid 标记：只替换「已知的原始 UID」（PC 的 known_uids 分支）。
    bool changed = false;
    for (const auto& known : g_known_uids) {
      for (std::size_t at = 0; (at = out.find(known, at)) != std::string::npos;) {
        if ((at > 0 && IsDigit(out[at - 1])) ||
            (at + known.size() < out.size() && IsDigit(out[at + known.size()]))) {
          at += known.size();
          continue;
        }
        out.replace(at, known.size(), g_uid_text);
        at += g_uid_text.size();
        changed = true;
      }
    }
    return changed ? out : std::string{};
  }

  const std::size_t begin =
      out.find_first_of("0123456789", marker == std::string::npos ? 0 : marker);
  if (begin == std::string::npos) return {};
  std::size_t end = out.find_first_not_of("0123456789", begin);
  if (end == std::string::npos) end = out.size();
  if (end - begin < 6) return {};
  const std::string found = out.substr(begin, end - begin);
  if (found != g_uid_text) g_known_uids.insert(found);
  out.replace(begin, end - begin, g_uid_text);
  return out;
}

// ============================================================ label 台账（PC SaveUid 535-542）
Label* FindLabelLocked(void* object) {  // 需要 g_mu
  if (object == nullptr) return nullptr;
  for (auto& label : g_labels) {
    if (label && label->root.Get() == object) return label.get();
  }
  return nullptr;
}

void SaveLabel(void* object, void* get, bool tmp, const std::string& original,
               const std::string& replacement, const std::string& name) {
  if (object == nullptr) return;
  std::lock_guard<std::mutex> lk(g_mu);
  Label* previous = FindLabelLocked(object);
  if (previous != nullptr) {
    previous->get = get;
    previous->tmp = tmp;
    previous->original = original;
    previous->replacement = replacement;
    previous->name = name;
    return;
  }
  auto label = std::make_unique<Label>();
  label->root.Reset(object);
  label->get = get;
  label->tmp = tmp;
  label->original = original;
  label->replacement = replacement;
  label->name = name;
  g_labels.push_back(std::move(label));
}

void EraseLabel(Label* label) {
  if (label == nullptr) return;
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto it = g_labels.begin(); it != g_labels.end(); ++it) {
    if (it->get() == label) {
      g_labels.erase(it);
      return;
    }
  }
}

std::size_t LabelCount() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_labels.size();
}

bool HasLabels() { return LabelCount() > 0; }

// ============================================================ 游戏侧只读调用
bool ObjectAlive(void* object) {
  if (object == nullptr) return false;
  if (g_bind.object_alive == nullptr) return true;  // 名字缺：不敢判死
  return CallR<bool>(g_bind.object_alive, object);
}

std::string ObjectName(void* object) {
  std::string name;
  if (object == nullptr || g_bind.object_name == nullptr) return name;
  void* text = CallR<void*>(g_bind.object_name, object);
  (void)ReadManagedString(text, &name);
  return name;
}

// ============================================================ hook 句柄
kibo::hook::MethodHook g_tmp_hook;            // TMP_Text::set_text
kibo::hook::MethodHook g_internal_hook;       // TMP_Text::SetTextInternal
kibo::hook::MethodHook g_ui_hook;             // UI.Text::set_text
kibo::hook::MethodHook g_tmp_enable_hook;     // TextMeshPro::OnEnable
kibo::hook::MethodHook g_tmp_ui_enable_hook;  // TextMeshProUGUI::OnEnable
kibo::hook::MethodHook g_ui_enable_hook;      // UI.Text::OnEnable

void* g_orig_tmp = nullptr;            // trampoline: TMP_Text::set_text
void* g_orig_internal = nullptr;       // trampoline: TMP_Text::SetTextInternal
void* g_orig_ui = nullptr;             // trampoline: UI.Text::set_text
void* g_orig_tmp_enable = nullptr;     // trampoline: TextMeshPro::OnEnable
void* g_orig_tmp_ui_enable = nullptr;  // trampoline: TextMeshProUGUI::OnEnable
void* g_orig_ui_enable = nullptr;      // trampoline: UI.Text::OnEnable

using SetterFn = void (*)(void*, void*, const void*);
using EnableFn = void (*)(void*, const void*);

// 6 个 hook 的累计命中（只用于诊断日志）。
std::uint64_t HookHits() {
  return g_tmp_hook.Hits() + g_internal_hook.Hits() + g_ui_hook.Hits() +
         g_tmp_enable_hook.Hits() + g_tmp_ui_enable_hook.Hits() + g_ui_enable_hook.Hits();
}

// 通过 trampoline 调 setter 时必须带真实 MethodInfo：trampoline 不在 game::Method 的
// fn -> MethodInfo 登记表里，CallR 反查会拿到 nullptr。
void InvokeSetter(void* fn, const void* mi, void* self, void* value) {
  if (fn == nullptr) return;
  try {
    reinterpret_cast<SetterFn>(fn)(self, value, mi);
  } catch (...) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 8) {
      LOGW("[Kibo/movement] set_text 调用抛异常（已捕获）：fn=%p", fn);
    }
  }
}

struct SetterRef {
  void* fn = nullptr;
  const void* mi = nullptr;
};

// 优先用 trampoline：直接调被 hook 的入口会再进一次 detour（虽然重入标志会转发，没必要）。
SetterRef SetterFor(bool tmp) {
  if (tmp) {
    if (g_orig_tmp != nullptr) return SetterRef{g_orig_tmp, g_tmp_hook.MethodInfo()};
    return SetterRef{g_bind.tmp_set, kibo::game::MethodInfoForPointer(g_bind.tmp_set)};
  }
  if (g_orig_ui != nullptr) return SetterRef{g_orig_ui, g_ui_hook.MethodInfo()};
  return SetterRef{g_bind.ui_set, kibo::game::MethodInfoForPointer(g_bind.ui_set)};
}

void* GetterFor(bool tmp) { return tmp ? g_bind.tmp_get : g_bind.ui_get; }

// ============================================================ 改写计数日志
void NoteRewrite(const std::string& from, const std::string& to, const std::string& name) {
  const std::uint64_t count = g_rewrites.fetch_add(1, std::memory_order_relaxed) + 1;
  if (count == 1) {
    LOGI("[Kibo/movement] customUid 首次改写：\"%s\" -> \"%s\"（label=%s）", from.c_str(),
         to.c_str(), name.c_str());
  }
}

// 诊断：文本里有 6+ 位数字、但对象名/文本都没有 uid / id: 标记 → 不改写（PC 同款保守）。
// 只记前 12 个不同的对象名（每个名字一条），方便上机确认「UID label 到底叫什么」。
void NoteUnmatchedLabel(const std::string& name, const std::string& text) {
  if (name.empty()) return;
  static std::mutex miss_mu;
  static std::set<std::string> seen;
  {
    std::lock_guard<std::mutex> lk(miss_mu);
    if (seen.size() >= 12 || !seen.insert(name).second) return;
  }
  LOGW("[Kibo/movement] customUid 候选未命中：label=\"%s\" 文本=\"%s\""
       "（文本/对象名都没有 uid / id: 标记，未改写；若这正是 UID，需要扩匹配规则）",
       name.c_str(), text.c_str());
}

// 诊断：hook 命中但调用点的 MethodInfo 与绑定时的不同 → 不改写，原样转发。
// 只记前 6 个不同的 target，避免刷屏（上机 grep「不匹配」即可判断是不是这原因）。
void NoteMethodMismatch(const kibo::hook::MethodHook& hook, const void* method) {
  static std::mutex mismatch_mu;
  static std::set<const void*> seen;
  {
    std::lock_guard<std::mutex> lk(mismatch_mu);
    if (seen.size() >= 6 || !seen.insert(hook.Target()).second) return;
  }
  LOGW("[Kibo/movement] customUid hook 收到不匹配的 MethodInfo：target=%p got=%p expect=%p"
       "（本次原样转发，不改写）",
       hook.Target(), method, hook.MethodInfo());
}

// ============================================================ label 观察（PC ObserveUidLabel 586-603）
// 调用方必须已经置 t_rewriting（RewriteGuard）。
void ObserveLabel(void* object, bool tmp) {
  if (object == nullptr) return;
  if (!ObjectAlive(object)) return;
  void* get = GetterFor(tmp);
  const SetterRef setter = SetterFor(tmp);
  if (get == nullptr || setter.fn == nullptr) return;
  void* current = CallR<void*>(get, object);
  std::string incoming;
  if (!ReadManagedString(current, &incoming)) return;
  if (incoming.size() > kMaxTextBytes) return;
  if (!HasUidDigits(incoming)) return;  // PC: 只有含 6+ 位数字的 label 才接管

  std::string text = incoming;
  std::string name = ObjectName(object);
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (Label* previous = FindLabelLocked(object)) {
      if (incoming == previous->replacement) text = previous->original;
      if (name.empty()) name = previous->name;
    }
  }
  std::string replacement;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    replacement = ReplaceUid(text, name);
  }
  if (replacement.empty()) return;
  SaveLabel(object, get, tmp, text, replacement, name);
  if (replacement == incoming) return;
  // 造串紧跟 set 调用：中间不再有托管分配，字符串不会被 GC 回收。
  if (void* value = MakeManagedString(replacement)) {
    InvokeSetter(setter.fn, setter.mi, object, value);
    NoteRewrite(text, replacement, name);
  }
}

// ============================================================ setter detour（PC DispatchUid 552-585）
void DispatchSetter(void* original, kibo::hook::MethodHook& hook, void* self, void* value,
                    const void* method, bool tmp) {
  if (original == nullptr) return;
  if (!g_on.load(std::memory_order_acquire) || t_rewriting) {
    reinterpret_cast<SetterFn>(original)(self, value, method);
    return;
  }
  if (!hook.MatchesMethod(method)) {
    NoteMethodMismatch(hook, method);
    reinterpret_cast<SetterFn>(original)(self, value, method);
    return;
  }
  hook.NoteHit();
  void* outgoing = value;
  RewriteGuard guard;
  // 热路径快速排除：没有连续 6+ 位数字的文本，PC 的两条替换路径都不可能命中，
  // 连 System.String 都不需要拷。命中计数已经 +1，日志里仍能看出 hook 在被调用。
  if (self == nullptr || !HasUidDigits16(value)) {
    reinterpret_cast<SetterFn>(original)(self, value, method);
    return;
  }
  try {
    {
      std::string incoming;
      if (ReadManagedString(value, &incoming) && incoming.size() <= kMaxTextBytes) {
        std::string text = incoming;
        std::string name;
        void* get = nullptr;
        bool known = false;
        {
          std::lock_guard<std::mutex> lk(g_mu);
          if (Label* previous = FindLabelLocked(self)) {
            known = true;
            if (incoming == previous->replacement) text = previous->original;
            name = previous->name;
            get = previous->get;
          }
        }
        if (!known) {
          if (HasUidDigits(text)) name = ObjectName(self);
          get = GetterFor(tmp);
        }
        std::string replacement;
        {
          std::lock_guard<std::mutex> lk(g_mu);
          replacement = ReplaceUid(text, name);
        }
        if (!replacement.empty() && get != nullptr) {
          SaveLabel(self, get, tmp, text, replacement, name);
          if (replacement != incoming) {
            // 造串紧跟转发调用：中间不再有托管分配，字符串不会被 GC 回收。
            if (void* new_value = MakeManagedString(replacement)) outgoing = new_value;
            NoteRewrite(text, replacement, name);
          }
        } else if (!known && replacement.empty() && HasUidDigits(text)) {
          NoteUnmatchedLabel(name, text);
        }
      }
    }
  } catch (...) {
    // 保持游戏原 setter 的行为（异常不能逃出 detour）
  }
  reinterpret_cast<SetterFn>(original)(self, outgoing, method);
}

void UidTmpDetour(void* self, void* value, const void* method) {
  DispatchSetter(g_orig_tmp, g_tmp_hook, self, value, method, true);
}

void UidInternalDetour(void* self, void* value, const void* method) {
  DispatchSetter(g_orig_internal, g_internal_hook, self, value, method, true);
}

void UidUiDetour(void* self, void* value, const void* method) {
  DispatchSetter(g_orig_ui, g_ui_hook, self, value, method, false);
}

// ============================================================ OnEnable detour（PC DispatchUidEnable 604-614）
void DispatchEnable(void* original, kibo::hook::MethodHook& hook, void* self,
                    const void* method, bool tmp) {
  if (original == nullptr) return;
  reinterpret_cast<EnableFn>(original)(self, method);  // PC: 先跑原方法
  if (!g_on.load(std::memory_order_acquire) || t_rewriting || !hook.MatchesMethod(method)) return;
  hook.NoteHit();
  if (self == nullptr) return;
  // 序列化/克隆出来的文本可能没走 set_text，组件启用时补一次观察（PC 注释 607-608）。
  RewriteGuard guard;
  try {
    ObserveLabel(self, tmp);
  } catch (...) {
    // 保证原方法已经成功返回
  }
}

void UidTmpEnableDetour(void* self, const void* method) {
  DispatchEnable(g_orig_tmp_enable, g_tmp_enable_hook, self, method, true);
}

void UidTmpUiEnableDetour(void* self, const void* method) {
  DispatchEnable(g_orig_tmp_ui_enable, g_tmp_ui_enable_hook, self, method, true);
}

void UidUiEnableDetour(void* self, const void* method) {
  DispatchEnable(g_orig_ui_enable, g_ui_enable_hook, self, method, false);
}

// ============================================================ 安装 hook（PC EnableUid 615-635）
bool InstallOne(const char* name, kibo::hook::MethodHook& hook, void* method, void* detour,
                void** original) {
  if (hook.Installed()) return true;
  if (method == nullptr) {
    LOGW("[Kibo/movement] customUid hook 目标未解析：%s（跳过）", name);
    return false;
  }
  std::string error;
  if (!hook.Install(kibo::hook::DefaultApi(), method, detour, original, error)) {
    LOGE("[Kibo/movement] customUid hook 安装失败：%s｜MH 错误：%s", name, error.c_str());
    return false;
  }
  LOGI("[Kibo/movement] customUid hook 已装 %s target=%p trampoline=%p mi=%p", name,
       hook.Target(), hook.Original(), hook.MethodInfo());
  return true;
}

bool EnableHooks() {
  bool ok = true;
  if (!InstallOne("TMPro.TMP_Text.set_text", g_tmp_hook, g_bind.tmp_set,
                  reinterpret_cast<void*>(&UidTmpDetour), &g_orig_tmp)) {
    ok = false;
  }
  if (!InstallOne("TMPro.TMP_Text.SetTextInternal", g_internal_hook, g_bind.tmp_internal,
                  reinterpret_cast<void*>(&UidInternalDetour), &g_orig_internal)) {
    ok = false;
  }
  if (!InstallOne("UnityEngine.UI.Text.set_text", g_ui_hook, g_bind.ui_set,
                  reinterpret_cast<void*>(&UidUiDetour), &g_orig_ui)) {
    ok = false;
  }
  if (!InstallOne("TMPro.TextMeshPro.OnEnable", g_tmp_enable_hook, g_bind.tmp_enable,
                  reinterpret_cast<void*>(&UidTmpEnableDetour), &g_orig_tmp_enable)) {
    ok = false;
  }
  if (!InstallOne("TMPro.TextMeshProUGUI.OnEnable", g_tmp_ui_enable_hook, g_bind.tmp_ui_enable,
                  reinterpret_cast<void*>(&UidTmpUiEnableDetour), &g_orig_tmp_ui_enable)) {
    ok = false;
  }
  if (!InstallOne("UnityEngine.UI.Text.OnEnable", g_ui_enable_hook, g_bind.ui_enable,
                  reinterpret_cast<void*>(&UidUiEnableDetour), &g_orig_ui_enable)) {
    ok = false;
  }
  return ok;
}

// ============================================================ 启动扫描（PC ApplyUid 647-678）
void* GetTypeFn() {
  static std::atomic<void*> cached{nullptr};
  void* raw = cached.load(std::memory_order_acquire);
  if (raw != nullptr) return raw;
  raw = reinterpret_cast<void*>(kibo::api::RawExport("il2cpp_class_get_type"));
  if (raw != nullptr) cached.store(raw, std::memory_order_release);
  return raw;
}

void* TypeObjectFn() {
  static std::atomic<void*> cached{nullptr};
  void* raw = cached.load(std::memory_order_acquire);
  if (raw != nullptr) return raw;
  raw = reinterpret_cast<void*>(kibo::api::RawExport("il2cpp_type_get_object"));
  if (raw != nullptr) cached.store(raw, std::memory_order_release);
  return raw;
}

void* ClassTypeObject(void* klass) {
  if (klass == nullptr) return nullptr;
  void* get_type = GetTypeFn();
  void* type_object = TypeObjectFn();
  if (get_type == nullptr || type_object == nullptr) return nullptr;
  void* type = reinterpret_cast<void* (*)(void*)>(get_type)(klass);
  return type != nullptr ? reinterpret_cast<void* (*)(void*)>(type_object)(type) : nullptr;
}

void ScanAll() {
  RewriteGuard guard;
  struct Entry {
    void* klass;
    const char* name;
    bool tmp;
  };
  const Entry entries[] = {{g_bind.tmp_class, "TMPro.TMP_Text", true},
                           {g_bind.ui_class, "UnityEngine.UI.Text", false}};
  std::size_t scanned = 0;
  for (const Entry& entry : entries) {
    std::string key = std::string("uid:scan:") + entry.name;
    void* type = ClassTypeObject(entry.klass);
    if (type == nullptr || g_bind.find_objects == nullptr) {
      LogOnce(key.c_str(),
              "[Kibo/movement] customUid：%s 的类/Type 解析不可用，跳过启动扫描"
              "（setter hook 仍会改写新文本）",
              entry.name);
      continue;
    }
    void* array = CallR<void*>(g_bind.find_objects, type, true);
    if (array == nullptr) continue;
    const int32_t length =
        *reinterpret_cast<const int32_t*>(reinterpret_cast<uintptr_t>(array) + kArrayLenOff);
    if (length <= 0 || length > kMaxArrayElements) continue;
    const uintptr_t data = reinterpret_cast<uintptr_t>(array) + kArrayDataOff;
    for (int32_t i = 0; i < length; ++i) {
      auto* object = *reinterpret_cast<void**>(data + static_cast<uintptr_t>(i) * sizeof(void*));
      if (object == nullptr) continue;
      ObserveLabel(object, entry.tmp);
      ++scanned;
    }
  }
  LOGI("[Kibo/movement] customUid：启动扫描完成，检查 %zu 个文本组件，台账 %zu 个 label", scanned,
       LabelCount());
}

// ============================================================ 每秒重扫（PC RefreshUidLabels 679-696）
void RefreshLabels() {
  RewriteGuard guard;
  std::vector<Label*> snapshot;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    snapshot.reserve(g_labels.size());
    for (auto& label : g_labels) snapshot.push_back(label.get());
  }
  for (Label* label : snapshot) {
    if (label == nullptr) continue;
    void* object = label->root.Get();
    if (object == nullptr || !ObjectAlive(object)) {
      EraseLabel(label);
      continue;
    }
    void* get = nullptr;
    bool tmp = true;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      get = label->get;
      tmp = label->tmp;
    }
    const SetterRef setter = SetterFor(tmp);
    if (get == nullptr || setter.fn == nullptr) continue;
    void* current = CallR<void*>(get, object);
    std::string incoming;
    if (!ReadManagedString(current, &incoming)) continue;
    if (incoming.size() > kMaxTextBytes) continue;
    std::string text;
    std::string name;
    std::string replacement;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      text = incoming == label->replacement ? label->original : incoming;
      name = label->name;
      replacement = ReplaceUid(text, name);
      if (!replacement.empty()) {
        label->original = text;
        label->replacement = replacement;
      }
    }
    if (replacement.empty()) {
      EraseLabel(label);
      continue;
    }
    // PC: 文本没变就不重写，避免无谓地让 TMP 重建几何。
    if (incoming == replacement) continue;
    if (void* value = MakeManagedString(replacement)) {
      InvokeSetter(setter.fn, setter.mi, object, value);
      NoteRewrite(text, replacement, name);
    }
  }
}

// ============================================================ 关闭还原（PC RestoreUid 636-646）
std::size_t RestoreLabels() {
  RewriteGuard guard;
  std::vector<Label*> snapshot;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    snapshot.reserve(g_labels.size());
    for (auto& label : g_labels) snapshot.push_back(label.get());
  }
  std::size_t restored = 0;
  for (Label* label : snapshot) {
    if (label == nullptr) continue;
    void* object = label->root.Get();
    if (object == nullptr || !ObjectAlive(object)) continue;
    void* get = nullptr;
    bool tmp = true;
    std::string original;
    std::string replacement;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      get = label->get;
      tmp = label->tmp;
      original = label->original;
      replacement = label->replacement;
    }
    const SetterRef setter = SetterFor(tmp);
    if (get == nullptr || setter.fn == nullptr) continue;
    void* current = CallR<void*>(get, object);
    std::string incoming;
    if (!ReadManagedString(current, &incoming)) continue;
    // PC: 不覆盖游戏后来自己改过的 label。
    if (incoming != replacement) continue;
    if (void* value = MakeManagedString(original)) {
      InvokeSetter(setter.fn, setter.mi, object, value);
      ++restored;
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_labels.clear();
    g_known_uids.clear();
  }
  return restored;
}

}  // namespace

// ============================================================ 对外接口
bool Available() { return EnsureBindings(); }

const char* Reason() {
  static thread_local char buffer[512];
  std::lock_guard<std::mutex> lk(g_mu);
  std::snprintf(buffer, sizeof(buffer), "%s", g_reason);
  return buffer;
}

bool SetEnabled(bool on) {
  if (!on) {
    RestoreAll();
    return true;
  }
  if (!EnsureBindings()) {
    return LogFailOnce("uid:notready", "[Kibo/movement] customUid 不可用：%s", Reason());
  }
  if (g_on.load(std::memory_order_acquire)) {
    RefreshLabels();  // PC 1230: 已开启时只重扫台账
    return true;
  }
  if (!EnableHooks()) {
    SetReason("customUid 不可用：文本 setter/OnEnable hook 安装失败（见 [Kibo/movement] / [Kibo/hook]）");
    return LogFailOnce(
        "uid:hook:fail",
        "[Kibo/movement] customUid 开启失败：hook 安装失败｜建议：看 [Kibo/hook] 的 MH 错误");
  }
  g_rewrites.store(0, std::memory_order_relaxed);
  g_next_report_ms.store(0, std::memory_order_relaxed);
  g_next_rescan_ms.store(0, std::memory_order_relaxed);
  g_enabled_ms.store(NowMs(), std::memory_order_relaxed);
  g_no_hit_warned.store(false, std::memory_order_relaxed);
  g_on.store(true, std::memory_order_release);
  ScanAll();
  std::string text;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    text = g_uid_text;
  }
  SetReason("customUid 已开启");
  LOGI("[Kibo/movement] customUid 已开启：hook=3 个文本 setter + 3 个 OnEnable，替换值=\"%s\"，"
       "台账 %zu 个 label",
       text.c_str(), LabelCount());
  return true;
}

bool SetText(const char* text) {
  if (text == nullptr) {
    return LogFailOnce("uid:text:null", "[Kibo/movement] customUidText 为空（null）");
  }
  const std::string value(text);
  if (value.empty() || value.size() > kMaxTextBytes) {
    return LogFailOnce("uid:text:len",
                       "[Kibo/movement] customUidText 必须是 1..%zu 字节（当前 %zu 字节）", kMaxTextBytes,
                       value.size());
  }
  const bool on = g_on.load(std::memory_order_acquire);
  // PC 1270: 开启状态下改文本前先确认可用，失败就不落库。
  if (on && !EnsureBindings()) {
    return LogFailOnce("uid:text:notready", "[Kibo/movement] customUidText 未生效：%s", Reason());
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_uid_text = value;
  }
  LOGI("[Kibo/movement] customUidText 已保存：\"%s\"（%s）", value.c_str(),
       on ? "开关已开，立即重扫" : "开关未开");
  if (!on) return true;
  RefreshLabels();  // PC 1272
  return true;
}

void RestoreAll() {
  const bool was_on = g_on.exchange(false, std::memory_order_acq_rel);
  const bool had_labels = HasLabels();
  const std::uint64_t rewrites = g_rewrites.load(std::memory_order_relaxed);
  const std::size_t restored = RestoreLabels();
  g_rewrites.store(0, std::memory_order_relaxed);
  g_next_report_ms.store(0, std::memory_order_relaxed);
  g_next_rescan_ms.store(0, std::memory_order_relaxed);
  g_enabled_ms.store(0, std::memory_order_relaxed);
  if (was_on || had_labels || restored > 0) {
    SetReason("customUid 已关闭");
    LOGI("[Kibo/movement] customUid 关闭还原：已还原 %zu 个 label 文本，hook 保留（passthrough），"
         "本轮累计改写 n=%llu",
         restored, static_cast<unsigned long long>(rewrites));
  }
}

void TickFrame() {
  if (!g_on.load(std::memory_order_acquire)) return;
  const std::uint64_t now = NowMs();
  // 开启期间每 1s 重扫已有 label（PC 1332）。
  if (now >= g_next_rescan_ms.load(std::memory_order_relaxed)) {
    g_next_rescan_ms.store(now + kRescanMs, std::memory_order_relaxed);
    RefreshLabels();
  }
  // 诊断：开启 10s 还没有任何 hook 命中 → 这些文本不走 TMP_Text/UI.Text setter。
  const std::uint64_t enabled_ms = g_enabled_ms.load(std::memory_order_relaxed);
  if (enabled_ms != 0 && now >= enabled_ms + 10000 && !g_no_hit_warned.exchange(true)) {
    if (HookHits() == 0) {
      LOGW("[Kibo/movement] customUid 开启 10s：文本 setter/OnEnable hook 命中=0｜"
           "若界面 UID 没变，说明这些文本不经过 TMP_Text/UI.Text 的 setter（需要换 hook 点）");
    }
  }
  // 累计改写：30s 一条（同时汇报 6 个 hook 的命中，便于判断 hook 有没有被调用）。
  if (now >= g_next_report_ms.load(std::memory_order_relaxed)) {
    g_next_report_ms.store(now + kReportMs, std::memory_order_relaxed);
    std::string text;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      text = g_uid_text;
    }
    LOGI("[Kibo/movement] customUid 累计改写 n=%llu 台账=%zu 自定义文本=\"%s\"｜"
         "hook 命中 set_text=%llu internal=%llu ui=%llu onEnable=%llu/%llu/%llu",
         static_cast<unsigned long long>(g_rewrites.load(std::memory_order_relaxed)), LabelCount(),
         text.c_str(), static_cast<unsigned long long>(g_tmp_hook.Hits()),
         static_cast<unsigned long long>(g_internal_hook.Hits()),
         static_cast<unsigned long long>(g_ui_hook.Hits()),
         static_cast<unsigned long long>(g_tmp_enable_hook.Hits()),
         static_cast<unsigned long long>(g_tmp_ui_enable_hook.Hits()),
         static_cast<unsigned long long>(g_ui_enable_hook.Hits()));
  }
}

}  // namespace uid
}  // namespace movement
}  // namespace features
}  // namespace kibo

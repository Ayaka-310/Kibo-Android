// 大地图传送（MapTeleport）：读 PageBigMap 的地图数据，把光标/屏幕中心投影成
// 世界坐标，再走两段式地面传送（见 teleport.cpp GroundTeleport）。
// 移植自 Kibo src/features/world_map.cpp：
//   MapAction() / CursorPoint() / MatrixPoint() / CurrentWorld() / GroundTeleport()
//
// 名字依据（dump.cs，逐条用 tools/rvadb 核对）：
//   UIManager::IsPageShowed(string):bool / GetPage(string):Page / Close(string,UIOptions,Action,bool)
//   PageBigMap::mapData @0xA78 / m_imgMap @0x9A8
//   MapBuilderData::sceneId @0x18 / l2WMatrix @0x98 / get_areaId(0) / LocalToWorld(Vector3):Vector3
//   CameraManager::get_uiCamera(0) 静态
//   Screen::get_width/get_height(0) 静态
//   RectTransformUtility::ScreenPointToLocalPointInRectangle(RectTransform,Vector2,Camera,ref Vector2)
//   Input::get_mousePosition(0) 静态
//   AzurWorld::get_proxyCenter(0) 静态 -> ProxyManager::get_curWorldId(0)
//   TDWorldAreaTable::GetData(int,bool):TDWorldArea（按名字解析，解析不到时退回 search=200）
//   TDWorldArea::get_height(0):float
//
// 传送抑制（PC world_map.cpp 119-161 / 305-320，本次新增）：
//   AzurWorld::get_positionMgr(0) 静态 -> PositionManager
//   PositionManager::m_Controller @0x48 -> PositionController::get_MyPlayer(0)
//     -> MyPlayerPositionComponent（m_check @0x38:bool）
//   PositionManager::CheckPlayerPos(bool) / MyPlayerPositionComponent::CheckPlayerPos(bool)
//   MyPlayerPositionComponent::PlayerToOutStuck(bool)  ← inline hook 目标
//
// 与 Windows 原版的差异：
//   - 光标来源：PC 用 GetCursorPos+ScreenToClient 换算到 Unity 屏幕坐标；Android 没有窗口，
//     用 Input.mousePosition（触屏上是最后一次触摸位置，Unity 屏幕坐标，左下原点）。
//     取不到（0/越界）时退化为屏幕中心（把目标拖到屏幕中央再点传送）。
//   - 抑制时机比 PC 早一段：PC 在 GroundTeleport 的「等待落地」分支才 AcquireChecks，
//     本实现为了覆盖「关地图」这一步（旧版自动关地图后 NavmeshCut Burst 崩溃的窗口），
//     在 Action 里 Close 之前就开抑制，落地/超时/失败时恢复。其余逻辑与 PC 同序。
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include "features/world/common.hpp"
#include "kibo/api.hpp"
#include "kibo/lua.hpp"
#include "kibo/minhook.hpp"

namespace kibo {
namespace world {
namespace {

const char* const kPageShownNames[] = {"Azur.Gameplay.UI.UIManager::IsPageShowed", nullptr};
const char* const kGetPageNames[] = {"Azur.Gameplay.UI.UIManager::GetPage", nullptr};
const char* const kCloseNames[] = {"Azur.Gameplay.UI.UIManager::Close", nullptr};
const char* const kUiCameraNames[] = {"Lens.Framework.Managers.CameraManager::get_uiCamera", nullptr};
const char* const kScreenWNames[] = {"UnityEngine.Screen::get_width", nullptr};
const char* const kScreenHNames[] = {"UnityEngine.Screen::get_height", nullptr};
const char* const kScreenToLocalNames[] = {
    "UnityEngine.RectTransformUtility::ScreenPointToLocalPointInRectangle", nullptr};
const char* const kMousePosNames[] = {"UnityEngine.Input::get_mousePosition", nullptr};
const char* const kProxyNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_proxyCenter", nullptr};
const char* const kCurWorldNames[] = {
    "Azur.Gameplay.World.Proxy.ProxyManager::get_curWorldId", nullptr};
const char* const kLocalToWorldNames[] = {
    "Lens.Gameplay.UI.Map.MapBuilderData::LocalToWorld", nullptr};

MethodSlot kPageShown{kPageShownNames, 1};
MethodSlot kGetPage{kGetPageNames, 1};
MethodSlot kClose{kCloseNames, 4};
MethodSlot kUiCamera{kUiCameraNames, 0};
MethodSlot kScreenW{kScreenWNames, 0};
MethodSlot kScreenH{kScreenHNames, 0};
MethodSlot kScreenToLocal{kScreenToLocalNames, 4};
MethodSlot kMousePos{kMousePosNames, 0};
MethodSlot kProxy{kProxyNames, 0};
MethodSlot kCurWorld{kCurWorldNames, 0};
MethodSlot kLocalToWorld{kLocalToWorldNames, 1};

FieldSlot kPageMapData{"Lens.Gameplay.UI.PageBigMap::mapData"};
FieldSlot kPageRect{"Lens.Gameplay.UI.PageBigMap::m_imgMap"};
FieldSlot kSceneId{"Lens.Gameplay.UI.Map.MapBuilderData::sceneId"};
FieldSlot kL2W{"Lens.Gameplay.UI.Map.MapBuilderData::l2WMatrix"};

// ---------------------------------------------------------------- 传送抑制 hook
// PC world_map.cpp：PositionManager.CheckPlayerPos(false) + 记录 component.m_check →
// hook MyPlayerPositionComponent.PlayerToOutStuck（抑制期间直接 return）→ 落地/超时恢复。
const char* const kPositionMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_positionMgr", nullptr};
const char* const kManagerCheckNames[] = {
    "Azur.Gameplay.PlayerModule.PositionManager::CheckPlayerPos", nullptr};
const char* const kGetMyPlayerNames[] = {
    "Azur.Gameplay.PlayerModule.PositionController::get_MyPlayer", nullptr};
const char* const kComponentCheckNames[] = {
    "Azur.Gameplay.PlayerModule.MyPlayerPositionComponent::CheckPlayerPos", nullptr};
const char* const kInfoTipEscNames[] = {"Lens.Gameplay.UI.PageCommonInfoTip::OnEsc", nullptr};
const char* const kCommonTipEscNames[] = {"Lens.Gameplay.UI.PageCommonTip::OnEsc", nullptr};
const char* const kOutStuckNames[] = {
    "Azur.Gameplay.PlayerModule.MyPlayerPositionComponent::PlayerToOutStuck", nullptr};

MethodSlot kPositionMgr{kPositionMgrNames, 0};
MethodSlot kManagerCheck{kManagerCheckNames, 1};
MethodSlot kGetMyPlayer{kGetMyPlayerNames, 0};
MethodSlot kComponentCheck{kComponentCheckNames, 1};
MethodSlot kInfoTipEsc{kInfoTipEscNames, 0};
MethodSlot kCommonTipEsc{kCommonTipEscNames, 0};
MethodSlot kOutStuck{kOutStuckNames, 1};
FieldSlot kManagerController{"Azur.Gameplay.PlayerModule.PositionManager::m_Controller"};
FieldSlot kComponentCheckField{"Azur.Gameplay.PlayerModule.MyPlayerPositionComponent::m_check"};

// 旧版「传送后自动关闭大地图」在关页面窗口里触发 CheckPlayerPos/PlayerToOutStuck 把玩家
// 拉回，随后 NavmeshCut Burst job 崩溃，因此上一版把 Close 整段停用了。抑制 hook 就绪后
// 重新启用；再出问题把这里改 false（只关闭自动关地图，传送本身不受影响）。
constexpr bool kEnableMapAutoClose = true;  // 由"传送后自动关闭大地图"开关控制；关页面延后到落地完成后执行
// PC 同款：抑制 hook 装不上时地图传送整体不可用（PC Available 要求 out_stuck hook healthy）。
// 若某版本 hook 目标不可 patch、又希望保留「能传送但不抑制」的旧行为，把它改成 false。
constexpr bool kRequireSuppressHook = true;

// IL2CPP 生成体的真实 ABI：void This:PlayerToOutStuck(this, bool value, const MethodInfo*)。
// bool 走 GPR（x1），PC 提醒过「不要把它规范成 C++ bool」，这里按 64 位原样转发。
using OutStuckFn = void (*)(void* self, uint64_t raw_second, const void* method);
OutStuckFn g_out_stuck_original = nullptr;
std::atomic<bool> g_suppress{false};
std::atomic<void*> g_suppress_owner{nullptr};
std::atomic<unsigned> g_suppressed_calls{0};
std::atomic<void*> g_out_stuck_mi{nullptr};  // 该入口的 MethodInfo（PC out_stuck_hook.MatchesMethod）
std::atomic<int> g_hook_state{0};  // 0=未装 1=已装 -1=失败
std::mutex g_hook_mu;
std::string g_hook_error;

void OutStuckDetour(void* self, uint64_t raw_second, const void* method) {
  // 只处理 PlayerToOutStuck 这个入口：如果 MethodInfo 对不上（同一入口被别的
  // 方法共享 / AOT 走的不是这个 MI），一律原样转发，绝不误吞。
  void* expect = g_out_stuck_mi.load(std::memory_order_acquire);
  if (expect != nullptr && method != expect) {
    if (g_suppress.load(std::memory_order_acquire)) {
      // 抑制期间 MethodInfo 对不上 = 抑制不会生效（只影响本次；转发原函数）。
      // 打一条一次性日志，便于上机确认 hook 是否真的命中。
      LogOnce("world.map.hook.mi",
              "[Kibo] world: PlayerToOutStuck 入口 MethodInfo 不匹配（expect=%p got=%p），"
              "本次不抑制",
              expect, const_cast<void*>(method));
    }
    if (g_out_stuck_original != nullptr) g_out_stuck_original(self, raw_second, method);
    return;
  }
  if (g_suppress.load(std::memory_order_acquire)) {
    void* owner = g_suppress_owner.load(std::memory_order_acquire);
    if (owner != nullptr && self == owner) {
      if (g_suppressed_calls.fetch_add(1, std::memory_order_relaxed) == 0) {
        LogOnce("world.map.hook.hit",
                "[Kibo] world: 传送抑制已拦截 PlayerToOutStuck（第 1 次）");
      }
      return;  // 抑制：直接吞掉本次「掉出安全区」修正
    }
  }
  if (g_out_stuck_original != nullptr) g_out_stuck_original(self, raw_second, method);
}

bool CoreReady();  // 定义在下方（开关可用性需要它）

// 元数据是否齐（不装 hook，可在任意线程调用；菜单可用性用）。
bool HookMetaReady() {
  return kPositionMgr.Ok() && kManagerCheck.Ok() && kGetMyPlayer.Ok() && kComponentCheck.Ok() &&
         kOutStuck.Ok() && kManagerController.Get(nullptr) && kComponentCheckField.Get(nullptr);
}

bool HookReady() { return g_hook_state.load(std::memory_order_acquire) == 1; }
bool HookFailed() { return g_hook_state.load(std::memory_order_acquire) < 0; }

// 开关/动作的可用性（在 CoreReady 之前就被 Register 的 lambda 调用，所以这里各查各的）。
bool EnableAvailable() {
  if (!CoreReady() || !HookMetaReady()) return false;
  return kRequireSuppressHook ? !HookFailed() : true;
}
bool ActionAvailable() {
  if (!CoreReady() || !HookMetaReady()) return false;
  return kRequireSuppressHook ? HookReady() : true;
}

std::string HookError() {
  std::lock_guard<std::mutex> lk(g_hook_mu);
  return g_hook_error;
}

// retryable=true 时只报错不写死失败状态（例如 MH_Initialize 在很早期可能还没就绪），
// 下次点开关会重试；MH_CreateHook/Enable 失败通常不可恢复，写死并置灰。
bool FailHookLocked(const std::string& why, std::string* error, bool retryable = false) {
  g_hook_error = why;
  if (!retryable) g_hook_state.store(-1);
  LogOnce("world.map.hook", "[Kibo] world: 传送抑制 hook 安装失败%s：%s",
          retryable ? "（稍后重试）" : "", why.c_str());
  if (error != nullptr) *error = "传送抑制 hook 安装失败：" + why;
  return false;
}

// 安装 PlayerToOutStuck hook（幂等）。与 battle InstallMultiHook 同款 MH_* 用法。
bool EnsureSuppressHook(std::string* error) {
  if (HookReady()) return true;
  std::lock_guard<std::mutex> lk(g_hook_mu);
  if (HookReady()) return true;
  if (HookFailed()) {
    if (error != nullptr) *error = "传送抑制 hook 之前安装失败：" + g_hook_error;
    return false;
  }
  // 元数据没齐属于「迟到」而不是「失败」：不写死失败状态，下次（菜单刷新/再点开关）
  // 还会重试，等 RVA/API 就绪后自动可用。
  if (!HookMetaReady()) {
    if (error != nullptr) {
      *error = "传送抑制元数据未就绪（PositionManager/PositionController/"
               "MyPlayerPositionComponent/PlayerToOutStuck）";
    }
    return false;
  }
  void* target = kOutStuck.Get();
  void* target_mi =
      target != nullptr ? game::MethodInfoForPointer(target) : nullptr;
  if (target == nullptr || target_mi == nullptr) {
    if (error != nullptr) *error = "PlayerToOutStuck 方法/MethodInfo 未解析到（稍后重试）";
    return false;
  }
  kibo::MH_STATUS st = kibo::MH_Initialize();
  if (st != kibo::MH_OK && st != kibo::MH_ERROR_ALREADY_INITIALIZED) {
    return FailHookLocked(std::string("MH_Initialize: ") + kibo::MH_StatusToString(st), error,
                          /*retryable=*/true);
  }
  void* original = nullptr;
  st = kibo::MH_CreateHook(target, reinterpret_cast<void*>(&OutStuckDetour), &original);
  if (st != kibo::MH_OK || original == nullptr) {
    return FailHookLocked(std::string("MH_CreateHook: ") + kibo::MH_StatusToString(st), error);
  }
  // 先登记 MI 再启用，避免 detour 首个调用读不到期望值。
  g_out_stuck_mi.store(target_mi, std::memory_order_release);
  st = kibo::MH_EnableHook(target);
  if (st != kibo::MH_OK) {
    kibo::MH_RemoveHook(target);
    g_out_stuck_mi.store(nullptr, std::memory_order_release);
    return FailHookLocked(std::string("MH_EnableHook: ") + kibo::MH_StatusToString(st), error);
  }
  g_out_stuck_original = reinterpret_cast<OutStuckFn>(original);
  g_hook_state.store(1);
  game::LogInfo("[Kibo] world: 传送抑制 hook 已就绪 target=%p original=%p", target, original);
  return true;
}

struct State {
  bool enabled = false;
  bool close_after = true;
} g;

bool CoreReady() {
  return kPageShown.Ok() && kGetPage.Ok() && kUiCamera.Ok() && kScreenW.Ok() && kScreenH.Ok() &&
         kScreenToLocal.Ok() && kMousePos.Ok() && kProxy.Ok() && kCurWorld.Ok() &&
         kLocalToWorld.Ok() && CanMakeString() && kPageMapData.Get(nullptr) &&
         kPageRect.Get(nullptr) && kSceneId.Get(nullptr) && kL2W.Get(nullptr);
}

Vec3 MatrixPoint(const Matrix4x4& m, const Vec2& local) {
  return Vec3{m.columns[0] * local.x + m.columns[8] * local.y + m.columns[12],
              m.columns[1] * local.x + m.columns[9] * local.y + m.columns[13],
              m.columns[2] * local.x + m.columns[10] * local.y + m.columns[14]};
}

bool ReadMatrix(void* map_data, Matrix4x4* out) {
  uintptr_t off = 0;
  if (map_data == nullptr || out == nullptr || !kL2W.Get(&off)) return false;
  std::memcpy(out, reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(map_data) + off), sizeof(*out));
  return true;
}

// Android 光标：Input.mousePosition（Unity 屏幕坐标）。越界/为 0 时回退屏幕中心。
Vec2 Cursor(float width, float height) {
  if (void* fn = kMousePos.Get()) {
    const Vec3 p = CallStatic<Vec3>(fn);
    if (Finite(p) && p.x > 0.0f && p.y > 0.0f && p.x < width && p.y < height) {
      return Vec2{p.x, p.y};
    }
  }
  return Vec2{width * 0.5f, height * 0.5f};
}

int CurrentWorld() {
  if (void* proxy_fn = kProxy.Get()) {
    if (void* proxy = CallStatic<void*>(proxy_fn)) {
      if (void* id_fn = kCurWorld.Get()) return Call<int32_t>(id_fn, proxy);
    }
  }
  return 0;
}

// PC MapAction() 按 areaId 查 TDWorldAreaTable.GetData(area).height 作为采样搜索半径。
// 该方法是泛型基类 TDBaseTable<,TDWorldArea,> 的实例方法，il2cpp 只按声明类解析
// （TDWorldAreaTable 本身没有声明 GetData），本 so 拿不到 MethodInfo，故固定用
// PC 自己的兜底值 200 —— 只影响 NavMesh 竖向采样半径，不影响落点有效性判定。
float SearchHeight(void* map_data) {
  (void)map_data;
  return 200.0f;
}

// ---------------------------------------------------------------- 检查抑制
// PC world_map.cpp AcquireChecks/RestoreChecks：记录 component.m_check 原值，
// 关掉 PositionManager 的位置检查，置抑制（hook 吞掉 PlayerToOutStuck），
// 落地/超时/失败时按原值恢复。
struct Checks {
  bool owned = false;
  bool original_check = true;
  void* manager = nullptr;
  void* component = nullptr;
  int world = 0;
};
Checks g_checks;
// 延迟关地图：落地完成后再关（避免与写坐标同帧触发 NavmeshCut 崩溃）
// 落地后延时关闭大地图：落地瞬间游戏在重建导航网格，立刻关页面会崩（tombstone 证实）。
std::atomic<uint64_t> g_close_due_ms{0};
// 防拉回（默认开启）：周期关闭客户端地面自检 CheckPlayerPos(false)
std::atomic<bool> g_anti_pullback{true};
std::atomic<uint64_t> g_anti_next{0};
std::atomic<int> g_anti_logged{0};
// 自动关闭提示弹窗（PageCommonInfoTip / PageCommonTip，默认开启）
std::atomic<bool> g_auto_close_tip{true};
std::atomic<uint64_t> g_tip_next{0};
std::atomic<unsigned> g_tip_closed{0};

bool AcquireChecks(std::string* error) {
  if (g_checks.owned) return true;
  if (!EnsureSuppressHook(error)) return false;
  void* manager_fn = kPositionMgr.Get();
  void* manager = manager_fn != nullptr ? CallStatic<void*>(manager_fn) : nullptr;
  if (manager == nullptr) {
    if (error != nullptr) *error = "位置账本（PositionManager）未就绪";
    return false;
  }
  void* controller = ReadObj(manager, kManagerController);
  if (controller == nullptr) {
    if (error != nullptr) *error = "PositionManager.m_Controller 为空（未进大世界？）";
    return false;
  }
  void* component = Call<void*>(kGetMyPlayer.Get(), controller);
  if (component == nullptr) {
    if (error != nullptr) *error = "PositionController.get_MyPlayer 为空（未进大世界？）";
    return false;
  }
  const bool original = ReadBool(component, kComponentCheckField) != 0;
  g_checks.manager = manager;
  g_checks.component = component;
  g_checks.original_check = original;
  g_checks.world = CurrentWorld();
  g_checks.owned = true;
  // PC 顺序：先关 PositionManager 的位置检查，再置抑制。
  Call<void>(kManagerCheck.Get(), manager, false);
  g_suppress_owner.store(component, std::memory_order_release);
  g_suppress.store(true, std::memory_order_release);
  LogAction("world.map.suppress", "[Kibo] world: 传送抑制开始（m_check=%d world=%d）",
            original ? 1 : 0, g_checks.world);
  return true;
}

void RestoreChecks() {
  const bool was_owned = g_checks.owned;
  // PC 顺序：先解除抑制，再恢复检查（恢复时的校验走原函数）。
  g_suppress.store(false, std::memory_order_release);
  if (was_owned) {
    if (g_checks.component != nullptr && kComponentCheck.Ok()) {
      Call<void>(kComponentCheck.Get(), g_checks.component, g_checks.original_check);
    }
    // PC 只恢复 component 的 m_check；这里额外按同一原值恢复 PositionManager，
    // 因为 PC 的 AcquireChecks 也动过 manager（PC 没保存 manager 原值，用 component
    // 原值等价恢复，见交付说明「风险点」）。
    if (g_checks.manager != nullptr && kManagerCheck.Ok()) {
      Call<void>(kManagerCheck.Get(), g_checks.manager, g_checks.original_check);
    }
    const unsigned hits = g_suppressed_calls.exchange(0);
    LogAction("world.map.suppress", "[Kibo] world: 传送抑制结束（拦截 PlayerToOutStuck %u 次）",
              hits);
  }
  g_suppress_owner.store(nullptr, std::memory_order_release);
  g_checks = Checks{};
}

// PC MapAction 的关地图（第 4 参=忽略动画），best-effort。
void CloseMapPage() {
  if (!kClose.Ok()) return;
  void* name = MakeString("pageBigMap");
  if (name == nullptr) return;
  CallStatic<void>(kClose.Get(), name, static_cast<void*>(nullptr), static_cast<void*>(nullptr),
                   true);
  LogAction("world.map.close", "[Kibo] world: 已请求关闭大地图");
}

// 防拉回：每 200ms 对 PositionManager / MyPlayerPositionComponent 调 CheckPlayerPos(false)，
// 阻止客户端地面自检把玩家拉回（PC 同款做法）。
void AntiPullBackTick(uint64_t now) {
  if (!g_anti_pullback.load(std::memory_order_relaxed)) return;
  if (now < g_anti_next.load(std::memory_order_relaxed)) return;
  g_anti_next.store(now + 200, std::memory_order_relaxed);
  void* manager_fn = kPositionMgr.Get();
  void* manager = manager_fn != nullptr ? CallStatic<void*>(manager_fn) : nullptr;
  if (manager == nullptr) {
    if (g_anti_logged.fetch_add(1) < 1) {
      LogOnce("world.anti.nomgr", "[Kibo] world: 防拉回等待位置账本就绪");
    }
    return;
  }
  Call<void>(kManagerCheck.Get(), manager, false);
  void* controller = ReadObj(manager, kManagerController);
  if (controller != nullptr) {
    void* component = Call<void*>(kGetMyPlayer.Get(), controller);
    if (component != nullptr) Call<void>(kComponentCheck.Get(), component, false);
  }
  if (g_anti_logged.fetch_add(1) < 1) {
    LogAction("world.antiPullBack", "[Kibo] world: 防拉回已生效（周期 CheckPlayerPos(false)）");
  }
}

void OnNetTipClosed(int /*id*/, bool ok, const char* result, void* /*user*/) {
  if (!ok || result == nullptr || result[0] != '1') return;
  const unsigned n = g_tip_closed.fetch_add(1) + 1;
  if (n <= 3 || (n % 20) == 0) {
    LogAction("world.autoCloseTip", "[Kibo] world: 已自动关闭网络提示（pageNetCommonTip，第 %u 次）",
              n);
  }
}

// 自动关闭提示弹窗：每 500ms 看 pageCommonInfoTip / pageCommonTip 是否开着，开着就 OnEsc。
void AutoCloseTipTick(uint64_t now) {
  if (!g_auto_close_tip.load(std::memory_order_relaxed)) return;
  if (now < g_tip_next.load(std::memory_order_relaxed)) return;
  g_tip_next.store(now + 500, std::memory_order_relaxed);
  if (!kGetPage.Ok() || !CanMakeString()) return;
  struct Pair {
    const char* name;
    MethodSlot* esc;
  };
  Pair pairs[2] = {{"pageCommonInfoTip", &kInfoTipEsc}, {"pageCommonTip", &kCommonTipEsc}};
  for (Pair& pr : pairs) {
    void* esc = pr.esc->Get();
    if (esc == nullptr) continue;
    void* name = MakeString(pr.name);
    if (name == nullptr) continue;
    void* page = CallStatic<void*>(kGetPage.Get(), name);
    if (page == nullptr) continue;
    Call<void>(esc, page);
    const unsigned n = g_tip_closed.fetch_add(1) + 1;
    if (n <= 3 || (n % 20) == 0) {
      LogAction("world.autoCloseTip", "[Kibo] world: 已自动关闭提示弹窗（%s，第 %u 次）",
                pr.name, n);
    }
  }
  // 网络提示（pageNetCommonTip）是 Lua 页，交给 Lua 线程关（不能在本 Tick 直接 DoString）。
  if (kibo::lua::Ready()) {
    static const char kChunk[] =
        "local ui=rawget(_G,'L_UI');"
        "if type(ui)=='table' and ui.checkPageOpen and ui:checkPageOpen('pageNetCommonTip') "
        "then pcall(function() ui:close('pageNetCommonTip') end) return '1' end "
        "return '0'";
    kibo::lua::Inject(kChunk, &OnNetTipClosed, nullptr);
  }
}

bool Owns(const char* id) {
  return std::strcmp(id, "world.mapTeleportEnabled") == 0 ||
         std::strcmp(id, "world.mapTeleportClose") == 0 ||
         std::strcmp(id, "world.mapTeleport") == 0 ||
         std::strcmp(id, "world.antiPullBack") == 0 ||
         std::strcmp(id, "world.autoCloseTip") == 0;
}

bool SetValue(const char* id, double value, std::string* error) {
  if (std::strcmp(id, "world.autoCloseTip") == 0) {
    const bool on = value != 0.0;
    g_auto_close_tip.store(on);
    g_tip_next.store(0);
    g_tip_closed.store(0);
    LogAction(id, "[Kibo] world: 自动关闭提示弹窗 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "world.antiPullBack") == 0) {
    const bool on = value != 0.0;
    g_anti_pullback.store(on);
    g_anti_next.store(0);
    g_anti_logged.store(0);
    LogAction(id, "[Kibo] world: 防拉回 %s", on ? "开启" : "关闭");
    return true;
  }
  if (std::strcmp(id, "world.mapTeleportEnabled") == 0) {
    const bool on = value != 0.0;
    if (on) {
      // PC Set(mapTeleportEnabled) -> EnsureHook()：开开关就装抑制 hook。
      if (!HookMetaReady()) {
        if (error != nullptr) {
          *error = "传送抑制元数据未就绪（PositionManager/PositionController/"
                   "MyPlayerPositionComponent/PlayerToOutStuck）";
        }
        return false;
      }
      std::string hook_error;
      if (!EnsureSuppressHook(&hook_error)) {
        if (kRequireSuppressHook) {
          if (error != nullptr) *error = hook_error;
          return false;
        }
        LogOnce("world.map.nohook", "[Kibo] world: 传送抑制不可用（%s），地图传送继续但不抑制回拉",
                hook_error.c_str());
      }
    } else {
      if (GroundTransferPending()) GroundTeleportCancel();
      RestoreChecks();
    }
    g.enabled = on;
    LogAction("world.map.enabled", "[Kibo] world: 地图传送 %s", on ? "启用" : "关闭");
    return true;
  }
  if (std::strcmp(id, "world.mapTeleportClose") == 0) {
    g.close_after = value != 0.0;
    return true;
  }
  if (error != nullptr) *error = "未知地图传送控件";
  return false;
}

const char* Reason(const char* id);  // 前向声明（Action 里解释不可用原因）

bool Action(const char* id, std::string* error) {
  if (std::strcmp(id, "world.mapTeleport") != 0) {
    if (error != nullptr) *error = "未知地图传送动作";
    return false;
  }
  if (!g.enabled) {
    if (error != nullptr) *error = "请先启用『启用地图传送』";
    return false;
  }
  if (!CoreReady()) {
    if (error != nullptr) *error = Reason("world.mapTeleport");
    return false;
  }
  void* name = MakeString("pageBigMap");
  if (name == nullptr) {
    if (error != nullptr) *error = "无法创建地图页名字符串（等 RVA 表补齐 String.CreateStringFromEncoding）";
    return false;
  }
  if (!CallStatic<bool>(kPageShown.Get(), name)) {
    if (error != nullptr) *error = "请先打开大地图";
    return false;
  }
  void* page = CallStatic<void*>(kGetPage.Get(), name);
  if (page == nullptr) {
    if (error != nullptr) *error = "取不到大地图页面实例";
    return false;
  }
  // PC 校验 page 的类必须是 PageBigMap（元数据一致）。
  {
    void* expected = api::Ready() ? api::FindClass("Lens.Gameplay.UI.PageBigMap") : nullptr;
    if (expected != nullptr && *reinterpret_cast<void**>(page) != expected) {
      if (error != nullptr) *error = "地图页面类与元数据不一致";
      return false;
    }
  }
  void* map_data = ReadObj(page, kPageMapData);
  void* rect = ReadObj(page, kPageRect);
  if (map_data == nullptr || rect == nullptr) {
    if (error != nullptr) *error = "大地图页面数据未就绪（等地图加载完）";
    return false;
  }
  const int32_t scene = ReadI32(map_data, kSceneId);
  const int32_t current = CurrentWorld();
  if (scene <= 0 || current <= 0 || scene != current) {
    if (error != nullptr) *error = "地图属于其它世界（场景/当前世界不一致）";
    return false;
  }
  const int width = CallStatic<int32_t>(kScreenW.Get());
  const int height = CallStatic<int32_t>(kScreenH.Get());
  if (width <= 0 || height <= 0) {
    if (error != nullptr) *error = "读不到屏幕尺寸";
    return false;
  }
  const Vec2 cursor = Cursor(static_cast<float>(width), static_cast<float>(height));
  void* camera_fn = kUiCamera.Get();
  void* camera = camera_fn != nullptr ? CallStatic<void*>(camera_fn) : nullptr;
  Vec2 local{};
  if (!CallStatic<bool>(kScreenToLocal.Get(), rect, cursor, camera, &local)) {
    if (error != nullptr) *error = "光标无法投影到地图（页面不在前台？）";
    return false;
  }
  Vec3 destination{};
  bool projected = false;
  if (void* fn = kLocalToWorld.Get()) {
    const Vec3 input{local.x, local.y, 0.0f};
    destination = Call<Vec3>(fn, map_data, input);
    projected = Finite(destination);
  }
  if (!projected) {
    Matrix4x4 matrix{};
    if (!ReadMatrix(map_data, &matrix)) {
      if (error != nullptr) *error = "地图矩阵缺失";
      return false;
    }
    destination = MatrixPoint(matrix, local);
  }
  if (!Finite(destination) || std::fabs(destination.x) > 50000.0f ||
      std::fabs(destination.z) > 50000.0f) {
    if (error != nullptr) *error = "地图坐标无效（光标可能在地图区域外）";
    return false;
  }
  if (GroundTransferPending()) {
    if (error != nullptr) *error = "上一次地图传送还在等待落地";
    return false;
  }
  // PC AcquireChecks：关 PositionManager 检查 + 记录 m_check + 置抑制。
  // 放在 Close 之前：关地图会让游戏做一次位置校验（PlayerToOutStuck），旧版就是在这个
  // 窗口被拉回/崩在 NavmeshCut Burst job，抑制必须先就位。
  if (!AcquireChecks(error)) {
    if (kRequireSuppressHook) return false;
    LogOnce("world.map.nosuppress", "[Kibo] world: 本次传送未启用抑制（%s）",
            error != nullptr ? error->c_str() : "");
    if (error != nullptr) error->clear();
  }
  const float search = SearchHeight(map_data);
  // 不在这一帧直接关地图：关页面与写传送坐标同帧会让游戏的 NavmeshCut job 崩。
  // 改为"落地完成后由 Tick 关闭"，功能效果相同。
  const bool close_after = g.close_after && kEnableMapAutoClose;
  if (close_after) g_close_due_ms.store(NowMs() + 1500, std::memory_order_release);
  Vec3 player{};
  const bool have_player = PlayerPosition(&player, nullptr);
  const float hint = have_player && std::isfinite(player.y) ? player.y : destination.y;
  LOGI("[Kibo] world: 地图传送落点 x=%.2f y=%.2f z=%.2f search=%.1f（关地图=延后到落地后）",
       destination.x, hint, destination.z, search);
  // PC: GroundTeleport(destination.x, position.y, destination.z, has_height=false, search)
  if (!GroundTeleport(destination.x, hint, destination.z, false, search, error)) {
    RestoreChecks();
    return false;
  }
  if (!GroundTransferPending()) RestoreChecks();  // 立即落地：抑制到此结束
  LogAction("world.map.teleport", "[Kibo] world: 地图传送 -> %.1f %.1f %.1f (search=%.1f)",
            destination.x, hint, destination.z, search);
  return true;
}

const char* Reason(const char* id) {
  if (!Owns(id)) return "未知地图传送控件";
  // 传送抑制（PC world_map.cpp Available/Reason 同样把 hook 状态算进可用性）。
  // 关地图开关不依赖 hook（名字齐就能用），其余两个依赖。
  if (std::strcmp(id, "world.mapTeleportClose") != 0) {
    if (!HookMetaReady()) {
      return "传送抑制元数据未就绪（PositionManager/PositionController/"
             "MyPlayerPositionComponent/PlayerToOutStuck）";
    }
    if (kRequireSuppressHook && HookFailed()) {
      static thread_local std::string hook_reason;
      hook_reason = "传送抑制 hook 安装失败：" + HookError();
      return hook_reason.c_str();
    }
    if (kRequireSuppressHook && std::strcmp(id, "world.mapTeleport") == 0 && !HookReady()) {
      return "请先启用『启用地图传送』（会安装传送抑制 hook）";
    }
  }
  if (!game::Ready()) return MissingMethodReason(kPageShown);
  if (!CanMakeString()) return "缺少 System.String.CreateStringFromEncoding / Encoding.get_UTF8";
  if (!kPageShown.Ok()) return MissingMethodReason(kPageShown);
  if (!kGetPage.Ok()) return MissingMethodReason(kGetPage);
  if (!kUiCamera.Ok()) return MissingMethodReason(kUiCamera);
  if (!kScreenW.Ok()) return MissingMethodReason(kScreenW);
  if (!kScreenH.Ok()) return MissingMethodReason(kScreenH);
  if (!kScreenToLocal.Ok()) return MissingMethodReason(kScreenToLocal);
  if (!kMousePos.Ok()) return MissingMethodReason(kMousePos);
  if (!kProxy.Ok()) return MissingMethodReason(kProxy);
  if (!kCurWorld.Ok()) return MissingMethodReason(kCurWorld);
  if (!kLocalToWorld.Ok()) return MissingMethodReason(kLocalToWorld);
  if (!kPageMapData.Get(nullptr)) return MissingFieldReason(kPageMapData);
  if (!kPageRect.Get(nullptr)) return MissingFieldReason(kPageRect);
  if (!kSceneId.Get(nullptr)) return MissingFieldReason(kSceneId);
  if (!kL2W.Get(nullptr)) return MissingFieldReason(kL2W);
  return "";
}

bool SetText(const char* id, const char* text, std::string* error) {
  (void)text;
  if (std::strcmp(id, "world.mapTeleport") == 0) {
    // spec 里这是『触发快捷键』输入框；Android 触屏没有键盘热键，
    // 保留值但不参与触发（菜单可用它显示提示）。
    return true;
  }
  if (error != nullptr) *error = "未知地图传送文本控件";
  return false;
}

void Register() {
  // 抑制 hook 是主依赖（PC world_map.cpp Available 要求 out_stuck hook healthy）。
  RegFeature("world.mapTeleportEnabled", [] { return EnableAvailable(); });
  // 关地图是 best-effort：UIManager.Close 名字缺失时该开关置灰，但传送仍可用。
  RegFeature("world.mapTeleportClose", [] { return CoreReady() && kClose.Ok(); });
  // 动作要求 hook 已装（开关打开时装的）。
  RegFeature("world.mapTeleport", [] { return ActionAvailable(); });
  RegFeature("world.autoCloseTip", [] {
    return kGetPage.Ok() && (kInfoTipEsc.Ok() || kCommonTipEsc.Ok());
  });
  RegFeature("world.antiPullBack", [] {
    return CoreReady() && kPositionMgr.Ok() && kManagerCheck.Ok() && kGetMyPlayer.Ok() &&
           kComponentCheck.Ok();
  });
}

bool Init(std::string* error) {
  if (!CoreReady()) {
    if (error != nullptr) *error = Reason("world.mapTeleport");
    return false;
  }
  return true;
}

void Tick(uint64_t now_ms) {
  AntiPullBackTick(now_ms);
  AutoCloseTipTick(now_ms);
  // 两段式地面传送的每帧推进（PC world_map.cpp Tick 在 map 模块里跑）。
  GroundTeleportTick(now_ms);
  // PC Tick 的收尾：传送结束（落地 / 3.5s 超时 / 切世界被取消）后恢复检查。
  if (g_checks.owned && !GroundTransferPending()) RestoreChecks();
  // 延时关地图：传送结束（落地/超时）后再等 1.5s，避开导航网格重建窗口
  if (!GroundTransferPending()) {
    const uint64_t due = g_close_due_ms.load(std::memory_order_acquire);
    if (due != 0 && NowMs() >= due) {
      g_close_due_ms.store(0, std::memory_order_release);
      CloseMapPage();
    }
  }
}

const Module kModule{Register, Init, Tick, Owns, SetValue, SetText, Action, Reason};

}  // namespace

const Module& MapModule() { return kModule; }

}  // namespace world
}  // namespace kibo
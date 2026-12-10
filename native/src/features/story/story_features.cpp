// 剧情跳过/剧情速度/自动播放/自动选对话/连续跳过/停止/脱困/解锁跳过/跳过动画
//   + 游戏内时间预设（utility.timeMinutes.preset.360/720/1080/0）。
//
// 逐行移植自 PC Kibo src/features/story.cpp（函数级对应见 docs/features/story.md）：
//   Initialize/DiscoverMethods  -> ResolveNames + 各分组就绪判定
//   Context / Refresh           -> BuildContext / Refresh
//   Playing / PlayState / Blocked / Eligible / Cinema / Animation / DesiredSpeed
//   Unlock / ApplySpeed / ForceSkip / NextDialog / Pick / Auto / Bulk / Unstuck / Restore*
//   Set / Action / Tick / Available / Reason
// 时间预设：PC src/menu_draw.inl:676-688 的按钮（写 utility.timeMinutes + utility.lockTime）
//   + src/features/lua_catalog.json utilities.applyEnv 的 time 分支（GameTime 静态方法）。
//
// ================= 与 PC 的差异（交付说明里逐条列出了） =================
// 1. 没有 inline hook：PC 用 4 个 hook（CanSkipStory / PageStory.get_canSkip /
//    OnSkipChanged / GetCurrentStoryPlaySpeed）把判定强制成期望值。ACE 会杀 inline hook
//    （docs/HANDOFF.md「卡住的核心问题 1」），本移植改为"字段覆盖 + 每帧复写"：
//      Unlock()    -> section.isSkip=true / fragment.config_IsCanSkip=true / noSkipDuration=0
//                     / page.m_canSkip=true + SetSkipState(true) + RefreshSkipButtonColor
//      ApplySpeed()-> manager.m_StoredPlaySpeed=desired + section.SetPlaySpeed(desired,true)
//    风险：游戏若在别处缓存了旧值，跳过/加速可能不生效（PC 靠 hook 兜住这种情况）。
// 2. FragmentKind：PC 用 object_get_virtual_method(get_FragmentType)；本 so 没有运行时
//    虚方法表，改为按实例类名判断（dump.cs：BranchFragment / DialogFragment / ShowFragment
//    是 StoryFragment 在本版本的三个具体子类；kVideo/kALevel 没有对应子类）。
// 3. Tutorial()：PC 走 Lua __kibo_story.stepTutorial()；本模块不接 Lua（教学类控件由
//    story.* Lua 模块负责），连续跳过的教学检测恒为 0。
// 4. Root/gchandle 保活：PC 用 il2cpp gchandle 钉住托管对象；本 so 没有 gchandle API，
//    改为保存裸指针 + 使用前用 UnityEngine.Object.op_Implicit 判活（IL2CPP Boehm GC 不移动）。
// 5. 时间预设：PC 按钮只写两个 Lua 控件（utility.timeMinutes / utility.lockTime），真正
//    写游戏时间是 Lua applyEnv 的 1.5s 周期任务。本模块优先把两个值转发给已注册的 Lua
//    控件（与 PC 等价），同时直接调 GameTime.SetVirTimeWithMinute 让效果立即出现；
//    Lua 不可用时退化为一次性拨时间（不写 SetTimeOfDayTickFactor(0)，避免留下无法关闭的
//    时间冻结——utility.lockTime 不归本模块，没有安全的释放入口）。
#include "features/story/story_features.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "features/world/common.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "kibo/game_api.hpp"
#include "kibo/lua.hpp"

namespace kibo {
namespace story {
namespace {

using world::Call;
using world::CallStatic;
using world::FieldSlot;
using world::ListApi;
using world::LogAction;
using world::LogOnce;
using world::MethodSlot;
using world::NowMs;
using world::ReadBool;
using world::ReadF32;
using world::ReadI32;
using world::ReadObj;
using world::RegFeature;

// ================================================================ 名字绑定
// 每条对应 PC story.cpp DiscoverMethods()（299-326 行）的一行 Bind。
// 只声明本移植真的会调用的名字；PC 里仅给 inline hook 用的
// canSkip / pageCanSkip / skipChanged / speed 四个名字不声明（见差异 1）。

// --- StoryManager（Lens.Gameplay.Story.StoryManager）---
const char* const kManagerNames[] = {"Lens.Gameplay.Modules.Azur.AzurWorld::get_StoryMgr", nullptr};
const char* const kPageNames[] = {"Lens.Gameplay.Story.StoryManager::GetPageStory", nullptr};
const char* const kPlayingNames[] = {"Lens.Gameplay.Story.StoryManager::get_IsPlaying", nullptr};
const char* const kStateNames[] = {"Lens.Gameplay.Story.StoryManager::get_CurrentState", nullptr};
const char* const kSkipNames[] = {"Lens.Gameplay.Story.StoryManager::SkipStory", nullptr};
const char* const kCanSkipNames[] = {"Lens.Gameplay.Story.StoryManager::CanSkipStory", nullptr};
const char* const kForceCanSkipNames[] = {
    "Lens.Gameplay.Story.StoryManager::set_IsDebugForceCanSkip", nullptr};
const char* const kStopNames[] = {"Lens.Gameplay.Story.StoryManager::Stop", nullptr};
const char* const kCleanQteNames[] = {"Lens.Gameplay.Story.StoryManager::ForceCleanupQTE", nullptr};
const char* const kIsAutoNames[] = {"Lens.Gameplay.Story.StoryManager::IsAutoPlay", nullptr};
const char* const kManagerAutoNames[] = {"Lens.Gameplay.Story.StoryManager::SetAutoPlay", nullptr};
const char* const kMaskOffNames[] = {"Lens.Gameplay.Story.StoryManager::StoryScreenMaskOff", nullptr};
const char* const kNewMaskOffNames[] = {
    "Lens.Gameplay.Story.StoryManager::StoryScreenNewMaskOff", nullptr};
// --- StoryController ---
const char* const kEndMaskNames[] = {"Lens.Gameplay.Story.StoryController::ForceCloseEndMask", nullptr};
const char* const kDisposeNames[] = {"Lens.Gameplay.Story.StoryController::ForceDispose", nullptr};
const char* const kRealEndNames[] = {"Lens.Gameplay.Story.StoryController::DoStoryRealEnd", nullptr};
// --- StorySection ---
const char* const kSectionSpeedNames[] = {"Lens.Gameplay.Story.StorySection::SetPlaySpeed", nullptr};
const char* const kBlockedNames[] = {
    "Lens.Gameplay.Story.StorySection::get_isBlockAutoNext", nullptr};
// --- Azur.Gameplay.UI.PageStory ---
const char* const kSetSkipNames[] = {"Azur.Gameplay.UI.PageStory::SetSkipState", nullptr};
const char* const kSkipColorNames[] = {
    "Azur.Gameplay.UI.PageStory::RefreshSkipButtonColor", nullptr};
const char* const kCloseSkipNames[] = {
    "Azur.Gameplay.UI.PageStory::CheckAndCloseSkipPage", nullptr};
const char* const kPageAutoNames[] = {"Azur.Gameplay.UI.PageStory::SetAutoPlay", nullptr};
const char* const kCheckAutoNames[] = {"Azur.Gameplay.UI.PageStory::CheckAuto", nullptr};
const char* const kNextDialogNames[] = {"Azur.Gameplay.UI.PageStory::DoPlayNextDialog", nullptr};
const char* const kPauseNames[] = {"Azur.Gameplay.UI.PageStory::SetUIPause", nullptr};
const char* const kBlackOffNames[] = {
    "Azur.Gameplay.UI.PageStory::HideBlackScreenImmediate", nullptr};
const char* const kPageMaskOffNames[] = {"Azur.Gameplay.UI.PageStory::StoryScreenMaskOff", nullptr};
const char* const kPageNewMaskOffNames[] = {
    "Azur.Gameplay.UI.PageStory::StoryScreenNewMaskOff", nullptr};
const char* const kClosePageNames[] = {
    "Azur.Gameplay.UI.PageStory::PlayHideAnimAndClose", nullptr};
// --- PageStoryBranch ---
const char* const kBranchOptsNames[] = {"Azur.Gameplay.UI.PageStoryBranch::get_opt", nullptr};
const char* const kPickNames[] = {"Azur.Gameplay.UI.PageStoryBranch::OnInteractClick", nullptr};
// --- BlackMaskManager ---
const char* const kMaskNames[] = {
    "Lens.Gameplay.UI.BlackMask.BlackMaskManager::get_Instance", nullptr};
const char* const kMaskShowingNames[] = {
    "Lens.Gameplay.UI.BlackMask.BlackMaskManager::get_IsAnyShowing", nullptr};
const char* const kForceMaskCloseNames[] = {
    "Lens.Gameplay.UI.BlackMask.BlackMaskManager::ForceCloseAll", nullptr};
// --- GameFlow / InputManager / UnityEngine ---
const char* const kLoadingNames[] = {"Azur.Gameplay.Flows.GameFlow::get_inLoading", nullptr};
const char* const kClearInputNames[] = {
    "Lens.Framework.Managers.InputManager::ForceCleanForbidInput", nullptr};
const char* const kForceDisableNames[] = {
    "Lens.Framework.Managers.InputManager::SetForceDisable", nullptr};
const char* const kActivateInputNames[] = {
    "Lens.Framework.Managers.InputManager::ActivatePlayerInput", nullptr};
const char* const kTimeScaleNames[] = {"UnityEngine.Time::get_timeScale", nullptr};
const char* const kSetTimeScaleNames[] = {"UnityEngine.Time::set_timeScale", nullptr};
const char* const kUnityAliveNames[] = {"UnityEngine.Object::op_Implicit", nullptr};
// --- 时间（PC lua_catalog utilities.applyEnv 用到的 GameTime 静态方法）---
const char* const kGameTimeFactorGetNames[] = {
    "Lens.Gameplay.Modules.Azur.GameTime::GetTimeOfDayTickFactor", nullptr};
const char* const kGameTimeFactorSetNames[] = {
    "Lens.Gameplay.Modules.Azur.GameTime::SetTimeOfDayTickFactor", nullptr};
const char* const kGameTimeMinuteNames[] = {
    "Lens.Gameplay.Modules.Azur.GameTime::SetVirTimeWithMinute", nullptr};

MethodSlot kManager{kManagerNames, 0};
MethodSlot kPage{kPageNames, 0};
MethodSlot kPlaying{kPlayingNames, 0};
MethodSlot kState{kStateNames, 0};
MethodSlot kSkip{kSkipNames, 0};
MethodSlot kCanSkip{kCanSkipNames, 0};
MethodSlot kForceCanSkip{kForceCanSkipNames, 1};
MethodSlot kStop{kStopNames, 0};
MethodSlot kCleanQte{kCleanQteNames, 0};
MethodSlot kIsAuto{kIsAutoNames, 0};
MethodSlot kManagerAuto{kManagerAutoNames, 1};
MethodSlot kMaskOff{kMaskOffNames, 0};
MethodSlot kNewMaskOff{kNewMaskOffNames, 0};
MethodSlot kEndMask{kEndMaskNames, 0};
MethodSlot kDispose{kDisposeNames, 0};
MethodSlot kRealEnd{kRealEndNames, 0};
MethodSlot kSectionSpeed{kSectionSpeedNames, 2};
MethodSlot kBlocked{kBlockedNames, 0};
MethodSlot kSetSkip{kSetSkipNames, 1};
MethodSlot kSkipColor{kSkipColorNames, 0};
MethodSlot kCloseSkip{kCloseSkipNames, 0};
MethodSlot kPageAuto{kPageAutoNames, 1};
MethodSlot kCheckAuto{kCheckAutoNames, 0};
MethodSlot kNextDialog{kNextDialogNames, 0};
MethodSlot kPause{kPauseNames, 1};
MethodSlot kBlackOff{kBlackOffNames, 0};
MethodSlot kPageMaskOff{kPageMaskOffNames, 0};
MethodSlot kPageNewMaskOff{kPageNewMaskOffNames, 0};
MethodSlot kClosePage{kClosePageNames, 1};
MethodSlot kBranchOpts{kBranchOptsNames, 0};
MethodSlot kPick{kPickNames, 1};
MethodSlot kMask{kMaskNames, 0};
MethodSlot kMaskShowing{kMaskShowingNames, 0};
MethodSlot kForceMaskClose{kForceMaskCloseNames, 1};
MethodSlot kLoading{kLoadingNames, 0};
MethodSlot kClearInput{kClearInputNames, 1};
MethodSlot kForceDisable{kForceDisableNames, 1};
MethodSlot kActivateInput{kActivateInputNames, 0};
MethodSlot kTimeScale{kTimeScaleNames, 0};
MethodSlot kSetTimeScale{kSetTimeScaleNames, 1};
MethodSlot kUnityAlive{kUnityAliveNames, 1};
MethodSlot kGameTimeFactorGet{kGameTimeFactorGetNames, 0};
MethodSlot kGameTimeFactorSet{kGameTimeFactorSetNames, 1};
MethodSlot kGameTimeMinute{kGameTimeMinuteNames, 1};

// ================================================================ 字段绑定
// 对应 PC story.cpp Initialize() 里 manager_fields / controller_fields /
// section_fields / fragment_fields / page_fields 五张表（396-409 行）。
FieldSlot kManagerController{"Lens.Gameplay.Story.StoryManager::<controller>k__BackingField"};
FieldSlot kManagerStoredSpeed{"Lens.Gameplay.Story.StoryManager::m_StoredPlaySpeed"};
FieldSlot kCtrlSection{"Lens.Gameplay.Story.StoryController::m_Section"};
FieldSlot kCtrlSectionPlayTime{
    "Lens.Gameplay.Story.StoryController::<sectionPlayTime>k__BackingField"};
FieldSlot kSectionFragment{"Lens.Gameplay.Story.StorySection::m_CurrentFragment"};
FieldSlot kSectionIsSkip{"Lens.Gameplay.Story.StorySection::isSkip"};
FieldSlot kSectionPlaySpeed{"Lens.Gameplay.Story.StorySection::<playSpeed>k__BackingField"};
FieldSlot kSectionPaused{"Lens.Gameplay.Story.StorySection::m_IsPaused"};
FieldSlot kSectionDestroy{"Lens.Gameplay.Story.StorySection::m_IsDestroy"};
FieldSlot kSectionInitFinished{"Lens.Gameplay.Story.StorySection::m_IsInitFinished"};
FieldSlot kSectionBPlusTimeline{"Lens.Gameplay.Story.StorySection::m_BPlusTimeline"};
FieldSlot kSectionStoryType{"Lens.Gameplay.Story.StorySection::StoryType"};
FieldSlot kFragmentSkipBreak{"Lens.Gameplay.Story.StoryFragment::config_IsSkipBreak"};
FieldSlot kFragmentCanSkip{"Lens.Gameplay.Story.StoryFragment::config_IsCanSkip"};
FieldSlot kFragmentNoSkip{"Lens.Gameplay.Story.StoryFragment::noSkipDuration"};
FieldSlot kFragmentEnding{"Lens.Gameplay.Story.StoryFragment::IsEnding"};
FieldSlot kFragmentInterrupted{"Lens.Gameplay.Story.StoryFragment::m_IsReadyToEndInterrupted"};
FieldSlot kFragmentDestroy{"Lens.Gameplay.Story.StoryFragment::m_IsDestroy"};
FieldSlot kFragmentMovie{"Lens.Gameplay.Story.StoryFragment::movieObj"};
FieldSlot kFragmentState{"Lens.Gameplay.Story.StoryFragment::m_fragmentState"};
FieldSlot kPageBranchOpen{"Azur.Gameplay.UI.PageStory::m_IsBranchOpen"};
FieldSlot kPageBranchVisible{"Azur.Gameplay.UI.PageStory::m_IsBranchVisible"};
FieldSlot kPageUIPause{"Azur.Gameplay.UI.PageStory::m_IsUIPause"};
FieldSlot kPageForbidSkip{"Azur.Gameplay.UI.PageStory::m_ExternalForbidSkip"};
FieldSlot kPageCanSkip{"Azur.Gameplay.UI.PageStory::m_canSkip"};
FieldSlot kPageBranchModule{"Azur.Gameplay.UI.PageStory::m_BranchModule"};
FieldSlot kPageCountdown{"Azur.Gameplay.UI.PageStory::m_isCountdown"};
FieldSlot kPageSkipState{"Azur.Gameplay.UI.PageStory::m_SkipPageState"};
FieldSlot kPageCurrState{"Azur.Gameplay.UI.PageStory::m_currState"};
FieldSlot kPageDialogWriter{"Azur.Gameplay.UI.PageStory::m_DialogWriter"};
FieldSlot kPageBlackWriter{"Azur.Gameplay.UI.PageStory::m_BlackWriter"};
FieldSlot kPageSubtitleWriter{"Azur.Gameplay.UI.PageStory::m_SubtitleWriter"};
FieldSlot kBranchTextList{"Azur.Gameplay.UI.PageStoryBranchParams::textList"};
FieldSlot kOptionGreyed{"Azur.Gameplay.Table.StoryBranchOption::isGreyed"};
FieldSlot kOptionLocked{"Azur.Gameplay.Table.StoryBranchOption::isLocked"};

// List<StoryBranchOption>：本版本 rvdb 里没有这个泛型实例化的 get_Count/get_Item
// （dump.py 查过），PC 用反射取；这里直接走 world::ListApi 的固定布局回退
// （_items @0x10 / _size @0x18 / 元素 @0x20），语义等价。
ListApi kOptionList{{nullptr, 0}, {nullptr, 1}};

// ================================================================ 枚举常量
// Android dump.cs 逐项核对（/storage/emulated/0/蓝原/com.manjuu.promilia/dump.cs，与 PC 同版本
// 枚举数值一致）。PC 用 field_static_get_value 读 literal；本 so 读不到 literal 字段，
// 因此按 dump 常量固化；换版本时用 tools/rvadb/dump.py 复核（见 docs/features/story.md）。
constexpr int32_t kStatePlay = 13;         // EStoryState.PlaySectionStart
constexpr int32_t kStateEndMask = 19;      // EStoryState.StoryEndMask
constexpr int32_t kStateRecover = 20;      // EStoryState.RecoverProcessStart
constexpr int32_t kFragmentIdle = 0;       // FragmentState.kIdle
constexpr int32_t kFragmentDone = 3;       // FragmentState.kDone
constexpr int32_t kKindNone = 0;           // StoryFragmentType.kNone
constexpr int32_t kKindDialog = 1;         // StoryFragmentType.kDialog
constexpr int32_t kKindVideo = 3;          // StoryFragmentType.kVideo
constexpr int32_t kKindBranch = 4;         // StoryFragmentType.kBranch
constexpr int32_t kKindShow = 5;           // StoryFragmentType.kShow
constexpr int32_t kKindALevel = 6;         // StoryFragmentType.kALevel
constexpr int32_t kStoryTypeTimeline = 3;  // StoryType.TimelineStory
constexpr int32_t kDialogReady = 2;        // PageStory.EDialogTextState.WAIT_FOR_CLICK
// InputManager.EForbidInputReason：PC Unstuck 里 recovery_reasons 的 5 个值
// （PlayStory=4 / PlayNoUIStory=5 / LuaPageForbid=7 / PlayTimeline=9 / TaskPlayCamera=13）。
constexpr int32_t kRecoveryReasons[5] = {4, 5, 7, 9, 13};
constexpr uint64_t kAnimationDelayMs = 350;    // PC fragment_since>=350
constexpr uint64_t kPickDelayMs = 350;         // PC branch_since<350
constexpr uint64_t kAutoDialogMs = 1500;       // PC now-dialog_since>=1500
constexpr uint64_t kAutoIntervalMs = 350;      // PC next_auto=now+350
constexpr uint64_t kBulkIntervalMs = 110;      // PC bulk_next=now+110
constexpr uint64_t kBulkRetryMs = 2400;        // PC now-animation_attempt>=2400
constexpr uint64_t kBulkWaitDialogMs = 450;    // PC bulk_next=now+450
constexpr uint64_t kBulkTimeoutMs = 90000;     // PC 90s
constexpr uint64_t kBulkIdleMs = 2200;         // PC 2200
constexpr uint64_t kBulkStallMs = 10000;       // PC 10000
constexpr unsigned kBulkMaxCount = 100;        // PC bulk_count>=100
constexpr uint64_t kUnstuckRepeatMs = 6000;    // PC now-last_unstuck<=6000
constexpr uint64_t kTimeReapplyMs = 1500;      // PC applyEnv 1.5s 周期

// ================================================================ 内部状态
// PC story.cpp 37-38 / 100-109 行的同名变量。
struct Context {
  void* manager = nullptr;
  void* controller = nullptr;
  void* section = nullptr;
  void* fragment = nullptr;
  void* page = nullptr;
};

// PC 的 Saved/Root 用 gchandle 保活；这里只存裸指针，使用前判活（见差异 4）。
struct SavedField {
  void* owner = nullptr;
  uintptr_t off = 0;
  uint8_t size = 0;
  uint8_t bytes[4] = {0, 0, 0, 0};
};

struct State {
  // 开关（story_catalog.json 的 desired 值）
  bool unlock = false;
  bool skip_animation = false;
  bool speed_on = false;
  bool auto_play = false;
  bool auto_pick = false;
  bool focus = false;  // app.storyFocus
  float speed = 1.0f;  // PC float speed{1}
  // 自动跳过剧情（对齐 jshook_ly_v10：IsPlaying -> IsDebugForceCanSkip -> CanSkipStory -> SkipStory）
  bool auto_skip = false;
  unsigned auto_skip_count = 0;
  uint64_t auto_skip_next = 0;
  bool auto_skip_wait_logged = false;
  // 连续跳过（PC bulk / bulk_*）
  bool bulk = false;
  unsigned bulk_count = 0;
  uint64_t bulk_started = 0;
  uint64_t bulk_next = 0;
  uint64_t bulk_idle = 0;
  uint64_t bulk_stall = 0;
  void* bulk_controller = nullptr;
  void* bulk_fragment = nullptr;
  // 计时（PC fragment_since / animation_attempt / branch_since / next_auto / dialog_since）
  uint64_t fragment_since = 0;
  uint64_t animation_attempt = 0;
  uint64_t branch_since = 0;
  uint64_t next_auto = 0;
  uint64_t dialog_since = 0;
  uint64_t last_unstuck = 0;
  void* last_branch = nullptr;
  void* last_dialog = nullptr;
  // 速度原值（PC speed_saved / old_*_speed）
  bool speed_saved = false;
  void* speed_manager = nullptr;
  void* speed_section = nullptr;
  float old_manager_speed = 0.0f;
  float old_section_speed = 0.0f;
  // 自动播放原值（PC play_saved / play_manager / play_page / old_auto_play）
  bool play_saved = false;
  void* play_manager = nullptr;
  void* play_page = nullptr;
  bool old_auto_play = false;
  // 上下文（PC current，unique_ptr<Context>）
  bool have_current = false;
  Context current;
  // 时间锁（Hold/Release 用；预设按钮本身不启用）
  bool time_hold = false;
  int time_minutes = -1;
  float time_backup = 0.0f;
  uint64_t time_next = 0;
};

State g;
std::vector<SavedField> g_saved;  // PC skip_fields

// 命令队列（菜单线程 -> 游戏线程）
std::mutex g_mu;
struct Command {
  int kind = 0;  // 0=set num, 1=set text, 2=action
  std::string id;
  double value = 0.0;
  std::string text;
};
std::deque<Command> g_queue;

// ================================================================ 基础 helper
bool SlotReady(const MethodSlot& slot) { return slot.fn != nullptr; }
bool FieldReady(const FieldSlot& slot) { return slot.found; }

// PC Alive()：UnityEngine.Object.op_Implicit(Object) -> bool。
// 名字没就绪时按"活着"处理（宁可写一次，也不要因为判活能力缺失而不生效）。
bool Alive(void* obj) {
  if (obj == nullptr) return false;
  void* fn = kUnityAlive.Get();
  if (fn == nullptr) return true;
  return CallStatic<bool>(fn, obj);
}

bool Flag(void* obj, FieldSlot& field) { return ReadBool(obj, field) != 0; }
int32_t EnumField(void* obj, FieldSlot& field) { return ReadI32(obj, field); }
float FloatField(void* obj, FieldSlot& field) { return ReadF32(obj, field); }

void WriteRaw(void* obj, uintptr_t off, const void* bytes, size_t size) {
  if (obj == nullptr) return;
  std::memcpy(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(obj) + off), bytes, size);
}
void WriteFlag(void* obj, FieldSlot& field, bool value) {
  uintptr_t off = 0;
  if (obj == nullptr || !field.Get(&off)) return;
  const uint8_t raw = value ? 1 : 0;
  WriteRaw(obj, off, &raw, 1);
}
void WriteFloat(void* obj, FieldSlot& field, float value) {
  uintptr_t off = 0;
  if (obj == nullptr || !field.Get(&off)) return;
  WriteRaw(obj, off, &value, 4);
}

// PC SaveWrite<T>（142-146 行）：第一次写前保存原值，RestoreSkip 统一还原。
bool SaveWrite(void* obj, FieldSlot& field, const void* value, uint8_t size) {
  uintptr_t off = 0;
  if (obj == nullptr || !field.Get(&off)) return false;
  for (auto& saved : g_saved) {
    if (saved.owner == obj && saved.off == off) {
      WriteRaw(obj, off, value, size);
      return true;
    }
  }
  SavedField saved;
  saved.owner = obj;
  saved.off = off;
  saved.size = size;
  std::memcpy(saved.bytes, reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(obj) + off), size);
  g_saved.push_back(saved);
  WriteRaw(obj, off, value, size);
  return true;
}
bool SaveWriteFlag(void* obj, FieldSlot& field, bool value) {
  const uint8_t raw = value ? 1 : 0;
  return SaveWrite(obj, field, &raw, 1);
}
bool SaveWriteFloat(void* obj, FieldSlot& field, float value) {
  return SaveWrite(obj, field, &value, 4);
}

// PC SetSectionSpeed（147 行）：StorySection.SetPlaySpeed(float, bool updateAudio)
void SetSectionSpeed(void* section, float value) {
  if (section == nullptr) return;
  Call<void>(kSectionSpeed.Get(), section, value, true);
}

// ================================================================ 就绪判定
// 名字/字段缺失原因（不触发解析：只看已登记结果，任意线程可调用）。
const char* WhyMissing(std::initializer_list<MethodSlot*> slots,
                       std::initializer_list<FieldSlot*> fields) {
  if (!kibo::game::Ready()) return "RVA 名字表未就绪（等 native/src/names）";
  for (MethodSlot* slot : slots) {
    if (!SlotReady(*slot)) return world::MissingMethodReason(*slot);
  }
  for (FieldSlot* field : fields) {
    if (!FieldReady(*field)) return world::MissingFieldReason(*field);
  }
  return nullptr;
}

// PC Initialize()（383-418 行）的必需名字/字段集（fragmentType 虚方法由差异 2 取代）。
const char* MetaWhy() {
  return WhyMissing({&kManager, &kPage, &kPlaying, &kState, &kBlocked, &kUnityAlive},
                    {&kManagerController, &kManagerStoredSpeed, &kCtrlSection,
                     &kCtrlSectionPlayTime, &kSectionFragment, &kSectionIsSkip,
                     &kSectionPlaySpeed, &kSectionPaused, &kSectionDestroy,
                     &kSectionInitFinished, &kSectionBPlusTimeline, &kSectionStoryType,
                     &kFragmentSkipBreak, &kFragmentCanSkip, &kFragmentNoSkip,
                     &kFragmentEnding, &kFragmentInterrupted, &kFragmentDestroy,
                     &kFragmentMovie, &kFragmentState, &kPageBranchOpen,
                     &kPageBranchVisible, &kPageUIPause, &kPageForbidSkip, &kPageCanSkip,
                     &kPageBranchModule, &kPageCountdown, &kPageSkipState, &kPageCurrState});
}
bool MetaReady() { return MetaWhy() == nullptr; }

// PC RefreshOptionalCapabilities 的 5 个分组（0=跳过 1=速度 2=自动 3=选项 4=脱困），
// 但把"hook 能不能装"换成"名字/字段在不在"。
const char* SkipWhy() {
  if (const char* why = MetaWhy()) return why;
  return WhyMissing({&kSkip, &kCloseSkip, &kSetSkip, &kSkipColor, &kNextDialog}, {});
}
bool SkipReady() { return SkipWhy() == nullptr; }
// 可用性只看剧情元数据（与其它剧情控件一致）；具体方法在 Tick 里懒解析并打日志。
bool AutoSkipReady() { return MetaWhy() == nullptr; }

// 常驻自动跳过：每 120ms 检查一次，跨任务/跨剧情有效。
void AutoSkipTick(uint64_t now) {
  if (MetaWhy() != nullptr) {
    LogOnce("story.autoskip.meta", "[Kibo] story: 自动跳过等待剧情元数据（%s）", MetaWhy());
    return;
  }
  if (now < g.auto_skip_next) return;
  g.auto_skip_next = now + 120;
  void* mgr = CallStatic<void*>(kManager.Get());
  if (mgr == nullptr) {
    LogOnce("story.autoskip.mgr", "[Kibo] story: 自动跳过拿不到 StoryMgr");
    return;
  }
  void* fn_force = kForceCanSkip.Get();
  void* fn_playing = kPlaying.Get();
  void* fn_can = kCanSkip.Get();
  void* fn_skip = kSkip.Get();
  if (!Call<bool>(fn_playing, mgr)) {
    g.auto_skip_wait_logged = false;
    return;
  }
  if (fn_force == nullptr || fn_playing == nullptr || fn_can == nullptr || fn_skip == nullptr) {
    LogOnce("story.autoskip.bind", "[Kibo] story: 自动跳过方法缺失 force=%p playing=%p can=%p skip=%p",
            fn_force, fn_playing, fn_can, fn_skip);
    return;
  }
  CallStatic<void>(fn_force, true);
  if (Call<bool>(fn_can, mgr)) {
    const bool ok = Call<bool>(fn_skip, mgr);
    ++g.auto_skip_count;
    g.auto_skip_wait_logged = false;
    if (g.auto_skip_count <= 5 || (g.auto_skip_count % 20) == 0) {
      LogAction("story.autoSkipStory", "[Kibo] story: 自动跳过剧情 第 %u 次（ok=%d）",
                g.auto_skip_count, (int)ok);
    }
  } else if (!g.auto_skip_wait_logged) {
    g.auto_skip_wait_logged = true;
    LogAction("story.autoSkipStory", "[Kibo] story: 剧情中但当前不可跳（等待可跳状态）");
  }
}
const char* SpeedWhy() {
  if (const char* why = MetaWhy()) return why;
  return WhyMissing({&kSectionSpeed}, {});
}
bool SpeedReady() { return SpeedWhy() == nullptr; }
const char* AutoWhy() {
  if (const char* why = MetaWhy()) return why;
  return WhyMissing({&kIsAuto, &kManagerAuto, &kPageAuto, &kCheckAuto, &kNextDialog}, {});
}
bool AutoReady() { return AutoWhy() == nullptr; }
const char* PickWhy() {
  if (const char* why = MetaWhy()) return why;
  return WhyMissing({&kBranchOpts, &kPick}, {&kBranchTextList, &kOptionGreyed, &kOptionLocked});
}
bool PickReady() { return PickWhy() == nullptr; }
const char* UnstuckWhy() {
  if (const char* why = MetaWhy()) return why;
  return WhyMissing({&kSectionSpeed, &kStop, &kCleanQte, &kEndMask, &kDispose, &kRealEnd,
                     &kPause, &kBlackOff, &kMaskOff, &kNewMaskOff, &kPageMaskOff,
                     &kPageNewMaskOff, &kClosePage, &kMask, &kMaskShowing, &kForceMaskClose,
                     &kClearInput, &kForceDisable, &kActivateInput, &kTimeScale,
                     &kSetTimeScale},
                    {&kPageDialogWriter, &kPageBlackWriter, &kPageSubtitleWriter});
}
bool UnstuckReady() { return UnstuckWhy() == nullptr; }
const char* TimeWhy() { return WhyMissing({&kGameTimeMinute}, {}); }
bool TimeReady() { return TimeWhy() == nullptr; }

// 一次性把全部名字/字段解析出来。只能在 Unity 游戏线程调用：
// game::Method/MethodInfo 走 il2cpp API（FindMethod/FindField），非线程安全。
void ResolveNames() {
  if (!kibo::game::Ready()) return;
  MethodSlot* const slots[] = {
      &kManager,        &kPage,          &kPlaying,       &kState,         &kSkip,
      &kStop,           &kCleanQte,      &kIsAuto,        &kManagerAuto,   &kMaskOff,
      &kNewMaskOff,     &kEndMask,       &kDispose,       &kRealEnd,       &kSectionSpeed,
      &kBlocked,        &kSetSkip,       &kSkipColor,     &kCloseSkip,     &kPageAuto,
      &kCheckAuto,      &kNextDialog,    &kPause,         &kBlackOff,      &kPageMaskOff,
      &kPageNewMaskOff, &kClosePage,     &kBranchOpts,    &kPick,          &kMask,
      &kMaskShowing,    &kForceMaskClose, &kLoading,      &kClearInput,    &kForceDisable,
      &kActivateInput,  &kTimeScale,     &kSetTimeScale,  &kUnityAlive,    &kGameTimeFactorGet,
      &kGameTimeFactorSet, &kGameTimeMinute};
  for (MethodSlot* slot : slots) slot->Get();
  FieldSlot* const fields[] = {
      &kManagerController, &kManagerStoredSpeed, &kCtrlSection,        &kCtrlSectionPlayTime,
      &kSectionFragment,   &kSectionIsSkip,      &kSectionPlaySpeed,   &kSectionPaused,
      &kSectionDestroy,    &kSectionInitFinished, &kSectionBPlusTimeline, &kSectionStoryType,
      &kFragmentSkipBreak, &kFragmentCanSkip,    &kFragmentNoSkip,     &kFragmentEnding,
      &kFragmentInterrupted, &kFragmentDestroy,  &kFragmentMovie,      &kFragmentState,
      &kPageBranchOpen,    &kPageBranchVisible,  &kPageUIPause,        &kPageForbidSkip,
      &kPageCanSkip,       &kPageBranchModule,   &kPageCountdown,      &kPageSkipState,
      &kPageCurrState,     &kPageDialogWriter,   &kPageBlackWriter,    &kPageSubtitleWriter,
      &kBranchTextList,    &kOptionGreyed,       &kOptionLocked};
  for (FieldSlot* field : fields) field->Get(nullptr);
}

// ================================================================ 上下文 / 判定
// PC Context::Context()（88-98 行）
void BuildContext(Context* c) {
  c->manager = CallStatic<void*>(kManager.Get());
  if (c->manager != nullptr) c->controller = ReadObj(c->manager, kManagerController);
  if (c->controller != nullptr) c->section = ReadObj(c->controller, kCtrlSection);
  if (c->section != nullptr && !Alive(c->section)) c->section = nullptr;
  if (c->section != nullptr) c->fragment = ReadObj(c->section, kSectionFragment);
  if (c->fragment != nullptr && !Alive(c->fragment)) c->fragment = nullptr;
  c->page = CallStatic<void*>(kPage.Get());
}

// PC FragmentKind()（122 行）：object_get_virtual_method 不可用，改按实例类名（差异 2）。
int32_t FragmentKind(void* fragment) {
  if (fragment == nullptr) return kKindNone;
  if (world::IsClassNamed(fragment, "Lens.Gameplay.Story.BranchFragment")) return kKindBranch;
  if (world::IsClassNamed(fragment, "Lens.Gameplay.Story.DialogFragment")) return kKindDialog;
  if (world::IsClassNamed(fragment, "Lens.Gameplay.Story.ShowFragment")) return kKindShow;
  return kKindNone;
}

// PC Playing()（123 行）
bool Playing(const Context& c) {
  return c.manager != nullptr && Call<bool>(kPlaying.Get(), c.manager);
}
// PC PlayState()（124 行）
bool PlayState(const Context& c) {
  return Playing(c) && Call<int32_t>(kState.Get(), c.manager) == kStatePlay;
}
// PC Blocked()（125 行）
bool Blocked(void* section) {
  if (section == nullptr) return true;
  if (Flag(section, kSectionDestroy)) return true;
  if (Flag(section, kSectionPaused)) return true;
  return Call<bool>(kBlocked.Get(), section);
}
// PC Eligible()（126-132 行）
bool Eligible(const Context& c) {
  void* s = c.section;
  void* f = c.fragment;
  void* p = c.page;
  if (!PlayState(c) || c.controller == nullptr || s == nullptr || f == nullptr) return false;
  if (FloatField(c.controller, kCtrlSectionPlayTime) < 0.35f) return false;
  if (!Flag(s, kSectionInitFinished) || Blocked(s)) return false;
  if (p != nullptr &&
      (Flag(p, kPageBranchOpen) || Flag(p, kPageUIPause) || Flag(p, kPageForbidSkip))) {
    return false;
  }
  if (Flag(f, kFragmentDestroy) || Flag(f, kFragmentSkipBreak) || Flag(f, kFragmentEnding) ||
      Flag(f, kFragmentInterrupted)) {
    return false;
  }
  const int32_t state = EnumField(f, kFragmentState);
  return state != kFragmentIdle && state != kFragmentDone && FragmentKind(f) != kKindBranch;
}
// PC Cinema()（133 行）
bool Cinema(const Context& c) {
  if (c.section == nullptr) return false;
  if (ReadObj(c.section, kSectionBPlusTimeline) != nullptr) return true;
  return EnumField(c.section, kSectionStoryType) == kStoryTypeTimeline;
}
// PC Animation()（134-137 行）
bool Animation(const Context& c) {
  if (c.fragment == nullptr) return false;
  const int32_t kind = FragmentKind(c.fragment);
  if (Cinema(c)) return true;
  if (kind == kKindVideo || kind == kKindShow || kind == kKindALevel) return true;
  return ReadObj(c.fragment, kFragmentMovie) != nullptr && kind != kKindDialog &&
         kind != kKindBranch;
}
// PC DesiredSpeed()（138-141 行）
float DesiredSpeed(const Context& c) {
  if (!Eligible(c)) return 1.0f;
  float result =
      (g.skip_animation && !g.bulk && Animation(c)) ? 4.0f : (g.speed_on ? g.speed : 1.0f);
  const int32_t kind = c.fragment != nullptr ? FragmentKind(c.fragment) : kKindBranch;
  if (Cinema(c) || kind == kKindShow || kind == kKindALevel) result = std::min(result, 4.0f);
  return result;
}

// ================================================================ 还原
// PC RestoreSkip()（148-154 行）
void RestoreSkip() {
  for (auto& saved : g_saved) {
    if (saved.owner == nullptr) continue;
    // PC 用 gchandle 保活；这里对象若已销毁就跳过（避免写已析构对象）。
    if (!Alive(saved.owner)) continue;
    WriteRaw(saved.owner, saved.off, saved.bytes, saved.size);
  }
  if (g.have_current && g.current.page != nullptr && !g_saved.empty()) {
    void* active = CallStatic<void*>(kPage.Get());
    if (active != nullptr && active == g.current.page) {
      const bool can_skip = Flag(g.current.page, kPageCanSkip);
      Call<void>(kSetSkip.Get(), g.current.page, can_skip);
      Call<void>(kSkipColor.Get(), g.current.page);
    }
  }
  g_saved.clear();
}

// PC RestoreSpeed()（155-160 行）
void RestoreSpeed() {
  if (!g.speed_saved) return;
  if (g.speed_manager != nullptr) {
    WriteFloat(g.speed_manager, kManagerStoredSpeed, g.old_manager_speed);
  }
  if (g.speed_section != nullptr && Alive(g.speed_section) &&
      !Flag(g.speed_section, kSectionDestroy)) {
    SetSectionSpeed(g.speed_section, g.old_section_speed);
  }
  g.speed_saved = false;
  g.speed_manager = nullptr;
  g.speed_section = nullptr;
}

// PC RestoreAuto()（161-167 行）
void RestoreAuto() {
  if (!g.play_saved) return;
  void* manager = CallStatic<void*>(kManager.Get());
  void* page = CallStatic<void*>(kPage.Get());
  if (manager != nullptr && manager == g.play_manager) {
    if (page != nullptr && page == g.play_page) {
      Call<void>(kPageAuto.Get(), page, g.old_auto_play);
    } else {
      Call<void>(kManagerAuto.Get(), manager, g.old_auto_play);
    }
  }
  g.play_saved = false;
  g.play_manager = nullptr;
  g.play_page = nullptr;
}

// PC RestoreAll()（168 行）
void RestoreAll() {
  RestoreSkip();
  RestoreSpeed();
  RestoreAuto();
}

// PC Refresh()（169-174 行）
void RefreshContext() {
  Context next;
  BuildContext(&next);
  if (!g.have_current || g.current.manager != next.manager || g.current.section != next.section ||
      g.current.fragment != next.fragment || g.current.page != next.page) {
    RestoreAll();
    g.current = next;
    g.have_current = true;
    g.fragment_since = NowMs();
    g.animation_attempt = 0;
    g.last_branch = nullptr;
    g.branch_since = 0;
    g.last_dialog = nullptr;
    g.dialog_since = 0;
  }
}

// ================================================================ 剧情动作
// PC Unlock()（175-178 行）
void Unlock(const Context& c) {
  if (!Eligible(c)) return;
  SaveWriteFlag(c.section, kSectionIsSkip, true);
  SaveWriteFlag(c.fragment, kFragmentCanSkip, true);
  SaveWriteFloat(c.fragment, kFragmentNoSkip, 0.0f);
  if (c.page != nullptr) {
    SaveWriteFlag(c.page, kPageCanSkip, true);
    Call<void>(kSetSkip.Get(), c.page, true);
    Call<void>(kSkipColor.Get(), c.page);
  }
}

// PC ApplySpeed()（179-184 行）
void ApplySpeed(const Context& c) {
  const float desired = DesiredSpeed(c);
  if (desired <= 1.01f) {
    RestoreSpeed();
    return;
  }
  if (!g.speed_saved) {
    g.speed_manager = c.manager;
    g.speed_section = c.section;
    g.old_manager_speed = FloatField(c.manager, kManagerStoredSpeed);
    g.old_section_speed = FloatField(c.section, kSectionPlaySpeed);
    g.speed_saved = true;
  }
  WriteFloat(c.manager, kManagerStoredSpeed, desired);
  if (std::fabs(FloatField(c.section, kSectionPlaySpeed) - desired) > 0.05f) {
    SetSectionSpeed(c.section, desired);
  }
}

// PC ForceSkip()（185-189 行）
// PC 里 transient_skip 只为 3 个 skip hook 生效；本移植没有 hook，Unlock() 的字段写入
// 就是等价手段，因此不再需要 transient_skip。
bool ForceSkip(const Context& c) {
  if (!Eligible(c)) return false;
  if (c.page != nullptr) Call<void>(kCloseSkip.Get(), c.page);
  Unlock(c);
  return Call<bool>(kSkip.Get(), c.manager);
}

// PC NextDialog()（190-193 行）
bool NextDialog(const Context& c) {
  void* p = c.page;
  if (!PlayState(c) || p == nullptr) return false;
  if (Flag(p, kPageBranchOpen) || Flag(p, kPageUIPause) || Flag(p, kPageForbidSkip)) return false;
  if (EnumField(p, kPageCurrState) != kDialogReady) return false;
  Call<void>(kNextDialog.Get(), p);
  return true;
}

// PC Pick()（194-203 行）
bool Pick(const Context& c, uint64_t now) {
  void* s = c.section;
  void* p = c.page;
  if (!PlayState(c) || s == nullptr || p == nullptr || !Flag(s, kSectionInitFinished) ||
      Blocked(s) || Flag(p, kPageForbidSkip) || !Flag(p, kPageBranchOpen) ||
      !Flag(p, kPageBranchVisible) || Flag(p, kPageUIPause)) {
    g.last_branch = nullptr;
    g.branch_since = 0;
    return false;
  }
  void* branch = ReadObj(p, kPageBranchModule);
  if (branch == nullptr) return false;
  void* opts = Call<void*>(kBranchOpts.Get(), branch);
  if (opts == nullptr || opts == g.last_branch) return false;
  if (g.branch_since == 0) {
    g.branch_since = now;
    return false;
  }
  if (now - g.branch_since < kPickDelayMs) return false;
  void* list = ReadObj(opts, kBranchTextList);
  if (list == nullptr) return false;
  const int count = kOptionList.Size(list);
  int selected = -1;
  const int limit = std::min(count, 16);
  for (int index = 0; index < limit; ++index) {
    void* option = kOptionList.At(list, index);
    if (option == nullptr || Flag(option, kOptionLocked)) continue;
    if (selected < 0) selected = index;
    if (!Flag(option, kOptionGreyed)) {
      selected = index;
      break;
    }
  }
  if (selected < 0) return false;
  Call<void>(kPick.Get(), branch, selected);
  g.last_branch = opts;
  g.branch_since = 0;
  LogAction("story.storyAutoPick", "[Kibo] story: 自动选择剧情分支 %d", selected);
  return true;
}

// PC Auto()（204-212 行）
void Auto(const Context& c, uint64_t now) {
  if (c.manager == nullptr || !Playing(c)) return;
  if (!g.play_saved) {
    g.old_auto_play = Call<bool>(kIsAuto.Get(), c.manager);
    g.play_manager = c.manager;
    g.play_page = c.page;
    g.play_saved = true;
  }
  if (!Call<bool>(kIsAuto.Get(), c.manager)) {
    if (c.page != nullptr) {
      Call<void>(kPageAuto.Get(), c.page, true);
    } else {
      Call<void>(kManagerAuto.Get(), c.manager, true);
    }
  }
  void* p = c.page;
  void* s = c.section;
  if (now < g.next_auto || !PlayState(c) || p == nullptr || s == nullptr ||
      !Flag(s, kSectionInitFinished) || Blocked(s)) {
    return;
  }
  g.next_auto = now + kAutoIntervalMs;
  if (Flag(p, kPageBranchOpen) || Flag(p, kPageUIPause) || Flag(p, kPageCountdown) ||
      Flag(p, kPageForbidSkip) || ReadI32(p, kPageSkipState) != 0 ||
      EnumField(p, kPageCurrState) != kDialogReady) {
    g.last_dialog = nullptr;
    g.dialog_since = 0;
    return;
  }
  if (g.last_dialog != c.fragment || g.dialog_since == 0) {
    g.last_dialog = c.fragment;
    g.dialog_since = now;
  }
  if (now - g.dialog_since >= kAutoDialogMs) {
    Call<void>(kNextDialog.Get(), p);
    g.dialog_since = now;
  } else {
    Call<void>(kCheckAuto.Get(), p);
  }
}

// PC Bulk()（218-226 行）；Tutorial() 恒 0（差异 3）。
void Bulk(const Context& c, uint64_t now) {
  if (!g.bulk) return;
  if (now - g.bulk_started >= kBulkTimeoutMs || g.bulk_count >= kBulkMaxCount) {
    g.bulk = false;
    LogAction("story.storySkipAll", "[Kibo] story: 连续跳过结束（%u 段）", g.bulk_count);
    return;
  }
  if (now < g.bulk_next) return;
  g.bulk_next = now + kBulkIntervalMs;
  if (!Playing(c)) {
    if (g.bulk_controller != nullptr) {
      ++g.bulk_count;
      g.bulk_controller = nullptr;
      g.bulk_fragment = nullptr;
    }
    if (g.bulk_idle == 0) g.bulk_idle = now;
    if (now - g.bulk_idle >= kBulkIdleMs) g.bulk = false;
    return;
  }
  g.bulk_idle = 0;
  if (g.bulk_controller != nullptr && g.bulk_controller != c.controller) {
    ++g.bulk_count;
    g.bulk_controller = nullptr;
    g.bulk_fragment = nullptr;
  }
  if (c.page != nullptr && Flag(c.page, kPageBranchOpen)) {
    Pick(c, now);
    g.bulk_stall = 0;
    return;
  }
  if (Eligible(c)) {
    g.bulk_stall = 0;
    if (g.bulk_controller != c.controller || g.bulk_fragment != c.fragment ||
        now - g.animation_attempt >= kBulkRetryMs) {
      const bool skipped = ForceSkip(c);
      g.bulk_controller = c.controller;
      g.bulk_fragment = c.fragment;
      g.animation_attempt = now;
      if (!skipped) NextDialog(c);
    }
  } else if (NextDialog(c)) {
    g.bulk_stall = 0;
    g.bulk_next = now + kBulkWaitDialogMs;
  } else {
    if (g.bulk_stall == 0) g.bulk_stall = now;
    if (now - g.bulk_stall >= kBulkStallMs) {
      g.bulk = false;
      LogAction("story.storySkipAll", "[Kibo] story: 连续跳过卡住 10s，已自动停止");
    }
  }
}

// PC Unstuck()（273-298 行）
void Unstuck() {
  g.bulk = false;
  RestoreAll();
  Context c;
  BuildContext(&c);
  const uint64_t now = NowMs();
  const bool repeat = g.last_unstuck != 0 && now - g.last_unstuck <= kUnstuckRepeatMs;
  g.last_unstuck = now;
  const bool playing_before = Playing(c);
  const int32_t state = c.manager != nullptr ? Call<int32_t>(kState.Get(), c.manager) : 0;
  if (c.section != nullptr) {
    SetSectionSpeed(c.section, 1.0f);
    WriteFlag(c.section, kSectionPaused, false);
  }
  if (c.page != nullptr) {
    if (ReadObj(c.page, kPageDialogWriter) != nullptr &&
        ReadObj(c.page, kPageBlackWriter) != nullptr &&
        ReadObj(c.page, kPageSubtitleWriter) != nullptr) {
      Call<void>(kPause.Get(), c.page, false);
    } else {
      WriteFlag(c.page, kPageUIPause, false);
    }
    Call<void>(kCloseSkip.Get(), c.page);
    Call<void>(kPageMaskOff.Get(), c.page);
    Call<void>(kPageNewMaskOff.Get(), c.page);
    Call<void>(kBlackOff.Get(), c.page);
  }
  CallStatic<void>(kMaskOff.Get());
  CallStatic<void>(kNewMaskOff.Get());
  if (playing_before) {
    if ((state == kStateEndMask || state == kStateRecover) && c.controller != nullptr) {
      Call<void>(kEndMask.Get(), c.controller);
      if (repeat && Playing(c)) Call<void>(kRealEnd.Get(), c.controller);
    } else {
      const bool stopped = !repeat && c.section != nullptr && Call<bool>(kStop.Get(), c.manager);
      if (!stopped) {
        Call<void>(kCleanQte.Get(), c.manager);
        if (c.controller != nullptr) {
          Call<void>(kEndMask.Get(), c.controller);
          Call<void>(kDispose.Get(), c.controller);
          if (Playing(c)) Call<void>(kRealEnd.Get(), c.controller);
        }
      }
    }
  }
  void* mask = CallStatic<void*>(kMask.Get());
  if (mask != nullptr && Call<bool>(kMaskShowing.Get(), mask)) {
    void* reason = world::MakeString("KiboUnstuck");
    if (reason != nullptr) Call<void>(kForceMaskClose.Get(), mask, reason);
  }
  if (!Playing(c)) {
    void* page = CallStatic<void*>(kPage.Get());
    if (page != nullptr) Call<void>(kClosePage.Get(), page, static_cast<void*>(nullptr));
  }
  for (int32_t reason : kRecoveryReasons) CallStatic<void>(kClearInput.Get(), reason);
  CallStatic<void>(kForceDisable.Get(), false);
  CallStatic<void>(kActivateInput.Get());
  if (CallStatic<float>(kTimeScale.Get()) < 0.05f) {
    CallStatic<void>(kSetTimeScale.Get(), 1.0f);
  }
  LogAction("story.storyUnstuck", "[Kibo] story: 剧情脱困已执行（repeat=%d 状态=%d 播放=%d）",
            repeat ? 1 : 0, static_cast<int>(state), playing_before ? 1 : 0);
}

// ================================================================ 游戏内时间
int PresetMinutes(const char* id) {
  if (std::strcmp(id, "utility.timeMinutes.preset.360") == 0) return 360;    // 清晨 06:00
  if (std::strcmp(id, "utility.timeMinutes.preset.720") == 0) return 720;    // 正午 12:00
  if (std::strcmp(id, "utility.timeMinutes.preset.1080") == 0) return 1080;  // 黄昏 18:00
  if (std::strcmp(id, "utility.timeMinutes.preset.0") == 0) return 0;        // 午夜 00:00
  return -1;
}
// PC lua_catalog utilities.applyEnv 的钳制：math.max(0, math.min(1439, m))
int ClampMinutes(int minutes) { return minutes < 0 ? 0 : (minutes > 1439 ? 1439 : minutes); }

// PC applyEnv time 分支：SetVirTimeWithMinute(m)（SetVirTimeWithMinute 内部乘 60 秒）。
bool JumpMinutesImpl(int minutes) {
  void* fn = kGameTimeMinute.Get();
  if (fn == nullptr) return false;
  CallStatic<void>(fn, static_cast<float>(ClampMinutes(minutes)));
  return true;
}

// PC applyEnv time 分支的"锁时间"部分：SetTimeOfDayTickFactor(0) 后再写分钟，
// 由 TickTime 每 1.5s 复写（PC 由 Lua 的 1.5s tick 驱动）。
bool ApplyTimeHoldImpl() {
  if (!g.time_hold) return false;
  if (void* factor = kGameTimeFactorSet.Get()) CallStatic<void>(factor, 0.0f);
  if (g.time_minutes < 0) return false;
  return JumpMinutesImpl(g.time_minutes);
}

void TimeTick(uint64_t now) {
  if (!g.time_hold) return;
  if (now < g.time_next) return;
  g.time_next = now + kTimeReapplyMs;
  ApplyTimeHoldImpl();
}

// PC src/menu_draw.inl:676-683 的等价行为：
//   state.desired["utility.timeMinutes"] = times[i]; state.desired["utility.lockTime"] = true;
// Lua 控件已注册时按 PC 原样转发；同时直接写一次 GameTime 让效果立即出现。
bool TimePreset(const char* id, std::string* error) {
  const int minutes = PresetMinutes(id);
  if (minutes < 0) {
    if (error != nullptr) *error = "未知时间预设";
    return false;
  }
  bool forwarded = false;
  if (lua::CatalogReady() && lua::ControlRegistered("utility.timeMinutes") &&
      lua::ControlRegistered("utility.lockTime")) {
    forwarded = lua::SetControl("utility.timeMinutes", static_cast<double>(minutes));
    forwarded = lua::SetControl("utility.lockTime", 1.0) && forwarded;
  }
  const bool jumped = JumpMinutesImpl(minutes);
  if (!forwarded && !jumped) {
    if (error != nullptr) *error = TimeWhy() != nullptr ? TimeWhy() : "时间控件未就绪";
    return false;
  }
  LogAction("utility.timeMinutes.preset",
            "[Kibo] util: 设置游戏内时间 %02d:%02d（lua=%d）", ClampMinutes(minutes) / 60,
            ClampMinutes(minutes) % 60, forwarded ? 1 : 0);
  return true;
}


// ================================================================ 控件归属
const char* const kStoryIds[] = {
    "story.autoSkipStory",
    "app.storyFocus",     "story.storyUnlockSkip", "story.storySkipAnim", "story.storySkip",
    "story.storyStopSkipAll", "story.storySkipAll", "story.storyUnstuck", "story.storySpeedOn",
    "story.storySpeedMultiplier", "story.storyAutoPlay", "story.storyAutoPick", nullptr};
const char* const kTimeIds[] = {"utility.timeMinutes.preset.360",
                                "utility.timeMinutes.preset.720",
                                "utility.timeMinutes.preset.1080",
                                "utility.timeMinutes.preset.0", nullptr};
// 给 Lead 集成用：dispatch.cpp RebuildAvailableJsonLocked 的 id 表可以直接遍历它。
const char* const kAllIds[] = {
    "app.storyFocus",     "story.storyUnlockSkip", "story.storySkipAnim", "story.storySkip",
    "story.storyStopSkipAll", "story.storySkipAll", "story.storyUnstuck", "story.storySpeedOn",
    "story.storySpeedMultiplier", "story.storyAutoPlay", "story.storyAutoPick",
    "utility.timeMinutes.preset.360", "utility.timeMinutes.preset.720",
    "utility.timeMinutes.preset.1080", "utility.timeMinutes.preset.0", nullptr};

bool InList(const char* const* list, const char* id) {
  if (id == nullptr || *id == 0) return false;
  for (const char* const* p = list; *p != nullptr; ++p) {
    if (std::strcmp(*p, id) == 0) return true;
  }
  return false;
}
bool OwnsStory(const char* id) { return InList(kStoryIds, id); }
bool OwnsTime(const char* id) { return InList(kTimeIds, id); }

bool IsFocusId(const char* id) { return std::strcmp(id, "app.storyFocus") == 0; }
// PC Set()（463 行）的 disabling 名单：关这些开关时不要求"可用"。
bool IsStorySwitch(const char* id) {
  return std::strcmp(id, "story.autoSkipStory") == 0 ||
         std::strcmp(id, "story.storyUnlockSkip") == 0 ||
         std::strcmp(id, "story.storySkipAnim") == 0 ||
         std::strcmp(id, "story.storySpeedOn") == 0 ||
         std::strcmp(id, "story.storyAutoPlay") == 0 ||
         std::strcmp(id, "story.storyAutoPick") == 0;
}

// PC Reason()（506 行）逐组对应 RefreshOptionalCapabilities 的 Mark()（354-359 行）。
const char* ReasonOf(const char* id) {
  if (id == nullptr || *id == 0) return "控件 id 为空";
  if (OwnsTime(id)) {
    const char* why = TimeWhy();
    return why != nullptr ? why : "";
  }
  if (!OwnsStory(id)) return "未知剧情控件";
  if (IsFocusId(id)) return "";                                  // PC gate=none
  if (std::strcmp(id, "story.storyStopSkipAll") == 0) return "";  // PC Mark(...,"") 恒可用
  const char* why = nullptr;
  if (std::strcmp(id, "story.storyUnstuck") == 0) {
    why = UnstuckWhy();
  } else if (std::strcmp(id, "story.storySpeedOn") == 0 ||
             std::strcmp(id, "story.storySpeedMultiplier") == 0) {
    why = SpeedWhy();
  } else if (std::strcmp(id, "story.storyAutoPlay") == 0) {
    why = AutoWhy();
  } else if (std::strcmp(id, "story.storyAutoPick") == 0) {
    why = PickWhy();
  } else if (std::strcmp(id, "story.storySkipAnim") == 0) {
    why = SkipWhy();
    if (why == nullptr) why = SpeedWhy();
  } else if (std::strcmp(id, "story.storySkipAll") == 0) {
    why = SkipWhy();
    if (why == nullptr) why = PickWhy();
  } else {
    why = SkipWhy();  // storyUnlockSkip / storySkip
  }
  return why != nullptr ? why : "";
}

// app.storyFocus：PC application.cpp:583 GateAllows + 572 UpdateFocusScope。
// 开启时把本模块的干预全部还原（剧情功能是 gate=focus，专注模式下不生效），
// 开关本身（desired 值）保留，关闭专注后下次 Tick 会重新应用。
void SetFocus(bool on) {
  g.focus = on;
  if (on) {
    RestoreAll();
    g.have_current = false;
    LogAction("app.storyFocus", "[Kibo] story: 剧情专注开启（暂停全部剧情干预，防卡死）");
  } else {
    LogAction("app.storyFocus", "[Kibo] story: 剧情专注关闭");
  }
}

// PC Set()（460-474 行）
bool SetStory(const char* id, double value, std::string* error) {
  if (!std::isfinite(value)) {
    if (error != nullptr) *error = "剧情参数必须是有限数";
    return false;
  }
  if (IsFocusId(id)) {
    SetFocus(value != 0.0);
    return true;
  }
  if (!MetaReady()) {
    if (error != nullptr) *error = ReasonOf(id);
    return false;
  }
  const bool enabled = value != 0.0;
  // autoSkipStory 的绑定是懒解析：开启时不因"元数据未就绪"拒绝，Tick 里再解析。
  if (std::strcmp(id, "story.autoSkipStory") != 0 && !(!enabled && IsStorySwitch(id)) &&
      !kibo::game::FeatureAvailable(id)) {
    if (error != nullptr) *error = ReasonOf(id);
    return false;
  }
  if (std::strcmp(id, "story.storySpeedMultiplier") == 0) {
    // PC: speed = clamp(value, 1.0, 9.9)
    g.speed = static_cast<float>(std::min(std::max(value, 1.0), 9.9));
    LogAction(id, "[Kibo] story: 剧情倍速 %.2fx", static_cast<double>(g.speed));
  } else if (std::strcmp(id, "story.autoSkipStory") == 0) {
    g.auto_skip = enabled;
    g.auto_skip_count = 0;
    g.auto_skip_wait_logged = false;
    LogAction(id, "[Kibo] story: 自动跳过剧情 %s", enabled ? "开启" : "关闭");
  } else if (std::strcmp(id, "story.storyUnlockSkip") == 0) {
    g.unlock = enabled;
    LogAction(id, "[Kibo] story: 解锁跳过 %s", enabled ? "开启" : "关闭");
  } else if (std::strcmp(id, "story.storySkipAnim") == 0) {
    g.skip_animation = enabled;
    LogAction(id, "[Kibo] story: 跳过动画 %s", enabled ? "开启" : "关闭");
  } else if (std::strcmp(id, "story.storySpeedOn") == 0) {
    g.speed_on = enabled;
    LogAction(id, "[Kibo] story: 剧情加速 %s", enabled ? "开启" : "关闭");
  } else if (std::strcmp(id, "story.storyAutoPlay") == 0) {
    g.auto_play = enabled;
    LogAction(id, "[Kibo] story: 自动播放 %s", enabled ? "开启" : "关闭");
  } else if (std::strcmp(id, "story.storyAutoPick") == 0) {
    g.auto_pick = enabled;
    LogAction(id, "[Kibo] story: 自动选对话 %s", enabled ? "开启" : "关闭");
  } else {
    if (error != nullptr) *error = "未知剧情设置";
    return false;
  }
  // PC Set() 尾部（472 行）
  if (!g.unlock && !g.skip_animation && !g.bulk) RestoreSkip();
  if (!g.speed_on && !g.skip_animation) RestoreSpeed();
  if (!g.auto_play) RestoreAuto();
  return true;
}

// PC Action()（475-484 行）
bool ActionStory(const char* id, std::string* error) {
  if (std::strcmp(id, "story.storyStopSkipAll") == 0) {
    if (g.bulk) {
      g.bulk = false;
      LogAction(id, "[Kibo] story: 已停止连续跳过");
    }
    return true;
  }
  if (!MetaReady()) {
    if (error != nullptr) *error = ReasonOf(id);
    return false;
  }
  if (std::strcmp(id, "story.storyUnstuck") == 0) {
    if (!UnstuckReady()) {
      if (error != nullptr) *error = ReasonOf(id);
      return false;
    }
    Unstuck();
    return true;
  }
  if (std::strcmp(id, "story.storySkipAll") == 0) {
    if (!PickReady()) {
      if (error != nullptr) *error = ReasonOf(id);
      return false;
    }
    // PC: SkipHooks(); bulk=true; bulk_started=now; bulk_next/idle/stall=0; bulk_count=0;
    //     bulk_controller/bulk_fragment.Reset()  —— hook 在差异 1 里已换成字段覆盖。
    g.bulk = true;
    g.bulk_started = NowMs();
    g.bulk_next = 0;
    g.bulk_idle = 0;
    g.bulk_stall = 0;
    g.bulk_count = 0;
    g.bulk_controller = nullptr;
    g.bulk_fragment = nullptr;
    LogAction(id, "[Kibo] story: 连续跳过开始");
    return true;
  }
  if (std::strcmp(id, "story.storySkip") == 0) {
    if (!SkipReady()) {
      if (error != nullptr) *error = ReasonOf(id);
      return false;
    }
    // PC: if(Tutorial()) return true; SkipHooks(); Refresh();
    //     Require(ForceSkip(*current) || NextDialog(*current), ...)
    // Tutorial() 恒 0（差异 3），SkipHooks 无 hook（差异 1）。
    RefreshContext();
    if (!g.have_current) {
      if (error != nullptr) *error = "读不到剧情上下文（StoryManager 未就绪）";
      return false;
    }
    const Context& c = g.current;
    if (!ForceSkip(c) && !NextDialog(c)) {
      if (error != nullptr) *error = "当前剧情无法安全跳过或推进（不在可跳过状态）";
      return false;
    }
    LogAction(id, "[Kibo] story: 已跳过当前剧情片段");
    return true;
  }
  if (error != nullptr) *error = "未知剧情动作";
  return false;
}

// 时间预设按钮（Time 模块的 action）
bool ActionTime(const char* id, std::string* error) {
  if (!OwnsTime(id)) {
    if (error != nullptr) *error = "未知时间动作";
    return false;
  }
  if (const char* why = TimeWhy()) {
    if (error != nullptr) *error = why;
    return false;
  }
  return TimePreset(id, error);
}

// PC Tick()（485-494 行）：唯一差别是开头多了 focus 门控（PC 在 application 层做）。
void StoryTick(uint64_t now) {
  if (!MetaReady()) return;
  const bool any =
      g.unlock || g.skip_animation || g.speed_on || g.auto_play || g.auto_pick || g.bulk ||
      g.auto_skip;
  if (g.focus || !any) {
    if (g.have_current || !g_saved.empty() || g.speed_saved || g.play_saved) {
      RestoreAll();
      g.have_current = false;
    }
    return;
  }
  if (g.auto_skip) AutoSkipTick(now);
  RefreshContext();
  if (!g.have_current) return;
  const Context& c = g.current;
  if (g.unlock) Unlock(c);
  if (g.skip_animation && !g.bulk && g.animation_attempt == 0 && Eligible(c) && Animation(c) &&
      now - g.fragment_since >= kAnimationDelayMs) {
    ForceSkip(c);
    g.animation_attempt = now;
  }
  ApplySpeed(c);
  if (g.auto_play) Auto(c, now);
  if (g.auto_pick) Pick(c, now);
  Bulk(c, now);
  if (!g.unlock && !g.skip_animation && !g.bulk) RestoreSkip();
}

// ================================================================ 注册
// 可用性回调只读已登记结果，不触发名字解析（可被任意线程查询）。
void RegisterStory() {
  RegFeature("app.storyFocus", [] { return true; });
  RegFeature("story.storyUnlockSkip", [] { return SkipReady(); });
  RegFeature("story.storySkipAnim", [] { return SkipReady() && SpeedReady(); });
  RegFeature("story.storySkip", [] { return SkipReady(); });
  RegFeature("story.storyStopSkipAll", [] { return true; });
  RegFeature("story.storySkipAll", [] { return SkipReady() && PickReady(); });
  RegFeature("story.autoSkipStory", [] { return AutoSkipReady(); });
  RegFeature("story.storyUnstuck", [] { return UnstuckReady(); });
  RegFeature("story.storySpeedOn", [] { return SpeedReady(); });
  RegFeature("story.storySpeedMultiplier", [] { return SpeedReady(); });
  RegFeature("story.storyAutoPlay", [] { return AutoReady(); });
  RegFeature("story.storyAutoPick", [] { return PickReady(); });
}
void RegisterTime() {
  RegFeature("utility.timeMinutes.preset.360", [] { return TimeReady(); });
  RegFeature("utility.timeMinutes.preset.720", [] { return TimeReady(); });
  RegFeature("utility.timeMinutes.preset.1080", [] { return TimeReady(); });
  RegFeature("utility.timeMinutes.preset.0", [] { return TimeReady(); });
}

// PC 每个子系统一个 Module（world/common.hpp 的 Module 写法）。
const world::Module kStoryModule{RegisterStory, nullptr, StoryTick,    OwnsStory,
                                 SetStory,      nullptr, ActionStory, ReasonOf};
const world::Module kTimeModule{RegisterTime, nullptr, TimeTick,    OwnsTime,
                                nullptr,      nullptr, ActionTime, ReasonOf};

const world::Module* OwnerOf(const char* id) {
  if (id == nullptr || *id == 0) return nullptr;
  if (OwnsStory(id)) return &kStoryModule;
  if (OwnsTime(id)) return &kTimeModule;
  return nullptr;
}

// ================================================================ 命令队列
// 菜单线程只入队；真正的游戏调用在 TickGameThread() 里（与 world 模块同一套约定）。
void Enqueue(int kind, const char* id, double value, const char* text) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_queue.size() >= 64) return;  // 队列满丢新命令，避免无界增长
  Command command;
  command.kind = kind;
  command.id = id != nullptr ? id : "";
  command.value = value;
  command.text = text != nullptr ? text : "";
  g_queue.push_back(std::move(command));
}

void DrainCommands() {
  for (int i = 0; i < 16; ++i) {
    Command command;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_queue.empty()) break;
      command = std::move(g_queue.front());
      g_queue.pop_front();
    }
    const world::Module* module = OwnerOf(command.id.c_str());
    if (module == nullptr) continue;
    std::string error;
    bool ok = false;
    if (command.kind == 0 && module->set != nullptr) {
      ok = module->set(command.id.c_str(), command.value, &error);
    } else if (command.kind == 1 && module->set_text != nullptr) {
      ok = module->set_text(command.id.c_str(), command.text.c_str(), &error);
    } else if (command.kind == 2 && module->action != nullptr) {
      ok = module->action(command.id.c_str(), &error);
    }
    if (!ok) {
      LogOnce(command.id.c_str(), "[Kibo] story: %s 失败: %s", command.id.c_str(),
              error.c_str());
    }
  }
}

}  // namespace

// ================================================================ 对外接口
// 是否"可以安全做 il2cpp 调用"的线程：Unity 主线程，或 Present 回调所在的渲染帧线程
// （driver_present RunFrameTicks 里 MarkFrameThread + world::TickGameThread 就是在后者跑）。
bool OnGameCallThread() {
  return world::OnUnityGameThread() || kibo::features::OnFrameThread();
}

void RegisterFeatures() {
  RegisterStory();
  RegisterTime();
  // 名字解析走 il2cpp API（rva_db.cpp MethodInfo），只能在上面的线程做。
  if (OnGameCallThread()) ResolveNames();
}

void Refresh() { RegisterFeatures(); }

bool SetValue(const char* control_id, double value, std::string* error) {
  if (error != nullptr) error->clear();
  if (control_id == nullptr || *control_id == 0) {
    if (error != nullptr) *error = "控件 id 为空";
    return false;
  }
  const world::Module* module = OwnerOf(control_id);
  if (module == nullptr) {
    if (error != nullptr) *error = "该控件不属于剧情/时间模块";
    return false;
  }
  if (module->set == nullptr) {
    if (error != nullptr) *error = "该控件不是数值控件（请用 Action）";
    return false;
  }
  // PC Set()：关剧情开关不要求可用性（disabling 放行，463 行）。
  const bool disabling = value == 0.0 && IsStorySwitch(control_id);
  if (!disabling && !kibo::game::FeatureAvailable(control_id)) {
    if (error != nullptr) *error = ReasonOf(control_id);
    return false;
  }
  Enqueue(0, control_id, value, nullptr);
  return true;
}

bool SetText(const char* control_id, const char* text, std::string* error) {
  if (error != nullptr) error->clear();
  (void)text;
  if (control_id == nullptr || *control_id == 0) {
    if (error != nullptr) *error = "控件 id 为空";
    return false;
  }
  if (OwnerOf(control_id) == nullptr) {
    if (error != nullptr) *error = "该控件不属于剧情/时间模块";
    return false;
  }
  // PC 的剧情/时间控件没有文本输入项（SetText 只为接口对齐）。
  if (error != nullptr) *error = "剧情/时间控件没有文本输入项";
  return false;
}

bool Action(const char* control_id, std::string* error) {
  if (error != nullptr) error->clear();
  if (control_id == nullptr || *control_id == 0) {
    if (error != nullptr) *error = "控件 id 为空";
    return false;
  }
  const world::Module* module = OwnerOf(control_id);
  if (module == nullptr) {
    if (error != nullptr) *error = "该控件不属于剧情/时间模块";
    return false;
  }
  if (module->action == nullptr) {
    if (error != nullptr) *error = "该控件不是动作控件";
    return false;
  }
  if (!kibo::game::FeatureAvailable(control_id)) {
    if (error != nullptr) *error = ReasonOf(control_id);
    return false;
  }
  Enqueue(2, control_id, 0.0, nullptr);
  return true;
}

bool Available(const char* control_id) { return kibo::game::FeatureAvailable(control_id); }

const char* Reason(const char* control_id) { return ReasonOf(control_id); }

void TickGameThread() {
  if (!kibo::game::Ready()) return;
  ResolveNames();
  DrainCommands();
  const uint64_t now = NowMs();
  StoryTick(now);
  TimeTick(now);
}

void Tick() {
  // 150ms 后台驱动线程：所有剧情/时间操作都要读写托管对象，只能等游戏线程。
  if (world::OnUnityGameThread()) {
    TickGameThread();
    return;
  }
  LogOnce("story.tick.bg",
          "[Kibo] story: 当前驱动线程不是 Unity 主线程，剧情功能保持惰性；"
          "需要在游戏线程调用 kibo::story::TickGameThread()（Present 回调 RunFrameTicks）");
}

bool StoryFocus() { return g.focus; }

const char* const* ControlIds() { return kAllIds; }

// 下面三个时间接口要求调用方在 Unity 游戏线程（会读/写游戏静态状态）。
bool JumpGameTimeMinutes(int minutes) {
  if (!OnGameCallThread()) return false;
  ResolveNames();
  return JumpMinutesImpl(minutes);
}

bool HoldGameTimeMinutes(int minutes) {
  if (!OnGameCallThread()) return false;
  ResolveNames();
  if (TimeWhy() != nullptr) return false;
  if (!g.time_hold) {
    void* get = kGameTimeFactorGet.Get();
    g.time_backup = get != nullptr ? CallStatic<float>(get) : 0.0f;
    g.time_hold = true;
  }
  g.time_minutes = ClampMinutes(minutes);
  g.time_next = 0;
  return ApplyTimeHoldImpl();
}

void ReleaseGameTimeHold() {
  if (!OnGameCallThread()) return;
  if (!g.time_hold) return;
  if (void* set = kGameTimeFactorSet.Get()) CallStatic<void>(set, g.time_backup);
  g.time_hold = false;
  g.time_minutes = -1;
  g.time_next = 0;
}

bool TimeHoldActive() { return g.time_hold; }

}  // namespace story
}  // namespace kibo

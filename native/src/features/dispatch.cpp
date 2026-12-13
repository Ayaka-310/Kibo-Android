// 功能模块统一入口实现（Lead 集成层）。
#include "kibo/api.hpp"
#include "kibo/features.hpp"

#include <atomic>
#include <cstdio>
#include <set>
#include <cstring>
#include <mutex>
#include <string>

#include "features/battle/common.hpp"
#include "features/driver_egl.hpp"
#include "features/driver_present.hpp"
#include "features/driver_vulkan.hpp"
#include "features/movement/common.hpp"
#include "features/story/story_features.hpp"
#include "features/world/unlock_allheroes.hpp"
#include "features/world/world_features.hpp"
#include "kibo/game_api.hpp"
#include "kibo/lua.hpp"
#include "log.hpp"

namespace kibo {
namespace world {
bool GroundTeleport(double x, double y, double z, bool has_height, double search_height,
                    std::string* error);  // features/world/teleport.cpp
}  // namespace world
namespace features {
namespace {

std::mutex g_mu;
bool g_inited = false;
unsigned g_tick = 0;
std::string g_available_json;

// 是否运行在"游戏帧线程"（Present 回调）。名字解析只能在游戏帧里做：
// HybridCLR 会在游戏线程改元数据，IPC 线程解析会 SIGSEGV（2026-12-09 实测）。
void RebuildAvailableJsonLocked();
thread_local bool g_on_frame_thread = false;

const char* const* kIdsForSummary(int* count);

namespace {
const char* const kAvailableIds[] = {
      "movement.fpsUnlock", "movement.targetFps", "movement.unlimitedFps",
      "movement.fov", "movement.fovValue", "movement.noFade", "movement.hideUi",
      "movement.gameSpeed", "movement.gameMultiplier", "movement.moveSpeed",
      "movement.moveMultiplier", "movement.infiniteSprint", "movement.freeMove",
      "movement.flightSpeed", "movement.customUid", "movement.customUidText",
      "movement.esp", "movement.espRange", "movement.espMonsters", "movement.espBox",
      "movement.espHp", "movement.espName", "movement.espDist", "movement.espToughness",
      "movement.espChests", "movement.espItems", "movement.espTeleport", "movement.espDirection", "movement.espShiny",
      "battle.god", "battle.stealth", "battle.multiHit", "battle.multiHitCount",
      "battle.forceBreak", "battle.alwaysCrit", "battle.forceOutBattle", "battle.duelWin",
      "battle.noSkillCd", "battle.catchNoCd", "battle.infiniteSp", "battle.monsterPassive",
      "movement.teleport", "movement.teleportX", "movement.teleportY", "movement.teleportZ",
      "movement.readPosition", "movement.tpSnapGround",
      "world.mapTeleport", "world.mapTeleportEnabled", "world.mapTeleportClose",
      "pickup.enabled", "pickup.items", "pickup.range", "pickup.interval", "pickup.maxSends",
      "world.puzzleSolve", "world.puzzleList", "world.puzzleCancel", "world.autoPuzzle",
      "aura.enabled", "aura.interval", "aura.killColorful", "aura.killFlash", "aura.keepHp",
      "aura.maxTargets", "aura.radius", "groundTeleport", "world.antiPullBack", "world.autoCloseTip", "pickup.books",
      "pickup.breakable", "pickup.chests", "pickup.home", "pickup.oculus",
      "utility.hideDamage", "utility.noCamera", "world.puzzleActivateNearby", "world.puzzleClaimNearby",
      "world.puzzleClaimRewards", "world.puzzleClearAttempts", "world.puzzleDelay", "world.puzzleId",
      "world.puzzleRange", "world.puzzleSolveId", "world.puzzleSolveWorldmap", "world.puzzleWorldmapId",
      "world.unlockWardrobe", "world.restoreWardrobe", "world.selections", "world.unlockHeroSkins", "world.unlockPetSkins", "world.unlockDormSkins", "world.clearLocalSkins", "world.unlockAllHeroes", "world.heroLevel", "world.heroRank", "world.heroStar", "world.heroGrade", "world.heroMaxLevel", "world.heroMaxTuning", "world.refreshHeroes",
      "app.storyFocus", "story.autoSkipStory", "story.storyUnlockSkip", "story.storySkipAnim", "story.storySkip", "story.storyStopSkipAll", "story.storySkipAll", "story.storyUnstuck", "story.storySpeedOn", "story.storySpeedMultiplier", "story.storyAutoPlay", "story.storyAutoPick", "utility.timeMinutes.preset.360", "utility.timeMinutes.preset.720", "utility.timeMinutes.preset.1080", "utility.timeMinutes.preset.0",
      "world.homeAutoWater", "world.homeAutoHarvest", "world.homeAutoReplant", "world.homeAutoRanch", "world.homeAutoCollect", "world.homeCollectNow", "world.homeFarmNow", "pickup.material", "pickup.pet", "pickup.currency", "pickup.building", "pickup.egg", "pickup.equipment", "pickup.quest", "pickup.tool", "movement.collectNext", "movement.collectReset", "movement.collectAvailable", "movement.collectGroup", "movement.collectKeyword", "ui.teleportPoints.save", "ui.teleportPoints.refresh", "ui.collection.scan",
};
}  // namespace

const char* const* kIdsForSummary(int* count) {
  *count = static_cast<int>(sizeof(kAvailableIds) / sizeof(kAvailableIds[0]));
  return kAvailableIds;
}

void RebuildAvailableJsonLocked() {
  std::string out = "[";
  bool first = true;
  for (const char* id : kAvailableIds) {
    if (!kibo::game::FeatureAvailable(id)) continue;
    if (!first) out += ',';
    first = false;
    out += '"';
    out += id;
    out += '"';
  }
  // Lua 控件（Kibo lua_catalog）：模块加载完成后才报告，菜单据此从"未接入"变"已接入"
  const std::string lua_ids = kibo::lua::RegisteredControlsJson();
  if (lua_ids.size() > 2) {  // "[]" 之外
    if (!first) out += ',';
    out += lua_ids.substr(1, lua_ids.size() - 2);
  }
  out += ']';
  g_available_json = out;
}

}  // namespace

// 注意：这三个必须定义在匿名命名空间之外，否则是内部链接 → so 里留下未定义符号，
// System.load 直接失败（2026-12-09 实测 RawExport / ReasonFor / 这三个同一类坑）。
// 注册完成后打一次"可用性摘要"：哪些接入、哪些没接入、各自原因。
// 这样用户/Lead 只看日志就能判断是名字没解析到、模块没就绪、还是功能本身未移植。
void LogAvailabilitySummary() {
  std::string available;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    RebuildAvailableJsonLocked();
    available = g_available_json;
  }
  int ok_count = 0;
  for (size_t i = 0; i < available.size(); ++i) {
    if (available[i] == '"') ++ok_count;
  }
  ok_count /= 2;
  LOGI("[Kibo] 功能自检：已接入 %d 项（菜单显示\"已接入\"）", ok_count);
  const char* const* ids = nullptr;
  int count = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    ids = kIdsForSummary(&count);
  }
  int missing = 0;
  for (int i = 0; i < count; ++i) {
    const char* id = ids[i];
    if (id == nullptr) continue;
    if (std::strstr(available.c_str(), (std::string("\"") + id + "\"").c_str()) != nullptr) continue;
    if (missing < 12) {
      const char* why = kibo::world::ReasonFor(id);
      LOGW("[Kibo] 功能自检：未接入 %s（原因：%s）", id,
           (why != nullptr && *why != 0) ? why : "模块未提供原因（可能未移植或绑定缺失）");
    }
    ++missing;
  }
  if (missing > 12) LOGW("[Kibo] 功能自检：另有 %d 项未接入（见菜单）", missing - 12);
  else if (missing == 0) LOGI("[Kibo] 功能自检：全部已接入");
}

void MarkFrameThread() { g_on_frame_thread = true; }
bool OnFrameThread() { return g_on_frame_thread; }
void RebuildAvailableCache() {
  std::lock_guard<std::mutex> lk(g_mu);
  RebuildAvailableJsonLocked();
}

void InitAll() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_inited) return;
  g_inited = true;
  kibo::features::movement::RegisterFeatures();
  kibo::battle::RegisterControls();
  kibo::world::RegisterFeatures();
  kibo::story::RegisterFeatures();
  kibo::battle::EnsureResolved();
  RebuildAvailableJsonLocked();
  // 每帧驱动：eglSwapBuffers（等于 PC 端的 Present hook），后面所有功能 Tick 都靠它驱动
  kibo::driver::InstallPresentIntercept();  // Vulkan Present（等价 PC 的 D3D Present hook）
  kibo::driver::Install();          // EGL（GLES 后端）
  kibo::driver::InstallVulkan();    // Vulkan 后端（两条都装，实际哪种后端哪条会跑）
}

void Refresh() {
  // 各模块的注册/解析都是幂等的：movement 用 call_once + 惰性重试、battle EnsureResolved 有 2s 重试、
  // world 用惰性名字槽。这里再跑一遍，确保名字层迟到时控件能从"不可用"变成"可用"。
  kibo::features::movement::RegisterFeatures();
  kibo::battle::RegisterControls();
  kibo::world::RegisterFeatures();
  kibo::battle::EnsureResolved();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    RebuildAvailableJsonLocked();
  }
  LOGI("[Kibo] features refreshed (names ready)");
}

bool ApplySet(const char* control_id, double value) {
  if (control_id == nullptr || *control_id == '\0') return false;
  // 崩溃归因用：执行前先落一行，这样闪退后日志最后一条就是"触发它的命令"。
  LOGI("[Kibo] exec: set %s=%.3f", control_id, value);
  // 世界/传送模块优先：它接管 movement.teleport*/readPosition/tpSnapGround 等 id
  std::string err;
  const char* owner = "none";
  bool ok = false;
  if (kibo::world::Set(control_id, value, &err)) { ok = true; owner = "world"; }
  else if (kibo::story::SetValue(control_id, value, &err)) { ok = true; owner = "story"; }
  else if (kibo::features::movement::Set(control_id, value)) { ok = true; owner = "movement"; }
  else if (kibo::battle::SetValue(control_id, value)) { ok = true; owner = "battle"; }
  // Lua 兜底放最后：不抢 movement/battle/world 的 id（aura/fishing/story/tasks/utilities/... 走这里）
  else if (kibo::lua::SetControl(control_id, value)) { ok = true; owner = "lua"; }
  // 成功记一行（同 id+值只记一次），方便从 kibo.log 判断"命令到了并且模块接住了"
  static std::mutex set_mu;
  static std::set<std::string> last_logged;
  char key[192];
  std::snprintf(key, sizeof(key), "%s=%.3f (%s)", control_id, value, owner);
  {
    std::lock_guard<std::mutex> lk(set_mu);
    if (ok && last_logged.size() < 256 && last_logged.insert(key).second) {
      LOGI("[Kibo] set ok: %s", key);
    }
  }
  if (!ok) {
    const char* why = kibo::world::ReasonFor(control_id);
    LOGW("[Kibo] 未接入的设置：%s（原因：%s）", control_id, why != nullptr ? why : "未知");
  }
  return ok;
}

bool ApplyAction(const char* control_id) {
  if (control_id == nullptr || *control_id == '\0') return false;
  // 临时调试探针：核对类/方法解析（用于定位 InputManager 方法解析失败）
  if (std::strcmp(control_id, "world.allheroProbe") == 0) {
    kibo::world::unlock_allheroes::EnsureBindings();
    kibo::world::unlock_allheroes::RequestProbe();
    LOGI("[Kibo] allhero 探针已排队（下一帧游戏线程执行）");
    return true;
  }
  if (std::strcmp(control_id, "kibo.probe.method") == 0) {
    struct Sample {
      const char* cls;
      const char* method;
      int argc;
    };
    static const Sample kSamples[] = {
        {"Lens.Framework.Managers.InputManager", "GetKeyCache", 1},
        {"Lens.Framework.Managers.InputManager", "OnKeyEvent", 3},
        {"Lens.Framework.Managers.InputManager", "OnAxisEvent", 2},
        {"Lens.Framework.Managers.InputManager", "HookKey", 2},
        {"Lens.Framework.Managers.JoystickManager", "GetPlayerJoystick", 0},
        {"Lens.Framework.UI.LJoystick", "get_Direction", 0},
        {"Azur.Gameplay.PlayerModule.HeroStore", "HasHeroClothing", 1},
        {"Azur.Gameplay.Table.TDHeroTable", "GetAllHeroList", 0},
        {"Azur.Gameplay.Table.TDHeroTable", "GetData", 2},
        {"Azur.Gameplay.Table.TDHeroClothingTable", "GetHeroClothingData", 1},
        {"Lens.Gameplay.UI.Util.GameUtil", "RefreshSkill", 3},
        {"Azur.Gameplay.Table.TDHomeDormSceneTable", "GetInstance", 1},
        {"Azur.Gameplay.Table.TDHomeDormSceneTable", "GetData", 2},
        {"Azur.Gameplay.PlayerModule.MyPlayerPositionComponent", "TryResolveTableBirthByWorldId", 3},
        {"Azur.Gameplay.PlayerModule.PlayerManager", "get_myDisplayPlayerId", 0},
        {"Azur.Gameplay.PlayerModule.PlayerManager", "get_isMountMainControl", 0},
    };
    for (const Sample& s2 : kSamples) {
      void* k = kibo::api::FindClass(s2.cls);
      void* m = kibo::api::FindMethod((std::string(s2.cls) + "::" + s2.method).c_str(), s2.argc);
      LOGI("[Kibo/probe] %s::%s argc=%d -> class=%p method=%p", s2.cls, s2.method, s2.argc, k, m);
    }
    return true;
  }
  LOGI("[Kibo] exec: action %s", control_id);
  // 任务传送（对齐 jshook_ly_v10：TaskMgr 取任务点坐标 -> 原生落地传送）
  if (std::strcmp(control_id, "tasks.teleport") == 0) {
    const std::string res = kibo::lua::RunSync("return __kibo_task.findPos()", 4000);
    LOGI("[Kibo] 任务传送 findPos -> %s", res.c_str());
    double x = 0, y = 0, z = 0;
    if (std::sscanf(res.c_str(), "OK|%lf|%lf|%lf", &x, &y, &z) == 3) {
      std::string terr;
      const bool ok = kibo::world::GroundTeleport(x, y, z, true, 4.0, &terr);
      LOGI("[Kibo] 任务传送 (%.2f, %.2f, %.2f) ok=%d%s", x, y, z, (int)ok,
           ok ? "" : (std::string(" 失败：") + terr).c_str());
      return ok;
    }
    LOGW("[Kibo] 任务传送失败：%s", res.c_str());
    return false;
  }
  std::string err;
  if (kibo::world::Execute(control_id, &err)) return true;
  if (kibo::story::Action(control_id, &err)) return true;
  // battle 页的按钮（强制脱战 / 对决秒胜）在 feat-battle 里是"置 1 触发"的
  if (kibo::battle::SetValue(control_id, 1.0)) return true;
  // movement 页里的按钮（保存坐标等）
  if (kibo::features::movement::Set(control_id, 1.0)) return true;
  // Lua 动作兜底（exploration/story/tasks/rewards/home/utility/radar 的 action 类控件）
  if (kibo::lua::RunControl(control_id)) return true;
  {
    const char* why = kibo::world::ReasonFor(control_id);
    LOGW("[Kibo] 未接入的动作：%s（原因：%s）", control_id, why != nullptr ? why : "未知");
  }
  return false;
}

bool ApplySetText(const char* control_id, const char* text) {
  if (control_id == nullptr || text == nullptr) return false;
  if (kibo::features::movement::SetText(control_id, text)) return true;
  std::string err;
  if (kibo::world::SetText(control_id, text, &err)) return true;
  if (kibo::story::SetText(control_id, text, &err)) return true;
  if (kibo::lua::SetControlText(control_id, text)) return true;
  return false;
}

void TickAll() {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_inited) return;
    ++g_tick;
  }
  // 启动阶段不做任何会碰游戏的事：movement::Tick() 会去装 get_deltaTime hook，
  // 这里改由用户第一次操作某个功能时（movement::Set → Start）再装。
  kibo::world::Tick();
  // 注意：battle 的 Tick* 必须在 Unity 游戏线程调用（movement 的 get_deltaTime detour 里），
  // 之前在后台线程调 battle::TickProps 会 SIGSEGV（crash 2026-12-08 15:44）。
}

const char* AvailableJson() {
  static thread_local std::string copy;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    // IPC 线程只读缓存：不在游戏帧线程就不要触发名字解析
    if (g_on_frame_thread) RebuildAvailableJsonLocked();
    copy = g_available_json;
  }
  return copy.c_str();
}

}  // namespace features
}  // namespace kibo
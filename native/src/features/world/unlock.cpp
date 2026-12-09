// 皮肤/衣装/角色解锁与属性覆写（15 个控件）。
//
// 进度（2026-12-09）：
//   P1  已接真实实现：world.unlockWardrobe / world.restoreWardrobe
//       -> unlock_wardrobe.cpp（移植 PC src/features/world_wardrobe.cpp 的
//          Unlock/Restore/Snapshot/Refresh 路径；绑定名逐条来自 PC Initialize()）
//   P1.2 待移植：world.selections（宿舍换装 combo，PC world_dorm.cpp:1154-1230 的 selections）
//   P2  待移植：world.unlockHeroSkins / world.unlockPetSkins / world.unlockDormSkins
//       -> PC world.cpp:1163 InstallSkillHooks、1702 HasHeroHook、1707 SendHook、
//          1771 EnsureSendHook、937 ExpandPetSet、1807 SkinMetadataAvailable
//   P3.1 已接真实实现：world.clearLocalSkins 的衣装半边（清存档 + 还原解锁集合 + 刷新）
//       -> unlock_wardrobe::ClearLocalSkins，PC world.cpp:2578-2585 的 wardrobe 分支
//   P3.2 已接真实实现：world.heroMaxLevel / world.heroMaxTuning
//       -> unlock_heroes.cpp（PC world.cpp:628-670 RestoreTuning/ApplyTuning；无 hook，
//          HeroData.lv|heroRank|heroStar|heroGrade + <heroDic>k__BackingField + get_inLoading 门控）
//   P4  已接真实实现（0 hook）：world.heroLevel / heroRank / heroStar / heroGrade（真实数据写入 +
//       复用 journal 还原）、world.refreshHeroes（PC RefreshModels 963-987）
//       -> unlock_hero_stats.cpp
//   P5.1 已接真实实现：world.unlockHeroSkins（2 个 hook：SendMsg + HeroStore.HasHeroClothing）
//       -> unlock_skin.cpp（PC world.cpp:1702 HasHeroHook / 1707 SendHook hero 分支 /
//          1771 EnsureSendHook / 700-760 ApplyHero / 2533 Set(unlockHeroSkins)）
//   P5.2 待移植：技能皮肤 8 连 hook（PC world.cpp:1163 InstallSkillHooks + 1200-1690）
//   P5  仍待移植：world.unlockAllHeroes / unlockPetSkins / unlockDormSkins /
//       world.selections -> PC world.cpp:1193-1589 virtual_heroes、937 ExpandPetSet、
//       world_dorm.cpp 场景 hook（详见 docs/remaining-hooks.md）
//
// 未移植的控件一律注册为"不可用"并在 Reason() 里写清缺什么，不做假可用。
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "features/world/common.hpp"
#include "features/world/unlock_allheroes.hpp"
#include "features/world/unlock_hero_stats.hpp"
#include "features/world/unlock_heroes.hpp"
#include "features/world/unlock_pet.hpp"
#include "features/world/unlock_dorm.hpp"
#include "features/world/unlock_skin.hpp"
#include "features/world/unlock_wardrobe.hpp"

namespace kibo {
namespace world {
namespace {

const char* const kWardrobeId = "world.unlockWardrobe";
const char* const kRestoreId = "world.restoreWardrobe";
const char* const kClearSkinsId = "world.clearLocalSkins";
const char* const kMaxLevelId = "world.heroMaxLevel";
const char* const kMaxTuningId = "world.heroMaxTuning";
const char* const kHeroStatIds[4] = {"world.heroLevel", "world.heroRank", "world.heroStar",
                                     "world.heroGrade"};
const char* const kRefreshId = "world.refreshHeroes";
const char* const kAllHeroesId = "world.unlockAllHeroes";
const char* const kHeroSkinsId = "world.unlockHeroSkins";
const char* const kDormSkinsId = "world.unlockDormSkins";
const char* const kPetSkinsId = "world.unlockPetSkins";
const char* const kSelectionsId = "world.selections";

struct Control {
  const char* id;
  const char* stage;
  const char* reason;
};

// 其余 5 个未移植控件：id 与 spec/menu.json / dispatch.cpp kIds 白名单一致。
const Control kControls[] = {
    {"world.selections", "P2.1",
     "P2.1 未移植：宿舍每角色下拉需要 (a) world_dorm.cpp:79 selections 表 + 1154-1230 的绑定/Hook，"
     "(b) 菜单自定义绘制（menu_ui.cpp 的 dorm 下拉，spec 里 visibleWhen=world.unlockDormSkins）；"
     "衣服侧选中已可用：把 base64 写进 <code_cache>/kibo/wardrobe.json 的 wardrobe 字段即可"},
    {"world.unlockHeroSkins", "P5.2",
     "P5.1 已接：SendMsg + HasHeroClothing 两个 hook；技能皮肤 8 连 hook（world.cpp:1163）属 P5.2"},
    {"world.unlockPetSkins", "P2",
     "P2 未移植：需宠物同步 hook + ExpandPetSet（world.cpp:937/1683）"},
    {"world.unlockDormSkins", "P2",
     "P2 未移植：需宿舍皮肤发包 hook + selections（world_dorm.cpp:1154-1230）"},
};

constexpr int kControlCount = static_cast<int>(sizeof(kControls) / sizeof(kControls[0]));

const Control* Find(const char* id) {
  if (id == nullptr || *id == 0) return nullptr;
  for (int i = 0; i < kControlCount; ++i) {
    if (std::strcmp(kControls[i].id, id) == 0) return &kControls[i];
  }
  return nullptr;
}

bool IsWardrobe(const char* id) { return id != nullptr && std::strcmp(id, kWardrobeId) == 0; }
bool IsRestore(const char* id) { return id != nullptr && std::strcmp(id, kRestoreId) == 0; }
bool IsClearSkins(const char* id) { return id != nullptr && std::strcmp(id, kClearSkinsId) == 0; }
bool IsHeroSkins(const char* id) { return id != nullptr && std::strcmp(id, kHeroSkinsId) == 0; }
bool IsDormSkins(const char* id) { return id != nullptr && std::strcmp(id, kDormSkinsId) == 0; }
bool IsPetSkins(const char* id) { return id != nullptr && std::strcmp(id, kPetSkinsId) == 0; }
bool IsMaxLevel(const char* id) { return id != nullptr && std::strcmp(id, kMaxLevelId) == 0; }
bool IsMaxTuning(const char* id) { return id != nullptr && std::strcmp(id, kMaxTuningId) == 0; }
bool IsRefresh(const char* id) { return id != nullptr && std::strcmp(id, kRefreshId) == 0; }
bool IsAllHeroes(const char* id) { return id != nullptr && std::strcmp(id, kAllHeroesId) == 0; }
// 返回 0..3（lv/rank/star/grade），不是属性控件返回 -1。
int HeroStatIndex(const char* id) {
  if (id == nullptr) return -1;
  for (int i = 0; i < 4; ++i) {
    if (std::strcmp(id, kHeroStatIds[i]) == 0) return i;
  }
  return -1;
}

// 可用性回调：可在任意线程被调用（IPC/菜单）。EnsureBindings 内部只在游戏线程真正解析；
// 其它线程只返回当前状态，不碰 il2cpp 元数据。
bool WardrobeAvailable() {
  unlock_wardrobe::EnsureBindings();
  return unlock_wardrobe::Ready();
}

bool ClearSkinsAvailable() {
  unlock_wardrobe::EnsureBindings();
  return unlock_wardrobe::Ready();
}

bool HeroAvailable() {
  unlock_heroes::EnsureBindings();
  return unlock_heroes::Ready();
}

// P5.1 本地英雄皮肤：绑定（游戏线程解析）就绪即可点击；点击时才安装 2 个 hook。
bool HeroSkinsAvailable() {
  unlock_skin::EnsureBindings();
  return unlock_skin::Available();
}

bool DormSkinsAvailable() {
  unlock_dorm::EnsureBindings();
  return unlock_dorm::Ready();
}

bool PetSkinsAvailable() {
  unlock_pet::EnsureBindings();
  return unlock_pet::Available();
}

bool HeroStatsAvailable() {
  unlock_hero_stats::EnsureBindings();
  return unlock_hero_stats::StatsReady();
}

bool RefreshAvailable() {
  unlock_hero_stats::EnsureRefreshBindings();
  return unlock_hero_stats::RefreshReady();
}

bool AllHeroesAvailable() {
  unlock_allheroes::EnsureBindings();
  return unlock_allheroes::Ready();
}

bool NotReady() { return false; }

bool Owns(const char* id) {
  if (id == nullptr || *id == 0) return false;
  return IsWardrobe(id) || IsRestore(id) || IsClearSkins(id) || IsMaxLevel(id) ||
         IsMaxTuning(id) || IsRefresh(id) || IsAllHeroes(id) || HeroStatIndex(id) >= 0 ||
         Find(id) != nullptr;
}

// P2/P3/P1.2 未移植控件：只回原因，不调游戏方法。
bool Reject(const Control& c, std::string* error) {
  if (error != nullptr) *error = c.reason;
  LogOnce(c.id, "[Kibo/world] %s 不可用：%s", c.id, c.reason);
  return false;
}

bool SetValue(const char* id, double value, std::string* error) {
  if (IsWardrobe(id)) {
    if (!unlock_wardrobe::EnsureBindings()) {
      if (error != nullptr) *error = unlock_wardrobe::Reason();
      return false;
    }
    return unlock_wardrobe::SetEnabled(value != 0.0, error);
  }
  if (IsClearSkins(id)) {
    if (error != nullptr) *error = "该控件是按钮，请用动作（action）触发";
    return false;
  }
  if (IsMaxLevel(id)) {
    if (!unlock_heroes::EnsureBindings()) {
      if (error != nullptr) *error = unlock_heroes::Reason();
      return false;
    }
    return unlock_heroes::SetMaxLevel(value != 0.0, error);
  }
  if (IsMaxTuning(id)) {
    if (!unlock_heroes::EnsureBindings()) {
      if (error != nullptr) *error = unlock_heroes::Reason();
      return false;
    }
    return unlock_heroes::SetMaxTuning(value != 0.0, error);
  }
  if (IsPetSkins(id)) {
    if (!unlock_pet::EnsureBindings()) {
      if (error != nullptr) *error = unlock_pet::Reason();
      return false;
    }
    return unlock_pet::SetEnabled(value != 0.0, error);
  }
  if (IsDormSkins(id)) {
    if (!unlock_dorm::EnsureBindings()) {
      if (error != nullptr) *error = unlock_dorm::Reason();
      return false;
    }
    return unlock_dorm::SetEnabled(value != 0.0, error);
  }
  if (IsHeroSkins(id)) {
    // P5.1：Setter 内部会再 EnsureBindings 一次；这里先给出可读原因。
    if (!unlock_skin::EnsureBindings()) {
      if (error != nullptr) *error = unlock_skin::Reason();
      return false;
    }
    return unlock_skin::SetEnabled(value != 0.0, error);
  }
  if (IsAllHeroes(id)) {
    if (!unlock_allheroes::EnsureBindings()) {
      if (error != nullptr) *error = unlock_allheroes::Reason();
      return false;
    }
    return unlock_allheroes::SetEnabled(value != 0.0, error);
  }
  {
    const int stat = HeroStatIndex(id);
    if (stat >= 0) {
      if (!unlock_hero_stats::EnsureBindings()) {
        if (error != nullptr) *error = unlock_hero_stats::StatsReason();
        return false;
      }
      return unlock_hero_stats::SetStat(stat, value, error);
    }
  }
  const Control* c = Find(id);
  if (c == nullptr) {
    if (error != nullptr) *error = "未知外观/角色解锁控件";
    return false;
  }
  return Reject(*c, error);
}

bool SetText(const char* id, const char* text, std::string* error) {
  if (id != nullptr && std::strcmp(id, kSelectionsId) == 0) {
    // 菜单下拉选中的 itemId（文本）→ 应用到当前英雄
    if (text == nullptr || *text == 0) {
      if (error != nullptr) *error = "未选择宿舍换装项";
      return false;
    }
    const uint32_t item = static_cast<uint32_t>(std::strtoul(text, nullptr, 10));
    return unlock_dorm::ApplySelectionById(item, error);
  }
  (void)text;
  if (IsWardrobe(id) || IsRestore(id) || IsClearSkins(id) || IsHeroSkins(id) || IsDormSkins(id) || IsPetSkins(id) ||
      (id != nullptr && std::strcmp(id, kSelectionsId) == 0) ||
      IsMaxLevel(id) || IsMaxTuning(id) || IsRefresh(id) || IsAllHeroes(id) ||
      HeroStatIndex(id) >= 0) {
    if (error != nullptr) *error = "该控件不接受文本";
    return false;
  }
  const Control* c = Find(id);
  if (c == nullptr) {
    if (error != nullptr) *error = "未知外观/角色解锁文本控件";
    return false;
  }
  return Reject(*c, error);
}

bool Action(const char* id, std::string* error) {
  if (id != nullptr && std::strcmp(id, "world.allheroProbe") == 0) {
    unlock_allheroes::EnsureBindings();
    unlock_allheroes::LogProbe();
    return true;
  }
  if (IsRestore(id)) {
    if (!unlock_wardrobe::EnsureBindings()) {
      if (error != nullptr) *error = unlock_wardrobe::Reason();
      return false;
    }
    return unlock_wardrobe::RestoreNow(error);
  }
  if (IsClearSkins(id)) {
    if (!unlock_wardrobe::EnsureBindings()) {
      if (error != nullptr) *error = unlock_wardrobe::Reason();
      return false;
    }
    if (!unlock_wardrobe::ClearLocalSkins(error)) return false;
    // P4：顺带还原英雄属性覆写（真实数据，clearLocalSkins = 清理全部本地修改）。
    std::string stats_error;
    if (unlock_hero_stats::EnsureBindings() && !unlock_hero_stats::RestoreAll(&stats_error)) {
      if (error != nullptr) *error = stats_error;
      return false;
    }
    // P5.1：还原本地英雄皮肤（PC world.cpp:2578-2585 RestoreChanges(false) 的皮肤半边）。
    std::string skins_error;
    if (unlock_skin::Ready() && !unlock_skin::RestoreNow(&skins_error)) {
      if (error != nullptr) *error = skins_error;
      return false;
    }
    return true;
  }
  if (IsRefresh(id)) {
    if (!unlock_hero_stats::EnsureRefreshBindings()) {
      if (error != nullptr) *error = unlock_hero_stats::RefreshReason();
      return false;
    }
    return unlock_hero_stats::RefreshNow(error);
  }
  if (IsDormSkins(id) || IsPetSkins(id)) {
    if (error != nullptr) *error = "该控件是开关，请用 set 触发";
    return false;
  }
  if (IsHeroSkins(id)) {
    if (error != nullptr) *error = "该控件是开关，请用 set 触发";
    return false;
  }
  const Control* c = Find(id);
  if (c == nullptr) {
    if (error != nullptr) *error = "未知外观/角色解锁动作";
    return false;
  }
  return Reject(*c, error);
}

// 菜单按 id 逐个问原因：衣装两项走真实绑定状态，其余走静态原因表。
const char* Reason(const char* id) {
  if (id == nullptr) return "未知控件";
  if (IsWardrobe(id) || IsRestore(id) || IsClearSkins(id)) {
    const char* why = unlock_wardrobe::Reason();
    return (why != nullptr && *why != 0) ? why : "";
  }
  if (IsMaxLevel(id) || IsMaxTuning(id)) {
    const char* why = unlock_heroes::Reason();
    return (why != nullptr && *why != 0) ? why : "";
  }
  if (IsPetSkins(id)) {
    unlock_pet::EnsureBindings();
    return unlock_pet::Reason();
  }
  if (IsDormSkins(id)) {
    unlock_dorm::EnsureBindings();
    return unlock_dorm::Reason();
  }
  if (IsHeroSkins(id)) {
    // P5.1：绑定缺失 / hook 安装失败 / 最近一次本地应用错误 / 已开启提示。
    unlock_skin::EnsureBindings();
    return unlock_skin::Reason();
  }
  if (IsAllHeroes(id)) {
    unlock_allheroes::EnsureBindings();
    return unlock_allheroes::Reason();
  }
  if (HeroStatIndex(id) >= 0) {
    const char* why = unlock_hero_stats::StatsReason();
    if (why != nullptr && *why != 0) return why;
    return "真实数据修改（服务器/重登后可能被覆盖；clearLocalSkins 可还原）";
  }
  if (IsRefresh(id)) {
    const char* why = unlock_hero_stats::RefreshReason();
    return (why != nullptr && *why != 0) ? why : "";
  }
  const Control* c = Find(id);
  return c != nullptr ? c->reason : "未实现（不在外观/角色解锁模块）";
}

void Register() {
  for (int i = 0; i < kControlCount; ++i) {
    RegFeature(kControls[i].id, &NotReady);
  }
  // P5.1 已接真实实现：绑定就绪即可用；真正安装 SendMsg/HasHeroClothing hook 在开启时做。
  RegFeature(kHeroSkinsId, &HeroSkinsAvailable);
  RegFeature(kDormSkinsId, &DormSkinsAvailable);
  RegFeature(kPetSkinsId, &PetSkinsAvailable);
  // P1 已接真实实现：可用性由绑定是否全部解析决定（缺一个就不可用 + Reason 说明）。
  RegFeature(kWardrobeId, &WardrobeAvailable);
  RegFeature(kRestoreId, &WardrobeAvailable);
  RegFeature(kClearSkinsId, &ClearSkinsAvailable);
  RegFeature(kMaxLevelId, &HeroAvailable);
  RegFeature(kMaxTuningId, &HeroAvailable);
  for (const char* stat_id : kHeroStatIds) RegFeature(stat_id, &HeroStatsAvailable);
  RegFeature(kRefreshId, &RefreshAvailable);
  // P5.3：块 1（绑定+契约）已就位，块 2/3 未移植 → 可用性恒 false（Reason 说明进度）。
  RegFeature(kAllHeroesId, &AllHeroesAvailable);
}

bool Init(std::string* error) {
  // 不在这里强行解析（可能在错误线程/元数据未就绪）：返回 true，交给游戏线程惰性绑定，
  // 避免把 features::InitAll 拖成失败。
  if (error != nullptr) error->clear();
  unlock_wardrobe::EnsureBindings();
  return true;
}

void Tick(uint64_t now_ms) {
  unlock_wardrobe::EnsureBindings();
  unlock_wardrobe::Tick(now_ms);
  unlock_heroes::EnsureBindings();
  unlock_heroes::Tick(now_ms);
  // P5.1：游戏线程惰性解析皮肤绑定（detour 之外的绑定重试都挂在这里）。
  unlock_skin::Tick(now_ms);
  unlock_dorm::Tick(now_ms);
  unlock_pet::Tick(now_ms);
  // P4：游戏线程上惰性解析一次绑定，菜单"已接入"不必等用户先点一次。
  unlock_hero_stats::EnsureBindings();
  unlock_hero_stats::EnsureRefreshBindings();
  // P5.3：全角色解锁绑定体检（失败每 2s 重试；成功只打一行汇总）+ 虚拟记录每 2s 判脏重建。
  unlock_allheroes::EnsureBindings();
  unlock_allheroes::Tick(now_ms);
}

const Module kModule{Register, Init, Tick, Owns, SetValue, SetText, Action, Reason};

}  // namespace

const Module& UnlockModule() { return kModule; }

bool DormSelectionsCsv(std::string* out, std::string* error) {
  // 宿舍下拉选项要遍历表（每英雄一次 GetData），不能每 2 秒 status 轮询都重算，
  // 否则会明显卡顿。这里缓存 30 秒。
  static std::mutex mu;
  static std::string cache;
  static uint64_t cache_ms = 0;
  {
    std::lock_guard<std::mutex> lk(mu);
    const uint64_t now = kibo::world::NowMs();
    if (!cache.empty() && now - cache_ms < 30000) {
      if (out != nullptr) *out = cache;
      return true;
    }
  }
  if (!unlock_dorm::EnsureBindings()) {
    if (error != nullptr) *error = unlock_dorm::Reason();
    return false;
  }
  std::string built;
  std::string err;
  if (!unlock_dorm::BuildOptions(&built, &err)) {
    if (error != nullptr) *error = err;
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(mu);
    cache = built;
    cache_ms = kibo::world::NowMs();
  }
  if (out != nullptr) *out = built;
  return true;
}

uint32_t DormSelectedHero() { return unlock_dorm::SelectedHero(); }

}  // namespace world
}  // namespace kibo

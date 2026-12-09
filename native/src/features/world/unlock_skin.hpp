// P5.1：本地英雄衣装/皮肤（world.unlockHeroSkins）。
//
// 逐条移植自 PC /storage/emulated/0/Kibo-main/src/features/world.cpp：
//   InstallSkillHooks()  1163-1193（P5.2，本轮不做）
//   HasHeroHook()        1702-1706  -> HasHeroClothingDetour()
//   SendHook() hero 分支 1730-1739  -> SendMsgDetour() / HandleOutgoing()
//   EnsureSendHook()     1771-1782  -> InstallHooks()
//   SkinMetadataAvailable() 1807-1820（只取 P5.1 需要的子集）
//   InitializeSkins()/BindSkinMetadata() 1830-1925（名字逐条照抄）
//   ApplyHero()/ApplyHeroRecords() 700-760 -> ApplyHeroSkin()
//   IsLocalHero()        694-700   -> IsLocalHero()
//   ValidateHeroSkin()   689-703   -> SkinBelongsToHero()
//   CompletePacket()     2265-2281 -> CompletePacket()
//   Set("unlockHeroSkins") 2533-2553 -> SetEnabled()
//
// 本轮（P5.1）只装 2 个 hook：
//   1) NetManager.SendMsg：拦截发往服务器的 CSUpdateSkin 请求，本地改 HeroData.clothingId、
//      派发主玩家模型刷新，然后用 packet 自己的 OnNetMsgCallback 回一个成功/失败码，
//      不再把「未拥有皮肤」的请求发给服务器（PC 同款策略）。
//   2) HeroStore.HasHeroClothing：用户开启后恒返回 true（>0 的衣装 id），让 UI 判定为已拥有。
// 技能皮肤 8 连 hook（GetNoSlotSkill / IsSkinnedSkill ...）属 P5.2，未装。
//
// 与 PC 的差异（P5.1 刻意的最小集，风险见交付说明）：
//   - 只写 HeroData.clothingId；不写 HeroCreateData/FormationHero 的 creation clothing
//     （需要 Dictionary 枚举），也不持久化 chosen_hero_skins（重登后需重新选）。
//   - 关闭时不恢复服务端数据（服务端本来就没收到请求），只按 journal 还原本地 clothingId。
//   - 不做 ValidateHookBody / 热更新解释器 dispatch 校验（本仓库 MethodHook 只有 AOT 分支）。
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_skin {

// 游戏线程惰性解析绑定（幂等；程序集代数变化才重试）。非游戏线程只返回当前状态。
bool EnsureBindings();
// 绑定是否全部就绪（纯读取，任意线程可调）。
bool Ready();
// 可用性（菜单/RegisterFeature 用）：绑定就绪即"已接入"；真正安装 hook 在开启时做。
bool Available();
// 不可用原因（缺哪些名字 / hook 安装失败 / 最近一次本地应用错误）。
const char* Reason();

// PC world.cpp:2533 Set("unlockHeroSkins")。
// on=true：确保绑定 + 安装 SendMsg/HasHeroClothing 两个 hook + 打开行为开关
//          （此时 detour 才改数据；默认关闭）。
// on=false：关闭行为开关（hook 保留，detour 恢复纯转发）+ 按 journal 还原本地 clothingId。
bool SetEnabled(bool on, std::string* error);

// world.clearLocalSkins 的皮肤半边（PC RestoreChanges(false)）：还原本地 clothingId、
// 清空 journal、关闭行为开关。需要在游戏线程调用。
bool RestoreNow(std::string* error);

// 游戏线程分帧（由 unlock.cpp 的 Tick 转发）：惰性绑定重试。
void Tick(uint64_t now_ms);

// 诊断：命中次数（SendMsg 接管次数 / HasHeroClothing 放行次数 / 技能 hook 命中）。
uint64_t SendHits();
uint64_t HasHeroHits();
uint64_t SkillHits();

// ---- SendMsg 单 hook 分发（PC 只有一个 SendMsg hook，hero/pet/dorm 共用）
// 同目录其它皮肤模块（unlock_pet）把「未匹配到 hero 分支的包」处理器注册进来。
// 处理器在游戏线程、SendMsg hook 内被调用；返回 true = 已接管（不转发给服务器）。
using PacketHandler = bool (*)(void* packet);
// 最多 4 个；重复注册返回 true（幂等）。失败（表满/null）返回 false。
bool RegisterPacketHandler(PacketHandler handler);
// 确保 SendMsg hook 已安装（hero/pet 谁先开启都能装上；绑定仍是本模块的完整绑定）。
bool EnsurePacketHook(std::string* error);
bool PacketHookReady();

}  // namespace unlock_skin
}  // namespace world
}  // namespace kibo

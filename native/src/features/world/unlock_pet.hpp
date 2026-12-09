// unlockPetSkins 完整版（world.unlockPetSkins）：本地宠物皮肤。
// 逐条移植自 PC /storage/emulated/0/Kibo-main/src/features/world.cpp：
//   ApplyPet 843-891 / RestorePetSet 892-903 / PetCatalog 904-936 / ExpandPetSet 937-977 /
//   SelectedPetSkin 1634-1657 / ApplyPetSkinAfterSync 1656-1676 / PetPopulateHook 1677-1681 /
//   PetNormalHook 1682-1686 / PetTrialHook 1687-1691 / InstallPetHooks 1692-1716 /
//   SendHook pet 分支 1740-1766 / CreateRecords 668-687（宠物半边）/
//   Set(unlockPetSkins) 2533-2553 / SaveSelections-LoadSelections 2309-2360（pet 段）
//
// 4 个 hook：
//   1) SendMsg（pet 分支）：由 unlock_skin 持有的**唯一**SendMsg hook 分发进来
//      （PC 同样只有一个 SendMsg hook，hero/pet 共用）；本模块用
//      unlock_skin::RegisterPacketHandler() 注册处理函数。
//   2) Lens.Gameplay.UI.PetData::Populate(PetbaseInfo)
//   3) PetData::SyncNormalPetInfo(PetbaseInfo)
//   4) PetData::SyncTrialPetInfo(PetbaseInfo)
//   皮肤目录：TDPetSkinTable 的 GetInstance/GetData 是泛型基类
//   TDBaseTable<object,TDPetSkin,int> 的实例/静态方法，按声明类查不到；
//   本模块用 class_get_parent 深查找 + MethodInfo.methodPointer 调用来解析（见 ResolveDeep）。
//
// 日志 tag：[Kibo/pet]
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_pet {

// 游戏线程惰性解析（镜像代数变化才重试）。非游戏线程只返回当前状态。
bool EnsureBindings();
bool Ready();
bool Available();
// 不可用原因（缺哪些名字 / hook 安装失败 / 最近错误）。
const char* Reason();

// PC world.cpp:2533 Set("unlockPetSkins")：
//   on：EnsurePacketHook(SendMsg) + 3 个 PetData hook + ExpandPetSet(全皮肤加入背包)
//       + 读 pet_skins.json 重新应用
//   off：关行为 + 还原 PetData.wearSkinId/HeroCreateData.petSkinId/KiBoData.skinId
//        + RestorePetSet
bool SetEnabled(bool on, std::string* error);

// clearLocalSkins 的宠物半边（PC RestoreChanges(true) + RestorePetSet）。
bool RestoreNow(std::string* error);

void Tick(uint64_t now_ms);

// 诊断
uint64_t SendHits();        // SendMsg pet 分支接管次数
uint64_t PopulateHits();    // 3 个同步 hook 合计命中（改 wearSkinId 的次数）

}  // namespace unlock_pet
}  // namespace world
}  // namespace kibo

// P1：本地衣装（world.unlockWardrobe / world.restoreWardrobe）。
// 移植自 PC src/features/world_wardrobe.cpp 的 Unlock/Restore/Snapshot 路径，
// 只做"本地解锁 + 可还原"这一半（选中表 Apply/Deserialize 与收包 hook 属 P1.2）。
//
// 名字全部来自 PC Initialize()（world_wardrobe.cpp:383-441）的断言，逐条照抄；
// 任一绑定解析不到就整体不可用，Reason() 列出缺什么（绝不假装可用）。
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_wardrobe {

// 游戏线程上解析绑定（幂等，失败 1s 退避重试）。非游戏线程直接返回 false。
bool EnsureBindings();
// 绑定是否全部就绪（纯读取，可在任意线程调用）。
bool Ready();
// 不可用原因（绑定缺失清单 / API 未就绪）。
const char* Reason();

// PC world_wardrobe.cpp:475 Set(unlockWardrobe)：1=本地解锁并快照，0=还原。
bool SetEnabled(bool on, std::string* error);
// PC world_wardrobe.cpp:491 Action(restoreWardrobe)：清选中并还原。
bool RestoreNow(std::string* error);
// 游戏线程分帧：异步表/存档晚到时的重试（PC world_wardrobe.cpp:496 Tick）。
void Tick(uint64_t now_ms);

// ---- P2：衣装选中持久化（PC world_wardrobe.cpp:250-286 Serialize/Deserialize、
//      551-575 SaveSelections/LoadSelections、268-286 Apply）
// 存档：<RVA 表目录>/wardrobe.json，格式 { "schemaVersion":1, "wardrobe":"<base64>" }。
// 开 unlockWardrobe 时若存档存在，按 PC StartCurrent()（285 行）反序列化并 Apply。
bool ImportSelection(const char* base64, std::string* error);  // 写入存档（导入通道）
bool ApplySavedSelection(std::string* error);   // 读存档 -> Deserialize -> PopulateDecorate
bool ClearSavedSelection(std::string* error);   // 删存档（PC ClearSelections 的一半）
// P3.1 world.clearLocalSkins 的衣装半边：清存档 + 还原解锁集合 + 刷新（PC world.cpp:2578-2585
// 里 world_wardrobe::ClearSelections + RestoreChanges(false) 的等价物；宿舍半边未移植）。
bool ClearLocalSkins(std::string* error);
const char* SelectionReason();                  // 持久化子系统的不可用原因（空=就绪）
bool PersistReady();

}  // namespace unlock_wardrobe
}  // namespace world
}  // namespace kibo

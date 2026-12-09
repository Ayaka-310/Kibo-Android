// world.unlockAllHeroes —— PC virtual_heroes 子系统的完整移植（分块）。
//
// 现状：**块 1（绑定 + 方法契约校验）已移植**；块 2/3（虚拟 HeroData 记录创建、
// SyncMyPlayerFormationData hook、Restore/RestoreFormations）待续。为不误导用户，
// 在块 2/3 落地前本模块 Ready() 恒为 false，菜单保持"未接入 + 缺什么"。
//
// PC 参考：src/features/world.cpp
//   virtual_heroes::Bind()            1556-1651（v.* 40+ 绑定 + validated_contracts）
//   virtual_heroes::Options/Binding   1193-1211
//   Set(unlockAllHeroes)              2515-2527
//   FormationHook / Replacement / Map 1456-1490
//   Restore / RestoreFormations       1450-1575 区段
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_allheroes {

bool EnsureBindings();  // 游戏线程解析（2s 退避重试）
bool Ready();
// 只打印绑定指针（不执行游戏调用），用于诊断 Build 崩溃
void LogProbe();
// 请求在下一次游戏线程 Tick 里执行 LogProbe（IPC 线程不能碰游戏对象）
void RequestProbe();           // 绑定 + HeroData 字段偏移就绪
const char* Reason();   // 缺哪些绑定/字段
bool SetEnabled(bool on, std::string* error);  // world.unlockAllHeroes（PC 2515-2527）
void Tick(uint64_t now_ms);                    // 开启后每 2s 重建一次（BuildStamp 判脏）
// PC 1520-1560 Packet()：供 SendMsg hook（unlock_skin 持有）转发的包内 GUID 替换。
bool HandlePacket(void* proto, std::string* error);

}  // namespace unlock_allheroes
}  // namespace world
}  // namespace kibo

// world.unlockDormSkins —— PC world_dorm.cpp 的移植（8+ hook、dorm 绑定、场景还原）。
// 语义：本地把"每角色宿舍皮肤"写进 HomeDormHeroBackGroundData 的选择表，并在
// 进/切宿舍场景、场景数据同步后重新应用；关闭时还原原始选择表。
// 线程：全部 hook 只在 Unity 游戏线程触发；Set/Tick 由 world 模块在游戏线程调用。
// 日志：tag [Kibo/dorm]，绑定成功一行；缺失一次列清；hook 安装/失败/30s 命中计数。
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_dorm {

bool EnsureBindings();  // 游戏线程解析（失败 2s 退避重试）
bool Ready();           // 绑定 + hook 目标都就绪
const char* Reason();
bool SetEnabled(bool on, std::string* error);
void Tick(uint64_t now_ms);                  // 场景加载后的延迟重试
bool HandlePacket(void* proto);              // SendMsg 里转发过来的 dorm 包（CSChangeHeroBackGround/CSHomeDormEnter）
bool ApplyNow(std::string* error);           // 幂等应用当前选择（hook/Set 共用）
bool RestoreNow(std::string* error);         // 还原原始选择表

}  // namespace unlock_dorm
}  // namespace world
}  // namespace kibo

#pragma once
#include <cstdint>
namespace kibo { namespace driver {
bool InstallPresentIntercept();
// 游戏主线程每帧调用（由 LuaManager.Tick detour 驱动）：所有功能 Tick 都在主线程跑，
// 避免在渲染线程调用游戏的物理/导航方法（NavmeshCut 崩溃根因）。
void RunGameThreadTicks();
bool PresentWrapped();
uint64_t PresentFrames();
} }

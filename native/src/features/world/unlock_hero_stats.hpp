// P4：0 hook 两组 —— 英雄属性覆写（heroLevel/heroRank/heroStar/heroGrade）
//      与 refreshHeroes（本地刷新编队/模型）。
// 复用 P3.2 的 HeroData 绑定（lv/heroRank/heroStar/heroGrade + <heroDic>k__BackingField），
// 不新增任何 hook。属性写的是**真实 HeroData 数据**（PC 走 virtual_heroes 虚拟化），
// 因此 Reason/日志都注明"真实数据、服务器可覆盖"。
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_hero_stats {

// 0=level 1=rank 2=star 3=grade（与 unlock.cpp 的 id 顺序一致）
bool EnsureBindings();
bool StatsReady();
const char* StatsReason();

bool SetStat(int which, double value, std::string* error);  // 范围 1..100 / 0..6，必须是整数
bool RestoreAll(std::string* error);                        // 还原全部属性覆写（clearLocalSkins 用）
void Tick(uint64_t now_ms);

// refreshHeroes（PC world.cpp:963-987 RefreshModels）
bool EnsureRefreshBindings();
bool RefreshReady();
const char* RefreshReason();
bool RefreshNow(std::string* error);

}  // namespace unlock_hero_stats
}  // namespace world
}  // namespace kibo

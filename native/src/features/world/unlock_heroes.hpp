// P3.2：满级满命（world.heroMaxLevel / world.heroMaxTuning）。
// 移植自 PC src/features/world.cpp:628-670（RestoreTuning/TuningAvailable/ApplyTuning）
// 与 1829-1872 的 HeroData 绑定名（lv/heroRank/heroStar/heroGrade、<heroDic>k__BackingField）。
//
// 语义（与 PC 一致）：本地把每个 HeroData 的 lv 写成 100、heroRank/heroStar/heroGrade 写成 6；
//   - 只有用户显式打开开关才写（默认关闭）；
//   - 写之前快照原值 + 对象身份（klass/指针），关闭时逐字段还原；
//   - 对象失效（重登/换角色/GC）跳过并 WARN，等用户重新点；
//   - GameFlow.get_inLoading() 为 true 时不写，登记到 Tick 重试（PC 同款门控）；
//   - 日志明确写"本地修改，服务端/重登后可能被覆盖"。
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {
namespace unlock_heroes {

bool EnsureBindings();       // 游戏线程解析绑定（幂等，缺一项即整体不可用）
bool Ready();                // 绑定是否就绪（可在任意线程读）
const char* Reason();        // 不可用原因（缺类/缺成员清单）
bool MaxLevelOn();   // 供其他模块判断"满级已开"（与 HeroData.lv 同字段，需互斥）
bool MaxTuningOn();  // 同上（heroRank/heroStar/heroGrade）
bool SetMaxLevel(bool on, std::string* error);   // world.heroMaxLevel
bool SetMaxTuning(bool on, std::string* error);  // world.heroMaxTuning
void Tick(uint64_t now_ms);  // 加载完成后补写 / 失败重试

}  // namespace unlock_heroes
}  // namespace world
}  // namespace kibo

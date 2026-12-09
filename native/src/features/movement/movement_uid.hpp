// movement.customUid / movement.customUidText（安卓版自定义 UID，PC 没有）。
//
// 目标（任务书）：
//   1) 先试 MyPlayerData::get_uid / get_Uid 读当前值；
//   2) 数值型 UID 可写：开关打开写自定义值，关闭按快照还原（还原前校验现值==我们写入的值）；
//   3) 只有字符串 UID 时，用 il2cpp_string_new 写字段（字段可写时）；
//   4) 两种都不行 → 保持"未接入"，并在日志里写清缺什么。
//
// 实机结论（2026-12-09）：写 PlayerInfoData.id 成功（1735122265 -> 9999999），但界面 UID 不变
// （displayId 14620024153 未变）——界面读的是 PlayerManager::get_myDisplayPlayerId()（ulong 编码值）。
// 因此主方案改为：MethodHook hook get_myDisplayPlayerId，按模式返回自定义值；id 覆写降级为回退。
//
// 本版本（com.manjuu.promilia Android 1.0，rvadb 2026-12-08）实测：
//   * MyPlayerData 上**没有** get_uid / get_Uid（class 内 0 个匹配成员）；
//   * 也没有 displayId / get_displayId；
//   * UID 实际存储：PlayerManager.get_myPlayerData() -> MyPlayerData.baseInfoData(@0x70)
//     -> Azur.Gameplay.PlayerModule.PlayerInfoData.id(uint32 @0x10)；
//     显示 UID 由 PlayerManager.get_myDisplayPlayerId()(ulong) = EncodePlayerId(playerId) 得到；
//     PlayerInfoData 另有 PopulatePlayerId(uint) 可作为官方写入入口（回读不一致时兜底尝试）；
//   因此本实现走"数值型 UID 字段"分支：读写 PlayerInfoData.id，displayId 只做前后日志对照。
//
// 日志 tag：[Kibo/movement]
#pragma once

namespace kibo {
namespace features {
namespace movement {
namespace uid {

// 绑定是否就绪（纯名字解析；任意线程可调，内部 1s 退避重试）。
bool Available();
// 最近一次不可用原因（静态字符串，可给菜单/IPC 用）。
const char* Reason();

// customUid 开关：true=把 UID 改成 customUidText 的值；false=按快照还原。
bool SetEnabled(bool on);
// customUidText：十进制字符串（0..4294967295）。开启状态下立即生效。
bool SetText(const char* text);
// 还原（__restore_all / Stop 调用）。
void RestoreAll();
// 游戏线程每帧（Present/TickFrame）：开关期间每 2s 校验，被服务器回写时补写。
void TickFrame();

}  // namespace uid
}  // namespace movement
}  // namespace features
}  // namespace kibo

// HOOKPROBE 单点实测通道（build_apk.sh --hookprobe / cmake -DKIBO_HOOKPROBE=ON）。
//
// 目的：只验证「inline patch libil2cpp 代码段」本身会不会被 ACE 在 30 分钟内 SIGKILL，
// 不做任何功能、不写游戏数据。目标方法（PC world.cpp:1891 绑定，rvadb 核对）：
//   Azur.Gameplay.PlayerModule.HeroStore::HasHeroClothing(System.Int32):System.Boolean
//   detour 只做：MatchesMethod 判定 + 命中计数 + 每 30 秒一条
//   "[Kibo/hookprobe] HasHeroClothing 命中 n=…"，然后原样转发原函数。
//
// 接线：game_entry.cpp 的 #ifdef KIBO_HOOKPROBE 分支调用 StartMethodHookProbe()。
// 非 probe 构建里 probe.cpp 提供空实现，调用点也在 #ifdef 内，双保险。
#pragma once

namespace kibo {
namespace hook {

// 幂等。起后台线程：等 il2cpp API + 目标方法解析就绪 -> 装一个 MethodHook ->
// 每 30 秒打心跳/命中数（同时尝试摘掉 rva_init.cpp 里旧的 get_deltaTime 探测 hook，
// 保证本构建只剩 HasHeroClothing 这一个 patch，见 probe.cpp 注释）。
void StartMethodHookProbe();

// 卸载探测 hook（Disable -> Remove）。调用方必须保证此刻没有 detour 在途
// （停止轮询/游戏空闲后再调用）。返回 true 表示已经没有探测 hook。
bool StopMethodHookProbe();

// 探测 hook 是否处于已安装状态（诊断用）。
bool MethodHookProbeInstalled();

}  // namespace hook
}  // namespace kibo

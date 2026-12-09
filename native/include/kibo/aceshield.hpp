// ACE 自毁路径屏蔽（只改数据段，不碰代码段，规避 ScanOpcode）
//
// 依据（前期逆向 /root/workspace/ace-recon/ace-detection-logic.md）：
//   libtersafe2.so 命中检测后走 0x1d0a60 -> bl getpid; mov w1,#9; bl kill  => kill(getpid(), SIGKILL)
//   SIGKILL 自尽 => 没有 tombstone、没有 am_kill，正是我们看到的"进程凭空消失"。
//
// 做法：找到 libtersafe2 里指向 libc kill/_exit/abort 的 GOT 槽（JUMP_SLOT/GLOB_DAT/ABS64），
// 把槽里的**函数指针**换成我们的桩。槽在 .got.plt / .data.rel.ro，属于数据段：
//   - 不改任何指令字节 → ScanOpcode 扫不到
//   - kill 调用仍然发生，但被我们吞掉并记日志
// 注意：检测结果仍可能被上报服务端（封号风险），本模块只保证"不闪退"。
#pragma once

namespace kibo {
namespace aceshield {

// 幂等：找到 libtersafe2 并把 kill/_exit/abort 的 GOT 槽换成桩。返回补丁的槽数量。
int PatchDestroyPath();
// 后台看门狗：ACE 可能重新解析/刷新 GOT，定期重新打补丁（不刷屏）。
void StartWatchdog();
// 诊断串（补丁了几个槽、libtersafe2 base、最近命中次数）。
const char* Status();

}  // namespace aceshield
}  // namespace kibo

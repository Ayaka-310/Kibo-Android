// 功能模块统一入口：注册可用性、菜单命令分发、周期驱动。
#pragma once

namespace kibo {
namespace features {

// 幂等：注册所有页面的控件可用性（RVA 表未就绪时先注册为不可用）
void InitAll();
// 名字层（RVA 表 / il2cpp API）就绪后调用：重新注册可用性并让各模块重新解析名字
void Refresh();
// 菜单命令：id 与 spec/menu.json 一致；返回是否被某个模块接住
bool ApplySet(const char* control_id, double value);
bool ApplySetText(const char* control_id, const char* text);
// 按钮类动作（传送/读取坐标/地图传送/一键解密/列表/取消）
bool ApplyAction(const char* control_id);
// 周期驱动（每 100~200ms 调一次；各模块自己决定要不要在游戏线程做）
void TickAll();
// 可用控件 id 的 JSON 数组字符串（给悬浮窗显示"已接入/未接入"）
const char* AvailableJson();
// 标记/查询"当前线程是游戏帧线程"（Present 回调里调用 MarkFrameThread）
void MarkFrameThread();
bool OnFrameThread();
// 在游戏帧线程里刷新可用性缓存（IPC 只读缓存，不触发解析）
void RebuildAvailableCache();
// 注册完成后打一次可用性摘要（含未接入原因），便于只看日志定位
void LogAvailabilitySummary();

}  // namespace features
}  // namespace kibo

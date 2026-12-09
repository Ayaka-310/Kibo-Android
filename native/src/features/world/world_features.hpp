// 传送/世界/拾取/解密 功能的对外接口（游戏进程 native 宿主用）。
//
// 线程模型：
//   - Tick()            宿主线程入口：内部用 /proc/self/task/<tid>/comm 判断是否
//                       在 Unity 游戏线程。是则排空命令 + 跑模块分帧；否则
//                       （例如宿主 150ms 后台驱动线程）只执行纯内存设置，
//                       按钮动作留在队列里等游戏线程入口。
//   - TickGameThread()  必须在 Unity 游戏线程调用：动作队列 + 模块分帧。
//   - Set/SetText/Execute 可以从任意线程调用：只入队，真正的游戏调用在
//                       下一次 Tick() 里做（返回 false 表示控件不属于本模块
//                       或当前不可用，error 给出原因）。
//   - Available/Reason  不调用游戏方法，可从任意线程调用。
//
// 控件 id 与 spec/menu.json 完全一致；未实现的 id 不注册，菜单显示未接入。
#pragma once

#include <cstdint>
#include <string>

namespace kibo {
namespace world {

// 静态构造里已自动执行；重复调用无副作用（注册控件可用性回调）。
void RegisterFeatures();

// 可选：宿主确认游戏已就绪后调用，返回 RVA 表是否就绪；失败写 error。
bool Initialize(std::string* error);

// 宿主线程每帧调用（自动判断是否游戏线程，见上）。
void Tick();
// 必须在 Unity 游戏线程调用：动作队列 + 模块分帧。
void TickGameThread();
// 当前线程是否被判定为 Unity 游戏线程。
bool IsGameThread();

bool Set(const char* control_id, double value, std::string* error);
bool SetText(const char* control_id, const char* text, std::string* error);
bool Execute(const char* control_id, std::string* error);
// 控件不可用的具体原因（名字缺失/模块未就绪），用于日志定位
const char* ReasonFor(const char* id);

bool Available(const char* control_id);
const char* Reason(const char* control_id);

// 最近一次动作输出（readPosition 坐标文本 / 附近谜题列表），UTF-8；
// 没有输出时返回空串。
const char* LastMessage();

// 最近一次读到的玩家坐标；没有读到过返回 false。
bool LastPosition(double* x, double* y, double* z);
// 只在"读取坐标/传送"后返回 true 一次（供 status 一次性回传，避免覆盖手输数值）。
bool ConsumeLastPosition(double* x, double* y, double* z);
// 宿舍换装下拉数据：hero:item|item;…（供 status 回传给悬浮窗）
bool DormSelectionsCsv(std::string* out, std::string* error);
uint32_t DormSelectedHero();

// 取消待结算状态并清空命令队列（不还原任何游戏状态）。
void Shutdown();

}  // namespace world
}  // namespace kibo
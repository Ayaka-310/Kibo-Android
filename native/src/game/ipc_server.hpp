// 游戏进程侧 IPC 服务：抽象 Unix socket "kibo.<包名>"，JSON 行协议。
#pragma once

#include <string>

namespace kibo {
namespace game {

// 绑定并 listen；成功起 accept 线程返回 true，失败把原因写进 *err。
bool StartIpc(const std::string& pkg, std::string* err);

// 预留：进程退出/测试用。当前游戏进程常驻，不主动关闭。
void StopIpc();

}  // namespace game
}  // namespace kibo

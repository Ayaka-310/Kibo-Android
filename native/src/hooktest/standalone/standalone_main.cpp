// 设备端自检入口（独立可执行文件，不依赖游戏进程）。
// 构建：cmake --build build/native --target hooktest_runner
// 运行：/system/bin/linker64 build/native/hooktest_runner
// 连跑两次：验证 IPC {"cmd":"hooktest"} 被重复触发也稳定（计数/句柄复位）。
#include <stdio.h>

#include "hooktest/hooktest.hpp"

int main() {
  bool ok = kibo::hooktest::Run();
  printf("%s\n", kibo::hooktest::LastReport().c_str());
  ok = kibo::hooktest::Run() && ok;  // 第二次
  printf("%s\n", kibo::hooktest::LastReport().c_str());
  fflush(stdout);
  return ok ? 0 : 1;
}

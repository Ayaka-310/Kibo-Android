// 皮肤/衣装/角色解锁与属性覆写模块的对外接口（P0 骨架）。
// 实现在 unlock.cpp；注册入口由 features/world/common.cpp 的 Modules() 持有。
#pragma once

namespace kibo {
namespace world {

struct Module;
const Module& UnlockModule();

}  // namespace world
}  // namespace kibo

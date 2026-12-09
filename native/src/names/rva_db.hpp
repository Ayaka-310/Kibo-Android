// RVA 表（RVDB1）native 读取器 + kibo::game 名字解析强实现。
#pragma once

#include <cstdint>

namespace kibo {
namespace names {

bool Init(const char* path);
bool Ready();
const char* LoadedPath();
int ClassCount();
int MethodCount();
int FieldCount();
uintptr_t Base();

// "命名空间.类::方法" + 参数个数 -> RVA；找不到返回 false
bool LookupMethod(const char* class_method, int argc, uint32_t* rva_out);
// "命名空间.类::字段" -> 字段 offset（仅 offset 有效的字段）
bool LookupField(const char* class_field, int32_t* offset_out);

}  // namespace names
}  // namespace kibo

// 内部实现头：il2cpp_api.cpp / rva_db.cpp 共用。公开契约在 include/kibo/api.hpp。
#pragma once
#include "kibo/api.hpp"

namespace kibo {
namespace api {

// rva_db.cpp 的 RVA 表兜底路径需要判断 API 是否真的可用（而不是表就绪）。
bool DomainReady();

}  // namespace api
}  // namespace kibo

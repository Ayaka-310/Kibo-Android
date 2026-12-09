// il2cpp 运行时 API 动态解析（dlsym）公共契约。
//
// 背景（实测修正）：磁盘上的 libil2cpp.so 是条纹壳，静态 dynsym 名字是乱的；
// libtprt 加载解密后，运行时 link_map 里的 libil2cpp.so 导出完整 il2cpp_* API。
// 所以这里全部用 dlopen(RTLD_NOLOAD)+dlsym，不硬编码任何 VA/偏移。
//
// 用法：
//   if (kibo::api::Init()) { void* klass = kibo::api::FindClass("UnityEngine.Vector3"); }
//   void* mi = kibo::game::MethodInfo("Lens.Foo::Bar", 2);
//   auto r = kibo::game::Invoke<int>("Lens.Foo::Bar", 2, this_ptr, 1, 2);
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <tuple>
#include <type_traits>
#include <utility>

namespace kibo {
namespace api {

// 一次 dlsym 出来的函数指针表；未解析的成员为 nullptr。
struct Table {
  void* handle = nullptr;
  int resolved = 0;
  int total = 0;
  bool ready = false;

  void* (*domain_get)();
  void* (*domain_get_assemblies)(void* domain, size_t* size);
  void* (*thread_attach)(void* domain);
  void* (*thread_current)();
  void* (*assembly_get_image)(void* assembly);
  size_t (*image_get_class_count)(void* image);
  void* (*image_get_class)(void* image, size_t index);
  void* (*class_from_name)(void* image, const char* namespaze, const char* name);
  void* (*class_from_il2cpp_type)(void* type);
  const char* (*class_get_name)(void* klass);
  const char* (*class_get_namespace)(void* klass);
  void* (*class_get_method_from_name)(void* klass, const char* name, int argc);
  void* (*class_get_methods)(void* klass, void** iter);
  void* (*class_get_field_from_name)(void* klass, const char* name);
  const char* (*method_get_name)(void* method);
  int (*method_get_param_count)(void* method);
  size_t (*field_get_offset)(void* field);
  void (*field_get_value)(void* obj, void* field, void* out);
  void (*field_set_value)(void* obj, void* field, void* value);
  void* (*runtime_invoke)(void* method, void* obj, void** params, void** exc);
  void* (*object_new)(void* klass);
  void* (*string_new)(const char* str);
  void* (*array_new)(void* klass, size_t length);
  uint32_t (*gchandle_new)(void* obj, bool pinned);
  void* (*object_unbox)(void* obj);
};

// 幂等初始化；dlopen+dlsym。失败只 log 一次；il2cpp 晚加载时可重复调用重试。
bool Init();
bool Ready();
Table& Get();
// dlsym 命中数/总数（未 Init 返回 0）。
int ResolvedCount();
int TotalCount();
// 解析方式：none / dlopen / maps+dlopen / memory-elf
const char* Mode();
// 游戏侧从 /proc/self/maps 算出的 il2cpp base（可选提示；内存 ELF 解析优先试它）。
void SetBaseHint(uintptr_t base);

// 全部已登记的 il2cpp_* 导出符号：按名取地址（未命中返回 0）/ 已登记数量。
// 实现在 il2cpp_api.cpp，用 extern "C" + default visibility 导出（避免 C++ 符号被内部化）
extern "C" unsigned long kibo_raw_export(const char* name);
extern "C" int kibo_export_count();

inline uintptr_t RawExport(const char* name) {
  return static_cast<uintptr_t>(kibo_raw_export(name));
}
inline int ExportCount() { return kibo_export_count(); }

// 镜像列表代数：每次重建（HybridCLR 业务程序集加载/热更）就 +1。
// 功能模块应据此做事件驱动重试，而不是按时间轮询。
int ImageGeneration();

// 最近一次失败原因（静态字符串）。
const char* LastError();

// 名字解析（带缓存；未命中返回 nullptr / false）。
void* FindClass(const char* full_name);                       // "命名空间.类"
void* FindMethod(const char* full_name, int argc);            // "命名空间.类::方法"；argc<0 取同名第一个
bool FindField(const char* full_name, void** field_out, uint32_t* offset_out);

// 每个线程首次调用 il2cpp API 前 attach 到 domain；失败返回 false。
bool EnsureThreadAttached();

// 指针是否落在某个已加载模块的 PT_LOAD 可执行段（校验 MethodInfo.methodPointer）。
bool IsExecutablePointer(void* p);

// 设备端自检：单行 JSON（静态缓冲，内部加锁）；并 log 一次。
const char* ProbeJson();

namespace detail {
template <class Tuple, size_t... I>
inline void FillArgv(void** argv, Tuple& t, std::index_sequence<I...>) {
  ((argv[I] = static_cast<void*>(&std::get<I>(t))), ...);
}
}  // namespace detail

}  // namespace api

namespace game {

// 真实 MethodInfo*（泛型/反射调用用）；失败返回 nullptr。
// 注意：API 不可用时 RVA 表只能给函数指针，给不了 MethodInfo，所以返回 nullptr。
void* MethodInfo(const char* class_method, int argc);

// 用 il2cpp_runtime_invoke 按名字调用（能处理泛型实例化/真实 MethodInfo）。
// obj = this（静态方法传 nullptr）；args 按值传入，内部取地址组 void**。
// 返回值：R 为 void 时忽略；R 为指针时直接转；R 为值类型时按 IL2CPP 装箱对象 +16 字节取。
template <class R, class... A>
inline R Invoke(const char* class_method, int argc, void* obj, A... args) {
  void* mi = MethodInfo(class_method, argc);
  if (mi == nullptr) {
    if constexpr (!std::is_void_v<R>) return R{};
    else return;
  }
  std::tuple<std::decay_t<A>...> store(args...);
  void* argv[sizeof...(A) + 1] = {};
  api::detail::FillArgv(argv, store, std::index_sequence_for<A...>{});
  void* exc = nullptr;
  void* ret = api::Get().runtime_invoke(
      mi, obj, sizeof...(A) == 0 ? nullptr : argv, &exc);
  if (exc != nullptr) {
    if constexpr (!std::is_void_v<R>) return R{};
    else return;
  }
  if constexpr (std::is_void_v<R>) {
    return;
  } else if constexpr (std::is_pointer_v<R>) {
    return reinterpret_cast<R>(ret);
  } else {
    if (ret == nullptr) return R{};
    // Il2CppObject 头 = klass* + monitor* = 16B（arm64）；值类型返回是装箱对象。
    return *reinterpret_cast<R*>(reinterpret_cast<char*>(ret) + 16);
  }
}

}  // namespace game
}  // namespace kibo

// ------------------------------------------------ C ABI（给 IPC / hooktest_runner 接）
// 建议在 native/src/game/ipc_server.cpp 增加：
//   if (cmd == "api_probe") return kibo_api_probe_json();
extern "C" {
// 单行 JSON 自检：符号命中数、domain、attached、样例类/方法/字段解析结果（并 log 一次）。
const char* kibo_api_probe_json(void);
// 把 JSON 拷进 out（返回写入长度）；cap<=0 返回 0。
int kibo_api_probe(char* out, int cap);
int kibo_api_resolved(void);
int kibo_api_total(void);
}
// P1：本地衣装解锁/还原（world.unlockWardrobe / world.restoreWardrobe）。
//
// 逐条移植自 PC src/features/world_wardrobe.cpp（同目录 *_catalog.json 只是菜单元数据）：
//   Unlock()        234-249   -> DoUnlock()
//   Refresh()       173-181   -> RefreshAdapter()
//   Capture()       182-205   -> CaptureUnlocked()
//   Restore()       206-222   -> DoRestore()
//   CopyIntegers()  112-128   -> CopyInts()
//   Keys()          129-132   -> DictKeys()
//   EncodeIds()     223-233   -> EncodeU32Array()
//   Initialize()    375-441   -> Bind()（只取本半需要的绑定，名字逐条照抄）
//   Set()           475-490   -> SetEnabled()
//   Action()        491-495   -> RestoreNow()
//   Tick()          496-509   -> Tick()
//
// 与 PC 的差异（刻意，且都是本半不需要的部分）：
//   1) 不写回 avatarData 的 sex/headImgUrl/m_PartInfoDict/m_listDecorate 等字段：
//      那是"选中衣装应用"路径（PC Apply/Deserialize，world_wardrobe.cpp:258-286），属 P1.2。
//   2) 不用 System.Array.SetValue(Object,Int32)（2 参重载有 Int32/Int64 歧义，按名解析不安全），
//      直接按 IL2CPP 数组布局写值：元素数据 @0x20，uint32 步长 4（与 common.cpp kArrayDataOff 一致）。
//   3) 不需要 CSProtoIDType 枚举静态字段与收包 hook（PC HandlePacket 是服务端回包路径）。
//
// 线程：所有游戏调用只在 Unity/Present 帧线程执行（world::OnUnityGameThread 或 Present 标记），
// 其余线程只读状态（Ready/Reason 不做解析、不碰托管内存）。
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_wardrobe.hpp"
#include "json.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "names/rva_db.hpp"

namespace kibo {
namespace world {
namespace unlock_wardrobe {
namespace {

constexpr uintptr_t kArrayDataOff = 0x20;  // IL2CPP 数组：bounds@0x10, max_length@0x18, data@0x20

api::Table& T() { return api::Get(); }

std::mutex g_mu;                 // g_error / g_missing（游戏线程写，菜单线程读）
std::string g_missing;           // 绑定缺失清单
std::string g_error;             // 最近一次操作错误
bool g_bound = false;
bool g_enabled = false;
bool g_retry_pending = false;
uint64_t g_next_retry = 0;
std::vector<int32_t> g_saved_unlocked;  // 快照：解锁集合
bool g_snapshot_valid = false;

struct Bindings {
  // 类
  void* clothes = nullptr;   // Protocal.Cs.ClothesInfo（P1.2 用，先解析便于提前报缺失）
  void* sync = nullptr;      // Protocal.Cs.SCClothesInfo
  void* i32 = nullptr;       // System.Int32
  void* u32 = nullptr;       // System.UInt32
  // 方法（argc 与 PC Initialize 的签名一致）
  void* manager_get = nullptr;  // AzurWorld::get_playerMgr() 静态
  void* player_get = nullptr;   // PlayerManager::get_myPlayerData()
  void* adapter_get = nullptr;  // PlayerManager::get_myPlayerUnitAdapter()
  void* refresh = nullptr;      // PlayerUnitAdapter::RefreshFormation(Action,bool)
  void* sync_clothes = nullptr; // MyPlayerData::SyncClothesInfo(SCClothesInfo)
  void* table_get = nullptr;    // TDClothingItemTable::GetInstance(bool) 静态
  void* table_count = nullptr;  // TDClothingItemTable::get_count()
  void* sync_ctor = nullptr;    // SCClothesInfo::.ctor()
  void* set_unlocks = nullptr;  // SCClothesInfo::set_unlockClothes(UInt32[])
  // 字段
  void* unlock_field = nullptr;   // MyPlayerData::unlockedClothes (HashSet<Int32>)
  uintptr_t unlock_off = 0;
  void* toc_offsets = nullptr;    // TDClothingItemTable::m_DataOffset
  uintptr_t toc_offsets_off = 0;

  // ---- P2：选中衣装持久化（PC Initialize() 的 serialize/apply 部分）
  void* avatar = nullptr;        // Azur.Gameplay.PlayerModule.PlayerWardrobeData
  void* avatar_field = nullptr;  // MyPlayerData::avatarData
  uintptr_t avatar_off = 0;
  void* sex_field = nullptr;     // PlayerWardrobeData::sex (Int32)
  uintptr_t sex_off = 0;
  void* populate = nullptr;      // PlayerWardrobeData::PopulateDecorate(ClothesInfo)
  void* set_sex = nullptr;       // ClothesInfo::set_sex(UInt32)
  void* serializer = nullptr;    // ProtoBuf.Serializer.NonGeneric
  void* clone_fn = nullptr;      // DeepClone(Object) 静态
  void* serialize_fn = nullptr;  // Serialize(Stream,Object) 静态
  void* deserialize_fn = nullptr;  // Deserialize(Type,Stream) 静态
  void* stream = nullptr;        // System.IO.MemoryStream
  void* stream_ctor = nullptr;   // .ctor()
  void* stream_bytes_ctor = nullptr;  // .ctor(Byte[])
  void* to_array = nullptr;      // MemoryStream::ToArray()
  void* b64_encode = nullptr;    // Convert::ToBase64String(Byte[]) 静态
  void* b64_decode = nullptr;    // Convert::FromBase64String(String) 静态
  void* stream_len = nullptr;    // MemoryStream::get_Length()
} b;
// P2 绑定缺失清单（缺了只影响持久化，不影响 P1 的解锁/还原）。
std::string g_p2_missing;

// ---------------------------------------------------------------- 基础工具
bool OnGameThread() { return OnUnityGameThread() || kibo::features::OnFrameThread(); }

void SetError(const char* what) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = what != nullptr ? what : "未知错误";
}

void SetError(const std::string& what) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = what;
}

const char* ErrorPtr() {
  static thread_local char buf[1024];
  std::lock_guard<std::mutex> lk(g_mu);
  std::snprintf(buf, sizeof(buf), "%s", g_error.empty() ? "外观/角色解锁未就绪" : g_error.c_str());
  return buf;
}

void* ClassOf(void* obj) {
  return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr;
}

void* FindClassFull(const char* full) { return api::FindClass(full); }

void* FindFn(void* klass, const char* name, int argc) {
  if (klass == nullptr || T().class_get_method_from_name == nullptr) return nullptr;
  return T().class_get_method_from_name(klass, name, argc);
}

void* FindFld(void* klass, const char* name, uintptr_t* off) {
  if (klass == nullptr || T().class_get_field_from_name == nullptr) return nullptr;
  void* f = T().class_get_field_from_name(klass, name);
  if (f == nullptr) return nullptr;
  if (off != nullptr) *off = T().field_get_offset != nullptr ? T().field_get_offset(f) : 0;
  return f;
}

// il2cpp_runtime_invoke：实例方法 self=对象，静态方法 self=nullptr；
// 值类型返回值是装箱对象（object_unbox 取内容），void 方法返回 nullptr。
bool Invoke(void* fn, void* self, void** args, void** out) {
  if (fn == nullptr) {
    SetError("衣装方法缺失（绑定不完整）");
    return false;
  }
  if (T().runtime_invoke == nullptr) {
    SetError("il2cpp_runtime_invoke 不可用");
    return false;
  }
  void* exc = nullptr;
  void* result = T().runtime_invoke(fn, self, args, &exc);
  if (exc != nullptr) {
    SetError("衣装调用抛托管异常（游戏版本/元数据不匹配？）");
    return false;
  }
  if (out != nullptr) *out = result;
  return true;
}

bool ReadI32Box(void* box, int32_t* out) {
  if (box == nullptr || out == nullptr || T().object_unbox == nullptr) return false;
  *out = *reinterpret_cast<int32_t*>(T().object_unbox(box));
  return true;
}

bool ReadField(void* obj, void* field, void** out) {
  if (obj == nullptr || field == nullptr || T().field_get_value == nullptr) return false;
  void* value = nullptr;
  T().field_get_value(obj, field, &value);
  if (value == nullptr) return false;
  if (out != nullptr) *out = value;
  return true;
}

// GC 根：PC 用 ManagedRoot（il2cpp_gchandle_new/free），这里手动配对。
using GhNewFn = void* (*)(void*, int);
using GhFreeFn = void (*)(void*);
GhNewFn GhNew() {
  static GhNewFn fn = reinterpret_cast<GhNewFn>(kibo::api::RawExport("il2cpp_gchandle_new"));
  return fn;
}
GhFreeFn GhFree() {
  static GhFreeFn fn = reinterpret_cast<GhFreeFn>(kibo::api::RawExport("il2cpp_gchandle_free"));
  return fn;
}

struct Root {
  void* obj = nullptr;
  void* handle = nullptr;
  Root() = default;
  explicit Root(void* o) { Reset(o); }
  ~Root() { Reset(nullptr); }
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  void Reset(void* o) {
    if (handle != nullptr && GhFree() != nullptr) GhFree()(handle);
    handle = nullptr;
    obj = o;
    if (o != nullptr && GhNew() != nullptr) handle = GhNew()(o, 0);
  }
  void* Get() const { return obj; }
};

// PC CopyIntegers()：get_Count + CopyTo(int[],int)，上限 65536。
bool CopyInts(void* collection, std::vector<int32_t>* out, const char* what) {
  if (collection == nullptr || out == nullptr) return false;
  void* klass = ClassOf(collection);
  void* count_box = nullptr;
  if (!Invoke(FindFn(klass, "get_Count", 0), collection, nullptr, &count_box)) return false;
  int32_t count = 0;
  if (!ReadI32Box(count_box, &count)) {
    SetError("读取衣装集合长度失败");
    return false;
  }
  if (count < 0 || count > 65536) {
    SetError(std::string(what) + " 数量超出上限");
    return false;
  }
  if (count == 0) {
    out->clear();
    return true;
  }
  void* arr = T().array_new != nullptr && b.i32 != nullptr ? T().array_new(b.i32, static_cast<size_t>(count))
                                                           : nullptr;
  if (arr == nullptr) {
    SetError("分配 Int32[] 失败");
    return false;
  }
  Root arr_root(arr);
  int32_t zero = 0;
  void* args[2] = {arr, &zero};
  if (!Invoke(FindFn(klass, "CopyTo", 2), collection, args, nullptr)) return false;
  const int32_t* data = reinterpret_cast<const int32_t*>(
      reinterpret_cast<uintptr_t>(arr) + kArrayDataOff);
  out->assign(data, data + count);
  return true;
}

// PC Keys()：Dictionary.get_Keys() -> CopyIntegers。
bool DictKeys(void* dict, std::vector<int32_t>* out) {
  void* keys = nullptr;
  if (!Invoke(FindFn(ClassOf(dict), "get_Keys", 0), dict, nullptr, &keys)) return false;
  if (keys == nullptr) {
    SetError("取服装表键集合失败");
    return false;
  }
  Root keys_root(keys);
  return CopyInts(keys, out, "服装表");
}

// PC EncodeIds()：UInt32[] 填 id。差异：不用 Array.SetValue，直接写元素内存。
void* EncodeU32Array(const std::vector<int32_t>& ids) {
  if (T().array_new == nullptr || b.u32 == nullptr || ids.empty()) return nullptr;
  void* arr = T().array_new(b.u32, ids.size());
  if (arr == nullptr) return nullptr;
  uint32_t* dst = reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(arr) + kArrayDataOff);
  for (size_t i = 0; i < ids.size(); ++i) dst[i] = static_cast<uint32_t>(ids[i]);
  return arr;
}

// ---------------------------------------------------------------- 绑定
bool AddMethod(void* klass, const char* name, int argc, void** slot, std::string* missing) {
  void* fn = FindFn(klass, name, argc);
  if (fn == nullptr) {
    missing->append(missing->empty() ? "" : ", ");
    missing->append(name);
    return false;
  }
  *slot = fn;
  return true;
}

bool AddField(void* klass, const char* name, void** slot, uintptr_t* off, std::string* missing) {
  void* f = FindFld(klass, name, off);
  if (f == nullptr) {
    missing->append(missing->empty() ? "" : ", ");
    missing->append(name);
    return false;
  }
  *slot = f;
  return true;
}

bool Bind() {
  if (g_bound) return true;
  if (!OnGameThread()) {
    SetError("衣装绑定需要在游戏线程解析");
    return false;
  }
  std::string missing;
  std::string classes;
  auto want_class = [&](const char* full, void** slot) {
    void* k = FindClassFull(full);
    if (k == nullptr) {
      classes.append(classes.empty() ? "" : ", ");
      classes.append(full);
      return false;
    }
    *slot = k;
    return true;
  };
  void* world = nullptr;
  void* manager = nullptr;
  void* player = nullptr;
  void* avatar_adapter = nullptr;
  void* table = nullptr;
  bool ok = true;
  ok = want_class("Lens.Gameplay.Modules.Azur.AzurWorld", &world) && ok;
  ok = want_class("Azur.Gameplay.PlayerModule.PlayerManager", &manager) && ok;
  ok = want_class("Azur.Gameplay.PlayerModule.MyPlayerData", &player) && ok;
  ok = want_class("Azur.Gameplay.PlayerModule.PlayerUnitAdapter", &avatar_adapter) && ok;
  ok = want_class("Azur.Gameplay.Table.TDClothingItemTable", &table) && ok;
  ok = want_class("Protocal.Cs.SCClothesInfo", &b.sync) && ok;
  ok = want_class("Protocal.Cs.ClothesInfo", &b.clothes) && ok;
  ok = want_class("System.Int32", &b.i32) && ok;
  ok = want_class("System.UInt32", &b.u32) && ok;

  if (world != nullptr) ok = AddMethod(world, "get_playerMgr", 0, &b.manager_get, &missing) && ok;
  if (manager != nullptr) {
    ok = AddMethod(manager, "get_myPlayerData", 0, &b.player_get, &missing) && ok;
    ok = AddMethod(manager, "get_myPlayerUnitAdapter", 0, &b.adapter_get, &missing) && ok;
  }
  if (avatar_adapter != nullptr)
    ok = AddMethod(avatar_adapter, "RefreshFormation", 2, &b.refresh, &missing) && ok;
  if (player != nullptr) {
    ok = AddMethod(player, "SyncClothesInfo", 1, &b.sync_clothes, &missing) && ok;
    ok = AddField(player, "unlockedClothes", &b.unlock_field, &b.unlock_off, &missing) && ok;
  }
  if (table != nullptr) {
    ok = AddMethod(table, "GetInstance", 1, &b.table_get, &missing) && ok;
    ok = AddMethod(table, "get_count", 0, &b.table_count, &missing) && ok;
    ok = AddField(table, "m_DataOffset", &b.toc_offsets, &b.toc_offsets_off, &missing) && ok;
  }
  if (b.sync != nullptr) {
    ok = AddMethod(b.sync, ".ctor", 0, &b.sync_ctor, &missing) && ok;
    ok = AddMethod(b.sync, "set_unlockClothes", 1, &b.set_unlocks, &missing) && ok;
  }

  // ---- P2（可选绑定）：缺任一项只禁用"选中衣装持久化"，P1 的解锁/还原不受影响。
  {
    std::string p2;
    auto want_p2 = [&](const char* full, void** slot) {
      void* k = FindClassFull(full);
      if (k == nullptr) {
        p2.append(p2.empty() ? "" : ", ");
        p2.append(full);
        return false;
      }
      *slot = k;
      return true;
    };
    bool ok2 = true;
    ok2 = want_p2("Azur.Gameplay.PlayerModule.PlayerWardrobeData", &b.avatar) && ok2;
    ok2 = want_p2("ProtoBuf.Serializer.NonGeneric", &b.serializer) && ok2;
    ok2 = want_p2("System.IO.MemoryStream", &b.stream) && ok2;
    if (player != nullptr) ok2 = AddField(player, "avatarData", &b.avatar_field, &b.avatar_off, &p2) && ok2;
    if (b.avatar != nullptr) {
      ok2 = AddField(b.avatar, "sex", &b.sex_field, &b.sex_off, &p2) && ok2;
      ok2 = AddMethod(b.avatar, "PopulateDecorate", 1, &b.populate, &p2) && ok2;
    }
    if (b.clothes != nullptr) ok2 = AddMethod(b.clothes, "set_sex", 1, &b.set_sex, &p2) && ok2;
    if (b.serializer != nullptr) {
      ok2 = AddMethod(b.serializer, "DeepClone", 1, &b.clone_fn, &p2) && ok2;
      ok2 = AddMethod(b.serializer, "Serialize", 2, &b.serialize_fn, &p2) && ok2;
      ok2 = AddMethod(b.serializer, "Deserialize", 2, &b.deserialize_fn, &p2) && ok2;
    }
    if (b.stream != nullptr) {
      ok2 = AddMethod(b.stream, ".ctor", 0, &b.stream_ctor, &p2) && ok2;
      ok2 = AddMethod(b.stream, ".ctor", 1, &b.stream_bytes_ctor, &p2) && ok2;
      ok2 = AddMethod(b.stream, "ToArray", 0, &b.to_array, &p2) && ok2;
      ok2 = AddMethod(b.stream, "get_Length", 0, &b.stream_len, &p2) && ok2;
    }
    void* convert = FindClassFull("System.Convert");
    if (convert == nullptr) {
      p2.append(p2.empty() ? "" : ", ");
      p2.append("System.Convert");
      ok2 = false;
    } else {
      ok2 = AddMethod(convert, "ToBase64String", 1, &b.b64_encode, &p2) && ok2;
      ok2 = AddMethod(convert, "FromBase64String", 1, &b.b64_decode, &p2) && ok2;
    }
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_p2_missing = p2;
    }
    if (!ok2) {
      LogOnce("unlock.wardrobe.p2.bind", "[Kibo/world] 衣装选中持久化不可用（缺 %s）", p2.c_str());
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_missing = !classes.empty() ? (std::string("缺类: ") + classes +
                                    (missing.empty() ? "" : (std::string(" / 缺成员: ") + missing)))
                                 : (missing.empty() ? std::string() : std::string("缺成员: ") + missing);
    if (!ok) g_error = std::string("衣装绑定不完整: ") + g_missing;
  }
  if (!ok) {
    LogOnce("unlock.wardrobe.bind", "[Kibo/world] 本地衣装绑定失败：%s", g_missing.c_str());
    g_bound = false;
    return false;
  }
  g_bound = true;
  LogOnce("unlock.wardrobe.bind.ok", "[Kibo/world] 本地衣装绑定完成（%s）",
          b.clothes != nullptr ? "ClothesInfo OK" : "ClothesInfo 缺");
  // GC 根：il2cpp_gchandle_new/free 是运行时导出（不在 api::Table 里）。取不到时不 root，
  // 只影响极端负载下中间托管对象被回收的概率，明确打一条日志便于排查。
  if (GhNew() == nullptr || GhFree() == nullptr) {
    LogOnce("unlock.wardrobe.nogcroot",
            "[Kibo/world] 本地衣装：缺少 il2cpp_gchandle_new/free，GC 根不可用（高负载下可能丢中间对象）");
  }
  return true;
}

// ---------------------------------------------------------------- 游戏调用
bool EnsurePlayer(Root* out) {
  void* manager = nullptr;
  if (!Invoke(b.manager_get, nullptr, nullptr, &manager) || manager == nullptr) {
    SetError("取不到 PlayerManager（未进大厅/正在加载）");
    return false;
  }
  Root manager_root(manager);
  void* player = nullptr;
  if (!Invoke(b.player_get, manager, nullptr, &player) || player == nullptr) {
    SetError("取不到 MyPlayerData（未进入世界）");
    return false;
  }
  out->Reset(player);
  return true;
}

// PC world_wardrobe.cpp:173 Refresh()：PlayerUnitAdapter.RefreshFormation(null, true)。
// 差异：PC 用 object_get_virtual_method 取真实重写；这里直接调声明类方法（同名同参）。
bool RefreshAdapter() {
  void* manager = nullptr;
  if (!Invoke(b.manager_get, nullptr, nullptr, &manager) || manager == nullptr) return true;  // 大厅无 adapter，PC 同样静默返回
  Root manager_root(manager);
  void* adapter = nullptr;
  if (!Invoke(b.adapter_get, manager, nullptr, &adapter) || adapter == nullptr) return true;
  Root adapter_root(adapter);
  bool force = true;
  void* args[2] = {nullptr, &force};
  if (!Invoke(b.refresh, adapter, args, nullptr)) return false;
  return true;
}

// PC world_wardrobe.cpp:234 Unlock()：读服装表 ID -> SCClothesInfo.set_unlockClothes -> SyncClothesInfo。
bool DoUnlock(void* player) {
  bool async = false;
  void* args[1] = {&async};
  void* table = nullptr;
  if (!Invoke(b.table_get, nullptr, args, &table) || table == nullptr) {
    SetError("取不到服装表 TDClothingItemTable");
    return false;
  }
  Root table_root(table);
  // PC: Call(b.table_count, table) —— 触发表的惰性初始化。
  if (!Invoke(b.table_count, table, nullptr, nullptr)) return false;
  void* offsets = nullptr;
  if (!ReadField(table, b.toc_offsets, &offsets) || offsets == nullptr) {
    SetError("服装表 m_DataOffset 为空（表未构建）");
    return false;
  }
  Root offsets_root(offsets);
  std::vector<int32_t> ids;
  if (!DictKeys(offsets, &ids)) return false;
  ids.erase(std::remove_if(ids.begin(), ids.end(), [](int32_t id) { return id <= 0; }), ids.end());
  if (ids.empty()) {
    SetError("服装表没有有效 ID（客户端表未热更？）");
    return false;
  }
  void* arr = EncodeU32Array(ids);
  if (arr == nullptr) {
    SetError("构造 UInt32[] 失败");
    return false;
  }
  Root arr_root(arr);
  void* sync = T().object_new != nullptr ? T().object_new(b.sync) : nullptr;
  if (sync == nullptr) {
    SetError("分配 SCClothesInfo 失败");
    return false;
  }
  Root sync_root(sync);
  if (!Invoke(b.sync_ctor, sync, nullptr, nullptr)) return false;
  void* unlock_args[1] = {arr};
  if (!Invoke(b.set_unlocks, sync, unlock_args, nullptr)) return false;
  void* sync_args[1] = {sync};
  if (!Invoke(b.sync_clothes, player, sync_args, nullptr)) return false;
  LogAction("world.unlockWardrobe.apply", "[Kibo/world] 本地衣装：解锁 %zu 个服装 ID 并同步",
            ids.size());
  return true;
}

// PC world_wardrobe.cpp:206 Restore()：把 unlockedClothes 还原成快照并刷新。
bool DoRestore() {
  if (!g_snapshot_valid) return true;
  Root player;
  if (!EnsurePlayer(&player)) return false;
  void* set = nullptr;
  if (!ReadField(player.Get(), b.unlock_field, &set) || set == nullptr) {
    SetError("读不到 unlockedClothes");
    return false;
  }
  Root set_root(set);
  if (!Invoke(FindFn(ClassOf(set), "Clear", 0), set, nullptr, nullptr)) return false;
  for (int32_t id : g_saved_unlocked) {
    void* box = T().object_new != nullptr ? T().object_new(b.i32) : nullptr;
    if (box == nullptr) {
      SetError("分配 Int32 箱失败");
      return false;
    }
    if (T().object_unbox != nullptr) *reinterpret_cast<int32_t*>(T().object_unbox(box)) = id;
    void* args[1] = {box};
    // HashSet<int>.Add(int) 返回 bool；装箱返回值不持有（GC 管理）。
    if (!Invoke(FindFn(ClassOf(set), "Add", 1), set, args, nullptr)) return false;
  }
  g_snapshot_valid = false;
  g_saved_unlocked.clear();
  if (!RefreshAdapter()) {
    LogOnce("unlock.wardrobe.refresh.fail", "[Kibo/world] 本地衣装还原后刷新编队失败（已还原数据）");
  }
  LogAction("world.unlockWardrobe.restore", "[Kibo/world] 本地衣装：已还原解锁集合");
  return true;
}

// ---------------------------------------------------------------- P2：选中衣装持久化
// PC world_wardrobe.cpp:250 Serialize()：MemoryStream -> ProtoBuf.Serializer.Serialize
//   -> ToArray -> Convert.ToBase64String；258 Deserialize() 为反向。
// 存档位置：与 rva.rvdb 同目录（<code_cache>/kibo/wardrobe.json），格式：
//   { "schemaVersion": 1, "wardrobe": "<base64>" }  （对应 PC world.cpp:2306-2315 SaveSelections 的 wardrobe 段）
bool ReadI64Box(void* box, int64_t* out) {
  if (box == nullptr || out == nullptr || T().object_unbox == nullptr) return false;
  *out = *reinterpret_cast<int64_t*>(T().object_unbox(box));
  return true;
}

// ClothesInfo 的 System.Type（PC world_wardrobe.cpp:264-266 用 type_get_object(class_get_type(clothes))）。
void* ClassTypeObject(void* klass) {
  using GetTypeFn = void* (*)(void*);
  using TypeObjFn = void* (*)(void*);
  static GetTypeFn get_type =
      reinterpret_cast<GetTypeFn>(kibo::api::RawExport("il2cpp_class_get_type"));
  static TypeObjFn type_obj =
      reinterpret_cast<TypeObjFn>(kibo::api::RawExport("il2cpp_type_get_object"));
  if (get_type == nullptr || type_obj == nullptr || klass == nullptr) return nullptr;
  void* type = get_type(klass);
  return type != nullptr ? type_obj(type) : nullptr;
}

std::string StorePath() {
  const char* loaded = kibo::names::LoadedPath();
  if (loaded == nullptr || *loaded == 0) return std::string();
  std::string p(loaded);
  const size_t cut = p.find_last_of('/');
  if (cut == std::string::npos) return std::string();
  return p.substr(0, cut + 1) + "wardrobe.json";
}

bool ReadWholeFile(const std::string& path, std::string* out) {
  if (path.empty() || out == nullptr) return false;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  char buf[4096];
  out->clear();
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out->append(buf, n);
  std::fclose(f);
  return true;
}

bool WriteWholeFile(const std::string& path, const std::string& text) {
  if (path.empty()) return false;
  FILE* f = std::fopen(path.c_str(), "wb");
  if (f == nullptr) return false;
  const size_t written = std::fwrite(text.data(), 1, text.size(), f);
  std::fclose(f);
  return written == text.size();
}

// PC world_wardrobe.cpp:258-266 Deserialize()
bool DeserializeClothes(const std::string& b64, void** out) {
  if (out != nullptr) *out = nullptr;
  if (!PersistReady()) {
    SetError("衣装反序列化绑定不完整");
    return false;
  }
  void* text = T().string_new != nullptr ? T().string_new(b64.c_str()) : nullptr;
  if (text == nullptr) {
    SetError("创建 base64 托管字符串失败");
    return false;
  }
  Root text_root(text);
  void* bytes = nullptr;
  void* dec_args[1] = {text};
  if (!Invoke(b.b64_decode, nullptr, dec_args, &bytes) || bytes == nullptr) {
    SetError("Base64 解码失败（存档损坏？）");
    return false;
  }
  Root bytes_root(bytes);
  const int32_t array_len =
      *reinterpret_cast<const int32_t*>(reinterpret_cast<uintptr_t>(bytes) + 0x18);
  void* stream = T().object_new != nullptr ? T().object_new(b.stream) : nullptr;
  if (stream == nullptr) {
    SetError("分配 MemoryStream 失败");
    return false;
  }
  Root stream_root(stream);
  void* ctor_args[1] = {bytes};
  if (!Invoke(b.stream_bytes_ctor, stream, ctor_args, nullptr)) return false;
  // 重载自检：.ctor(Byte[]) 与 .ctor(Int32) 都是 1 参，按名解析可能拿错。
  void* len_box = nullptr;
  int64_t stream_len = -1;
  if (Invoke(b.stream_len, stream, nullptr, &len_box) && ReadI64Box(len_box, &stream_len)) {
    if (stream_len != static_cast<int64_t>(array_len)) {
      SetError("MemoryStream(Byte[]) 重载解析错误（长度不符）");
      return false;
    }
  }
  void* type = ClassTypeObject(b.clothes);
  if (type == nullptr) {
    SetError("取 ClothesInfo 的 System.Type 失败");
    return false;
  }
  Root type_root(type);
  void* dargs[2] = {type, stream};
  void* obj = nullptr;
  if (!Invoke(b.deserialize_fn, nullptr, dargs, &obj) || obj == nullptr) {
    SetError("反序列化 ClothesInfo 失败");
    return false;
  }
  if (ClassOf(obj) != b.clothes) {
    SetError("存档对象不是 ClothesInfo（版本/元数据不匹配）");
    return false;
  }
  if (out != nullptr) *out = obj;
  return true;
}

// PC world_wardrobe.cpp:268-286 Apply()：克隆 -> 按当前 avatar.sex 修正 -> PopulateDecorate -> Refresh。
bool ApplyClothes(void* player, void* clothes) {
  if (player == nullptr || clothes == nullptr) {
    SetError("应用衣装：参数为空");
    return false;
  }
  void* avatar = nullptr;
  if (!ReadField(player, b.avatar_field, &avatar) || avatar == nullptr) {
    SetError("读不到 player.avatarData");
    return false;
  }
  Root avatar_root(avatar);
  void* clone = nullptr;
  void* clone_args[1] = {clothes};
  if (!Invoke(b.clone_fn, nullptr, clone_args, &clone) || clone == nullptr) {
    SetError("DeepClone 衣装失败");
    return false;
  }
  if (ClassOf(clone) != b.clothes) {
    SetError("DeepClone 结果不是 ClothesInfo");
    return false;
  }
  Root clone_root(clone);
  int32_t sex = 0;
  if (b.sex_field != nullptr && T().field_get_value != nullptr) {
    T().field_get_value(avatar, b.sex_field, &sex);
  }
  if (sex > 0) {
    uint32_t unsigned_sex = static_cast<uint32_t>(sex);
    void* sex_args[1] = {&unsigned_sex};
    if (!Invoke(b.set_sex, clone, sex_args, nullptr)) return false;
  }
  void* pop_args[1] = {clone};
  if (!Invoke(b.populate, avatar, pop_args, nullptr)) return false;
  if (!RefreshAdapter()) {
    LogOnce("unlock.wardrobe.apply.refresh",
            "[Kibo/world] 应用衣装后刷新编队失败（外观数据已写入）");
  }
  return true;
}

// 读存档（PC world_wardrobe.cpp:556-575 LoadSelections 的文件版）。没有存档返回 false 且不报错。
bool LoadSelectionFromDisk(std::string* b64) {
  if (b64 == nullptr) return false;
  b64->clear();
  const std::string path = StorePath();
  if (path.empty()) return true;  // 无存档目录 = 没有选中
  std::string text;
  if (!ReadWholeFile(path, &text) || text.empty()) return true;  // 文件不存在 = 没有选中
  kibo::json::Value doc;
  std::string err;
  if (!kibo::json::Parse(text, &doc, &err) || !doc.isObject()) {
    SetError("wardrobe.json 不是合法 JSON");
    return false;
  }
  const std::string value = doc.GetStr("wardrobe");
  if (value.empty()) return true;  // 合法但没选中（PC 允许 selection 为空）
  *b64 = value;
  return true;
}

bool SaveSelectionToDisk(const std::string& b64) {
  const std::string path = StorePath();
  if (path.empty()) {
    SetError("取不到存档目录（RVA 表路径未就绪）");
    return false;
  }
  std::string text = "{\"schemaVersion\":1,\"wardrobe\":\"";
  text.append(kibo::json::Escape(b64));
  text.append("\"}\n");
  if (!WriteWholeFile(path, text)) {
    SetError("写 wardrobe.json 失败（目录不可写？）");
    return false;
  }
  return true;
}

}  // namespace

// ---------------------------------------------------------------- 对外接口
// 绑定失败不要永久判死：业务程序集(HybridCLR DHE)加载前查类必然失败，
// 这里每 2 秒重试一次，直到成功（日志仍节流）。
std::atomic<int> g_bind_gen{-1};

bool EnsureBindings() {
  // 事件驱动重试：只有"镜像列表代数"变化（HybridCLR 业务程序集加载完成/热更）才重新绑定。
  // 按时间轮询没意义：AOT 阶段查不到业务类，等多久都一样，必须等程序集真正到位。
  if (!g_bound) {
    const int gen = kibo::api::ImageGeneration();
    if (gen == g_bind_gen.load()) return false;
    g_bind_gen.store(gen);
  }
  if (g_bound) return true;
  if (!api::Ready()) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 8) LOGW("[Kibo/world] 本地衣装：等 il2cpp API 就绪");
    return false;
  }
  if (!OnGameThread()) {
    static std::atomic<int> logged_thr{0};
    if (logged_thr.fetch_add(1) < 4)
      LOGW("[Kibo/world] 本地衣装：绑定必须在游戏线程解析（当前线程不是）");
    return false;
  }
  return Bind();
}

bool Ready() {
  if (!g_bound) return false;
  return api::Ready();
}

const char* Reason() {
  static thread_local char buf[1024];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "本地衣装绑定不完整（%s）", g_missing.c_str());
      return buf;
    }
  }
  if (!api::Ready()) return "il2cpp API 未就绪（等 names/rva 表）";
  if (!g_bound) return "本地衣装绑定尚未解析（需在游戏线程调用一次）";
  return "";
}

bool SetEnabled(bool on, std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "本地衣装必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  if (on) {
    if (g_enabled) return true;
    Root player;
    if (!EnsurePlayer(&player)) {
      if (error != nullptr) *error = ErrorPtr();
      return false;
    }
    // 快照：先记下当前解锁集合，失败也能还原。
    void* set = nullptr;
    if (!ReadField(player.Get(), b.unlock_field, &set) || set == nullptr) {
      if (error != nullptr) *error = "读不到 unlockedClothes（元数据不匹配？）";
      return false;
    }
    Root set_root(set);
    std::vector<int32_t> before;
    if (!CopyInts(set, &before, "已解锁服装")) {
      if (error != nullptr) *error = ErrorPtr();
      return false;
    }
    g_saved_unlocked.swap(before);
    g_snapshot_valid = true;
    if (!DoUnlock(player.Get())) {
      // PC 的失败回滚：还原并清快照（world_wardrobe.cpp:483-487）。
      const char* why = ErrorPtr();
      std::string saved(why);
      DoRestore();
      g_retry_pending = true;
      g_next_retry = NowMs() + 1500;
      if (error != nullptr) *error = saved;
      return false;
    }
    if (!RefreshAdapter())
      LogOnce("unlock.wardrobe.refresh.fail", "[Kibo/world] 本地衣装解锁后刷新编队失败（数据已生效）");
    // PC world_wardrobe.cpp:285 StartCurrent()：有选中存档就反序列化并 Apply；
    // Apply 失败按 PC 的处理回滚并报错（不是静默忽略）。
    {
      std::string sel_error;
      if (!ApplySavedSelection(&sel_error) && !sel_error.empty()) {
        const std::string saved_error = sel_error;
        DoRestore();
        g_retry_pending = true;
        g_next_retry = NowMs() + 1500;
        if (error != nullptr) *error = saved_error;
        return false;
      }
    }
    g_enabled = true;
    g_retry_pending = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_error.clear();
    }
    return true;
  }
  // 关闭：还原
  if (!g_snapshot_valid) {
    g_enabled = false;
    return true;
  }
  if (!DoRestore()) {
    g_retry_pending = true;
    g_next_retry = NowMs() + 1500;
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  g_enabled = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_error.clear();
  }
  return true;
}

bool RestoreNow(std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "还原衣装必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  bool ok = DoRestore();
  // PC world_wardrobe.cpp:595-600 ClearSelections：清掉选中存档（不存在的也算成功）。
  ClearSavedSelection(nullptr);
  g_enabled = false;
  g_retry_pending = !ok;
  if (!ok && error != nullptr) *error = ErrorPtr();
  return ok;
}

bool PersistReady() {
  return b.serializer != nullptr && b.clone_fn != nullptr && b.serialize_fn != nullptr &&
         b.deserialize_fn != nullptr && b.stream != nullptr && b.stream_ctor != nullptr &&
         b.stream_bytes_ctor != nullptr && b.to_array != nullptr && b.b64_encode != nullptr &&
         b.b64_decode != nullptr && b.populate != nullptr && b.avatar_field != nullptr &&
         b.set_sex != nullptr && b.stream_len != nullptr && T().string_new != nullptr;
}

const char* SelectionReason() {
  static thread_local char buf[1024];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_p2_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "衣装选中持久化绑定不完整（缺 %s）", g_p2_missing.c_str());
      return buf;
    }
  }
  if (!PersistReady()) return "衣装选中持久化未就绪（等游戏线程解析绑定）";
  if (StorePath().empty()) return "取不到存档目录（RVA 表路径未就绪）";
  return "";
}

// 供后续导入 UI/工具调用（PC world_wardrobe.cpp:556-575 LoadSelections 的等价入口）。
bool ImportSelection(const char* base64, std::string* error) {
  if (error != nullptr) error->clear();
  if (base64 == nullptr || *base64 == 0) {
    if (error != nullptr) *error = "衣装存档为空";
    return false;
  }
  if (StorePath().empty()) {
    if (error != nullptr) *error = "取不到存档目录（RVA 表路径未就绪）";
    return false;
  }
  if (!SaveSelectionToDisk(base64)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  LogAction("unlock.wardrobe.import", "[Kibo/world] 本地衣装：已写入选中存档（%zu 字节）",
            std::strlen(base64));
  return true;
}

bool ApplySavedSelection(std::string* error) {
  if (error != nullptr) error->clear();
  if (!PersistReady()) return false;  // 没有持久化能力：静默跳过，不影响 P1 的解锁
  std::string b64;
  if (!LoadSelectionFromDisk(&b64)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  if (b64.empty()) return false;  // 没有选中：PC 同样只解锁、不换装
  Root player;
  if (!EnsurePlayer(&player)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  void* clothes = nullptr;
  if (!DeserializeClothes(b64, &clothes)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  Root clothes_root(clothes);
  if (!ApplyClothes(player.Get(), clothes)) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  LogAction("unlock.wardrobe.apply", "[Kibo/world] 本地衣装：已应用存档选中衣装");
  return true;
}

bool ClearSavedSelection(std::string* error) {
  if (error != nullptr) error->clear();
  const std::string path = StorePath();
  if (path.empty()) return true;
  // 文件不存在也算成功（PC ClearSelections 语义）。
  std::remove(path.c_str());
  return true;
}

// PC world.cpp:2578-2585 clearLocalSkins：
//   world_wardrobe::ClearSelections + world_dorm::ClearSelections + RestoreChanges(false/true)
//   + 清 chosen_hero_skins/chosen_pet_skins + RefreshModels。
// 本工程只移植了衣装一半（宿舍 combo/绑定未接）：清选中存档 + 还原解锁集合 + 刷新编队。
// 宿舍半边缺失这一点写进 LogAction，菜单侧本次不做假承诺。
bool ClearLocalSkins(std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "清本地皮肤必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  bool ok = true;
  if (g_snapshot_valid || g_enabled) ok = DoRestore();
  ClearSavedSelection(nullptr);
  g_enabled = false;
  g_retry_pending = !ok;
  if (!ok) {
    if (error != nullptr) *error = ErrorPtr();
    return false;
  }
  LogAction("world.clearLocalSkins",
            "[Kibo/world] clearLocalSkins：衣装侧已清存档并还原（宿舍侧未移植，未改动宿舍数据）");
  return true;
}

void Tick(uint64_t now_ms) {
  if (!g_retry_pending) return;
  if (now_ms < g_next_retry) return;
  g_next_retry = now_ms + 1500;
  if (!EnsureBindings()) return;
  bool ok = true;
  if (g_enabled) {
    Root player;
    ok = EnsurePlayer(&player) && DoUnlock(player.Get()) && RefreshAdapter();
  } else if (g_snapshot_valid) {
    ok = DoRestore();
  }
  if (ok) {
    g_retry_pending = false;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      g_error.clear();
    }
    LogAction("unlock.wardrobe.retry", "[Kibo/world] 本地衣装：重试成功");
  }
}

}  // namespace unlock_wardrobe
}  // namespace world
}  // namespace kibo
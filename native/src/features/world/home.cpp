// 家园自动化（Home）：自动浇水 / 收获 / 补种 / 牧场收取 / 建筑收取 + 一键动作 + 牧场拾取。
// 移植自 Kibo src/features/world.cpp（Garden 段）：
//   Dictionary() / Home() / SeedConfig() / SelectedSeed() / Due() / Farm() /
//   StoredRanchReward() / Ranch() / Collect() / Available() / Reason() / Set() /
//   Action() / Tick() / PickupRanch()
//
// 名字依据（dump.cs @ com.manjuu.promilia，逐条用 tools/rvadb 核对参数个数/静态性/字段偏移）：
//   GameFlow::get_inLoading(0) 静态
//   AzurWorld::get_HomeMgr(0) 静态 -> HomeManager
//   HomeManager::GetHomeStore(0) -> HomeStore；<InteractModule> @0x98；FastPlantForGm(uint)
//   HomeStore::m_builds @0xB8：Dictionary<uint,HomeBuildData>；ranchs @0xA8：
//     Dictionary<uint,HomeRanchData>；<HomeCollectModule> @0x20
//   HomeBuildData::crop @0x48 -> HomeBuildCropData
//   HomeBuildCropData::GetState(0):HomeCropState / GetIsNeedWater(0):bool /
//     Req_Water(bool) / Req_Harvest(OnNetMsgCallback,bool) / Req_Plant(uint,bool,List<uint>)；
//     oldSeedId @0x10 / seedId @0x14 / finishTime @0x40
//   HomeStore::GetBeltItems(HomeShortcutBarType):int[]（HsbtCrop=2）
//   HomeModule_Interact::get_selectSeedItemId(0):uint
//   TDHomeSeedsTable::GetConfigByItemId(int):TDHomeSeeds 静态（值类型返回，runtime_invoke 装箱）
//   TDHomeSeeds::get_id(0):int
//   HomeRanchData::CanReward(0):bool；drops @0x28 / eggs @0x30
//   HomeStore::Req_PickRanchDrop(uint,uint,bool,Action) / ReqRanchStoredRewards(uint,OnNetMsgCallback)
//   HomeStore::QueryCanReceiveAnyRewardInHomeCenter(0):bool / ReqReceiveAllBuildingDataInHomeCenter(Action)
//   HomeStoreModule_HomeCollect::OnHadCanReceiveReward(0):bool / ReqCollectAll(0)
//
// 与 PC 的差异（交付说明里逐项列出）：
//   1. StoreManager 单例在 Android 端无法按名取（get_Instance 在泛型基类 Singleton<T> 上，
//      rvdb 只记录 p_instance 静态字段，而 kibo::api 没有 field_static_get_value /
//      class_get_parent），改用 HomeManager::GetHomeStore() 拿 HomeStore（同一份数据）。
//   2. Dictionary<K,V> 枚举：PC 用 Il2cpp 元数据反射；本 so 的 api::Table 没有
//      object_get_class，但 Il2CppObject 头 0x0 就是 klass 指针（api.hpp 已按此布局读值类型），
//      因此用"对象头取 klass + class_get_method_from_name + runtime_invoke"枚举，
//      与 PC 的 GetEnumerator/MoveNext/get_Current/get_Key/get_Value 契约一致。
//      boxed Enumerator 用托管 System.Runtime.InteropServices.GCHandle.Alloc 加 GC 根
//      （api::Table 只有 gchandle_new、没有 gchandle_free；直接 new 会泄漏），
//      MoveNext/get_Key/get_Value 走 MethodInfo 里的原始函数指针（实例参数=unbox 数据指针，
//      与 PC Il2cpp::Invoke 的约定一致），避免枚举中途 GC 回收未加根的 boxed 对象。
//   3. SelectedSeed 的"背包 Lua 兜底"（PC scripts::home_inventory）未移植：Android 端没有
//      同名 Lua 脚本；顺序保留"已选种子 -> 工具栏种子 -> 田里当前/上一季种子"。
//   4. 不做 PC 的 bindings 懒重试（GetHomeStore 等每个 tick 复查名字即可，MethodSlot 自带 1s 退避）。
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "features/world/common.hpp"
#include "kibo/api.hpp"

namespace kibo {
namespace world {
namespace {

// ---------------------------------------------------------------- 名字绑定
const char* const kLoadingNames[] = {"Azur.Gameplay.Flows.GameFlow::get_inLoading", nullptr};
const char* const kHomeMgrNames[] = {
    "Lens.Gameplay.Modules.Azur.AzurWorld::get_HomeMgr", nullptr};
const char* const kGetHomeStoreNames[] = {"Lens.Gameplay.Home.HomeManager::GetHomeStore", nullptr};
const char* const kCropStateNames[] = {
    "Lens.Gameplay.UI.Home.HomeBuildCropData::GetState", nullptr};
const char* const kNeedWaterNames[] = {
    "Lens.Gameplay.UI.Home.HomeBuildCropData::GetIsNeedWater", nullptr};
const char* const kWaterNames[] = {
    "Lens.Gameplay.UI.Home.HomeBuildCropData::Req_Water", nullptr};
const char* const kHarvestNames[] = {
    "Lens.Gameplay.UI.Home.HomeBuildCropData::Req_Harvest", nullptr};
const char* const kPlantNames[] = {
    "Lens.Gameplay.UI.Home.HomeBuildCropData::Req_Plant", nullptr};
const char* const kBeltItemsNames[] = {"Lens.Gameplay.UI.Home.HomeStore::GetBeltItems", nullptr};
const char* const kFastPlantNames[] = {
    "Lens.Gameplay.Home.HomeManager::FastPlantForGm", nullptr};
const char* const kSelectedSeedNames[] = {
    "Lens.Gameplay.Home.HomeModule_Interact::get_selectSeedItemId", nullptr};
const char* const kSeedConfigNames[] = {
    "Azur.Gameplay.Table.TDHomeSeedsTable::GetConfigByItemId", nullptr};
const char* const kSeedIdNames[] = {"Azur.Gameplay.Table.TDHomeSeeds::get_id", nullptr};
const char* const kRanchRewardNames[] = {
    "Lens.Gameplay.UI.Home.HomeRanchData::CanReward", nullptr};
const char* const kRanchPickNames[] = {
    "Lens.Gameplay.UI.Home.HomeStore::Req_PickRanchDrop", nullptr};
const char* const kRanchCollectNames[] = {
    "Lens.Gameplay.UI.Home.HomeStore::ReqRanchStoredRewards", nullptr};
const char* const kBuildingsReadyNames[] = {
    "Lens.Gameplay.UI.Home.HomeStore::QueryCanReceiveAnyRewardInHomeCenter", nullptr};
const char* const kBuildingsCollectNames[] = {
    "Lens.Gameplay.UI.Home.HomeStore::ReqReceiveAllBuildingDataInHomeCenter", nullptr};
const char* const kCollectionsReadyNames[] = {
    "Lens.Gameplay.UI.Home.HomeStoreModule_HomeCollect::OnHadCanReceiveReward", nullptr};
const char* const kCollectionsCollectNames[] = {
    "Lens.Gameplay.UI.Home.HomeStoreModule_HomeCollect::ReqCollectAll", nullptr};

MethodSlot kLoading{kLoadingNames, 0};
MethodSlot kHomeMgr{kHomeMgrNames, 0};
MethodSlot kGetHomeStore{kGetHomeStoreNames, 0};
MethodSlot kCropState{kCropStateNames, 0};
MethodSlot kNeedWater{kNeedWaterNames, 0};
MethodSlot kWater{kWaterNames, 1};
MethodSlot kHarvest{kHarvestNames, 2};
MethodSlot kPlant{kPlantNames, 3};
MethodSlot kBeltItems{kBeltItemsNames, 1};
MethodSlot kFastPlant{kFastPlantNames, 1};
MethodSlot kSelectedSeed{kSelectedSeedNames, 0};
MethodSlot kSeedConfig{kSeedConfigNames, 1};
MethodSlot kSeedId{kSeedIdNames, 0};
MethodSlot kRanchReward{kRanchRewardNames, 0};
MethodSlot kRanchPick{kRanchPickNames, 4};
MethodSlot kRanchCollect{kRanchCollectNames, 2};
MethodSlot kBuildingsReady{kBuildingsReadyNames, 0};
MethodSlot kBuildingsCollect{kBuildingsCollectNames, 1};
MethodSlot kCollectionsReady{kCollectionsReadyNames, 0};
MethodSlot kCollectionsCollect{kCollectionsCollectNames, 0};

FieldSlot kBuilds{"Lens.Gameplay.UI.Home.HomeStore::m_builds"};
FieldSlot kRanches{"Lens.Gameplay.UI.Home.HomeStore::ranchs"};
FieldSlot kCollectModule{
    "Lens.Gameplay.UI.Home.HomeStore::<HomeCollectModule>k__BackingField"};
FieldSlot kCrop{"Lens.Gameplay.UI.Home.HomeBuildData::crop"};
FieldSlot kOldSeed{"Lens.Gameplay.UI.Home.HomeBuildCropData::oldSeedId"};
FieldSlot kCurrentSeed{"Lens.Gameplay.UI.Home.HomeBuildCropData::seedId"};
FieldSlot kCropFinish{"Lens.Gameplay.UI.Home.HomeBuildCropData::finishTime"};
FieldSlot kRanchDrops{"Lens.Gameplay.UI.Home.HomeRanchData::drops"};
FieldSlot kRanchEggs{"Lens.Gameplay.UI.Home.HomeRanchData::eggs"};
FieldSlot kInteractModule{
    "Lens.Gameplay.Home.HomeManager::<InteractModule>k__BackingField"};

// HomeCropState（dump.cs）：NONE=0 / SEED=1 / GROW1=2 / GROW2=3 / HARVEST=4
constexpr int32_t kCropHarvest = 4;
// HomeShortcutBarType（dump.cs）：HsbtBuild=1 / HsbtCrop=2（PC SelectedSeed 用 2）
constexpr int32_t kBeltCrop = 2;
// 每个目标最短间隔（PC 同值，避免重复提交同一请求）
constexpr uint64_t kFarmDueMs = 5000;
constexpr uint64_t kPlantDueMs = 6000;
constexpr uint64_t kRanchDueMs = 6000;
constexpr uint64_t kDropDueMs = 5000;
constexpr uint64_t kBuildingsDueMs = 8000;
constexpr uint64_t kCollectDueMs = 8000;
constexpr unsigned kDictMaxEntries = 4096;

struct State {
  bool water = false;
  bool harvest = false;
  bool replant = false;
  bool ranch = false;
  bool collect = false;
  uint64_t next_tick = 0;
  std::string last_error;
  std::unordered_map<uint32_t, uint64_t> water_due;
  std::unordered_map<uint32_t, uint64_t> harvest_due;
  std::unordered_map<uint32_t, uint64_t> plant_due;
  std::unordered_map<uint32_t, uint64_t> ranch_due;
  std::unordered_map<uint64_t, uint64_t> drop_due;
  uint64_t next_buildings = 0;
  uint64_t next_collect = 0;
} g;

// ---------------------------------------------------------------- 对象类反射
// Il2CppObject 头（arm64）：klass @0x0 / monitor @0x8；api.hpp 已按这个布局读值类型。
void* ObjectClass(void* obj) {
  return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr;
}

void* ClassMethod(void* klass, const char* name, int argc) {
  if (klass == nullptr || name == nullptr) return nullptr;
  api::Table& t = api::Get();
  if (t.class_get_method_from_name != nullptr) {
    void* mi = t.class_get_method_from_name(klass, name, argc);
    if (mi != nullptr) return mi;
  }
  // argc 可能与运行时签名不一致：退化为同名扫描（与 names 层 FindMethod 同策略）。
  if (t.class_get_methods != nullptr && t.method_get_name != nullptr) {
    void* iter = nullptr;
    while (void* cand = t.class_get_methods(klass, &iter)) {
      const char* nm = t.method_get_name(cand);
      if (nm != nullptr && std::strcmp(nm, name) == 0) return cand;
    }
  }
  return nullptr;
}

bool RuntimeReady() {
  api::Table& t = api::Get();
  return api::Ready() && t.runtime_invoke != nullptr && t.object_unbox != nullptr &&
         t.class_get_method_from_name != nullptr;
}

// 调用 runtime_invoke；返回 Il2CppObject*（值类型返回是装箱对象），异常/失败返回 nullptr。
void* InvokeBoxed(void* mi, void* self, void** args) {
  if (mi == nullptr || api::Get().runtime_invoke == nullptr) return nullptr;
  void* exc = nullptr;
  void* ret = api::Get().runtime_invoke(mi, self, args, &exc);
  if (exc != nullptr || ret == nullptr) return nullptr;
  return ret;
}

bool UnboxBool(void* boxed, bool* out) {
  if (boxed == nullptr || out == nullptr) return false;
  void* raw = api::Get().object_unbox(boxed);
  if (raw == nullptr) return false;
  *out = *reinterpret_cast<uint8_t*>(raw) != 0;
  return true;
}

bool UnboxI32(void* boxed, int32_t* out) {
  if (boxed == nullptr || out == nullptr) return false;
  void* raw = api::Get().object_unbox(boxed);
  if (raw == nullptr) return false;
  std::memcpy(out, raw, sizeof(int32_t));
  return true;
}

bool UnboxU32(void* boxed, uint32_t* out) {
  if (boxed == nullptr || out == nullptr) return false;
  void* raw = api::Get().object_unbox(boxed);
  if (raw == nullptr) return false;
  std::memcpy(out, raw, sizeof(uint32_t));
  return true;
}

// ---------------------------------------------------------------- GC 根（boxed 枚举器）
// kibo::api 的 Table 只有 gchandle_new、没有 gchandle_free，直接 new 每轮都会泄漏句柄。
// 这里用托管 System.Runtime.InteropServices.GCHandle.Alloc/Free 自洽地加根/释放：
//   Alloc(object) 返回 GCHandle 值类型（装箱）-> unbox 取句柄整数；
//   Free() 是值类型实例方法，self 传"句柄整数"所在的本地缓冲即可（arm64 GCHandle 就是
//   一个位于偏移 0 的 IntPtr/int，两种布局下写 8 字节都安全）。
// 拿不到 GCHandle 元数据时退回 il2cpp_gchandle_new（无法释放，只记一次日志，保证不崩）。
struct GchBindings {
  void* alloc_mi = nullptr;
  void* free_mi = nullptr;
  bool tried = false;
};

GchBindings& Gch() {
  static GchBindings b;
  if (b.alloc_mi != nullptr && b.free_mi != nullptr) return b;
  if (!api::Ready()) return b;
  void* klass = api::FindClass("System.Runtime.InteropServices.GCHandle");
  if (klass == nullptr) return b;
  api::Table& t = api::Get();
  if (t.class_get_method_from_name == nullptr) return b;
  b.alloc_mi = t.class_get_method_from_name(klass, "Alloc", 1);
  b.free_mi = t.class_get_method_from_name(klass, "Free", 0);
  return b;
}

bool GchAlloc(void* obj, uintptr_t* out_handle) {
  if (obj == nullptr || out_handle == nullptr) return false;
  GchBindings& b = Gch();
  api::Table& t = api::Get();
  if (b.alloc_mi != nullptr && t.runtime_invoke != nullptr && t.object_unbox != nullptr) {
    void* args[1] = {&obj};
    void* exc = nullptr;
    void* box = t.runtime_invoke(b.alloc_mi, nullptr, args, &exc);
    if (exc == nullptr && box != nullptr) {
      void* data = t.object_unbox(box);
      if (data != nullptr) {
        uintptr_t handle = 0;
        std::memcpy(&handle, data, sizeof(handle));  // IntPtr(8) / int(4) 均在偏移 0
        if (handle != 0) {
          *out_handle = handle;
          return true;
        }
      }
    }
  }
  // 兜底：直接 gchandle_new（没有 free；每次枚举泄漏 1 个句柄，记一次日志）。
  if (t.gchandle_new != nullptr) {
    const uint32_t handle = t.gchandle_new(obj, false);
    if (handle != 0) {
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 3) {
        LOGW("[Kibo] home: GCHandle.Alloc 不可用，退回 gchandle_new（句柄不释放）");
      }
      *out_handle = handle;
      return true;
    }
  }
  return false;
}

void GchFree(uintptr_t handle) {
  if (handle == 0) return;
  GchBindings& b = Gch();
  api::Table& t = api::Get();
  if (b.free_mi == nullptr || t.runtime_invoke == nullptr) return;
  uintptr_t storage[2] = {handle, 0};  // GCHandle 值类型数据：偏移 0 = 句柄
  void* exc = nullptr;
  t.runtime_invoke(b.free_mi, storage, nullptr, &exc);
}

// MethodInfo -> 函数指针（IL2CPP MethodInfo 首字段是 methodPointer；个别布局在 +8）。
// 原始调用只用于"不分配托管内存"的枚举器方法，避免 GC 在枚举中途回收 boxed 对象。
void* MethodPointer(void* mi) {
  if (mi == nullptr) return nullptr;
  void* p = *reinterpret_cast<void**>(mi);
  if (p != nullptr && api::IsExecutablePointer(p)) return p;
  p = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mi) + 8);
  if (p != nullptr && api::IsExecutablePointer(p)) return p;
  return nullptr;
}

// Dictionary<K,V> 枚举器（PC Dictionary() 的等价物）：
//   GetEnumerator -> boxed Enumerator（用 GCHandle 加根）；MoveNext / get_Current 走
//   原始函数指针（无托管分配）；get_Current 的 KeyValuePair 值类型装箱后立即 unbox，
//   再原始调用 get_Key/get_Value（无托管分配）。托管异常不逃逸。
class DictEnum {
 public:
  DictEnum() = default;
  DictEnum(const DictEnum&) = delete;
  DictEnum& operator=(const DictEnum&) = delete;
  ~DictEnum() { Dispose(); }

  bool Begin(void* dictionary) {
    if (!RuntimeReady() || dictionary == nullptr) return false;
    dict_klass_ = ObjectClass(dictionary);
    if (dict_klass_ == nullptr) return false;
    void* get_enum = ClassMethod(dict_klass_, "GetEnumerator", 0);
    if (get_enum == nullptr) return false;
    enumerator_ = InvokeBoxed(get_enum, dictionary, nullptr);
    if (enumerator_ == nullptr) return false;
    enumerator_data_ = api::Get().object_unbox(enumerator_);
    if (enumerator_data_ == nullptr) return false;
    if (!GchAlloc(enumerator_, &root_handle_)) {
      enumerator_ = nullptr;
      return false;
    }
    enum_klass_ = ObjectClass(enumerator_);
    if (enum_klass_ == nullptr) return false;
    move_mi_ = ClassMethod(enum_klass_, "MoveNext", 0);
    current_mi_ = ClassMethod(enum_klass_, "get_Current", 0);
    move_fn_ = MethodPointer(move_mi_);
    if (move_fn_ == nullptr || current_mi_ == nullptr) return false;
    return true;
  }

  // 推进到下一项；返回 false 表示结束或异常（同时把 key/value 取出来缓存）。
  bool Next() {
    if (move_fn_ == nullptr || entries_ >= kDictMaxEntries) return false;
    using MoveFn = bool (*)(void*, void*);
    bool ok = false;
    try {
      ok = reinterpret_cast<MoveFn>(move_fn_)(enumerator_data_, move_mi_);
    } catch (...) {
      return false;
    }
    if (!ok) return false;
    ++entries_;
    // get_Current 返回值类型 KeyValuePair -> runtime_invoke 装箱；取到后立刻 unbox 并
    // 原始调用 get_Key/get_Value（这几步都不分配托管内存）。
    pair_ = InvokeBoxed(current_mi_, enumerator_data_, nullptr);
    if (pair_ == nullptr) return false;
    pair_data_ = api::Get().object_unbox(pair_);
    if (pair_data_ == nullptr) return false;
    pair_klass_ = ObjectClass(pair_);
    if (pair_klass_ == nullptr) return false;
    if (key_fn_ == nullptr) {
      key_mi_ = ClassMethod(pair_klass_, "get_Key", 0);
      value_mi_ = ClassMethod(pair_klass_, "get_Value", 0);
      key_fn_ = MethodPointer(key_mi_);
      value_fn_ = MethodPointer(value_mi_);
    }
    if (key_fn_ == nullptr || value_fn_ == nullptr || key_mi_ == nullptr ||
        value_mi_ == nullptr) {
      return false;
    }
    using KeyFn = uint32_t (*)(void*, void*);
    using ValueFn = void* (*)(void*, void*);
    try {
      key_ = reinterpret_cast<KeyFn>(key_fn_)(pair_data_, key_mi_);
      value_ = reinterpret_cast<ValueFn>(value_fn_)(pair_data_, value_mi_);
    } catch (...) {
      return false;
    }
    return true;
  }

  // 仅用于 Dictionary<uint, V>：本项 key。
  bool KeyU32(uint32_t* out) {
    if (out == nullptr || pair_klass_ == nullptr) return false;
    *out = key_;
    return true;
  }

  // 本项 value（引用类型对象指针）。
  void* Value() { return pair_klass_ != nullptr ? value_ : nullptr; }

  void Dispose() {
    if (root_handle_ != 0) {
      GchFree(root_handle_);
      root_handle_ = 0;
    }
    enumerator_ = nullptr;
    enumerator_data_ = nullptr;
    pair_ = nullptr;
    pair_data_ = nullptr;
    enum_klass_ = nullptr;
    dict_klass_ = nullptr;
    pair_klass_ = nullptr;
    move_fn_ = nullptr;
    move_mi_ = nullptr;
    current_mi_ = nullptr;
    key_fn_ = nullptr;
    key_mi_ = nullptr;
    value_fn_ = nullptr;
    value_mi_ = nullptr;
    entries_ = 0;
  }

 private:
  void* dict_klass_ = nullptr;
  void* enum_klass_ = nullptr;
  void* enumerator_ = nullptr;       // boxed Enumerator（被 GCHandle 根住）
  void* enumerator_data_ = nullptr;  // unbox 后的数据指针
  void* pair_ = nullptr;             // boxed KeyValuePair（用完即弃）
  void* pair_data_ = nullptr;
  void* pair_klass_ = nullptr;
  void* move_fn_ = nullptr;
  void* move_mi_ = nullptr;
  void* current_mi_ = nullptr;
  void* key_fn_ = nullptr;
  void* key_mi_ = nullptr;
  void* value_fn_ = nullptr;
  void* value_mi_ = nullptr;
  uintptr_t root_handle_ = 0;
  uint32_t key_ = 0;
  void* value_ = nullptr;
  unsigned entries_ = 0;
};
// Dictionary<K,V>.get_Count（PC Dictionary() 的 count 上界校验）。
bool DictCount(void* dictionary, uint32_t* out) {
  if (dictionary == nullptr || out == nullptr) return false;
  void* klass = ObjectClass(dictionary);
  void* mi = ClassMethod(klass, "get_Count", 0);
  if (mi == nullptr) return false;
  int32_t count = 0;
  if (!UnboxI32(InvokeBoxed(mi, dictionary, nullptr), &count)) return false;
  *out = static_cast<uint32_t>(count);
  return true;
}

// int[] 读取（HomeStore::GetBeltItems 返回值）：IL2CPP arm64 数组布局同 common.cpp 的
// List<T>._items：max_length @0x18，元素数据 @0x20。
bool ReadIntArray(void* array, int* out_length, const int32_t** out_data) {
  if (array == nullptr || out_length == nullptr || out_data == nullptr) return false;
  const uintptr_t base = reinterpret_cast<uintptr_t>(array);
  const uint32_t length = *reinterpret_cast<uint32_t*>(base + 0x18);
  if (length > 256) return false;
  *out_length = static_cast<int>(length);
  *out_data = reinterpret_cast<const int32_t*>(base + 0x20);
  return true;
}


// ---------------------------------------------------------------- 依赖判定（PC Available/Reason）
bool Loading() {
  if (void* fn = kLoading.Get()) return CallStatic<bool>(fn);
  return false;
}

bool StoreReady() { return kHomeMgr.Ok() && kGetHomeStore.Ok(); }
bool CropsReady() {
  return StoreReady() && kBuilds.Get(nullptr) && kCrop.Get(nullptr) && kCropState.Ok();
}

// PC Available(key) 的家园部分。
bool HomeAvailable(const char* key) {
  if (!StoreReady()) return false;
  if (std::strcmp(key, "pickupRanch") == 0) {
    return kRanches.Get(nullptr) && kRanchReward.Ok() && kRanchCollect.Ok();
  }
  if (std::strcmp(key, "homeAutoWater") == 0) {
    return CropsReady() && kNeedWater.Ok() && kWater.Ok();
  }
  if (std::strcmp(key, "homeAutoHarvest") == 0) return CropsReady() && kHarvest.Ok();
  if (std::strcmp(key, "homeAutoReplant") == 0) {
    return CropsReady() && kPlant.Ok() && kSeedConfig.Ok() && kSeedId.Ok() &&
           (kBeltItems.Ok() ||
            (kHomeMgr.Ok() && kInteractModule.Get(nullptr) && kSelectedSeed.Ok()));
  }
  if (std::strcmp(key, "homeAutoRanch") == 0) {
    return kRanches.Get(nullptr) && kRanchReward.Ok() && kRanchCollect.Ok() &&
           kRanchDrops.Get(nullptr) && kRanchEggs.Get(nullptr) && kRanchPick.Ok();
  }
  if (std::strcmp(key, "homeAutoCollect") == 0 || std::strcmp(key, "homeCollectNow") == 0) {
    return kCollectModule.Get(nullptr) && kBuildingsReady.Ok() && kBuildingsCollect.Ok() &&
           kCollectionsReady.Ok() && kCollectionsCollect.Ok();
  }
  if (std::strcmp(key, "homeFarmNow") == 0) {
    return HomeAvailable("homeAutoWater") && HomeAvailable("homeAutoHarvest") &&
           HomeAvailable("homeAutoReplant");
  }
  return false;
}

const char* HomeReason(const char* key) {
  static thread_local char buf[320];
  if (!game::Ready()) return "RVA 名字表未就绪（等 native/src/names）";
  if (!StoreReady()) {
    if (!kHomeMgr.Ok()) return MissingMethodReason(kHomeMgr);
    return MissingMethodReason(kGetHomeStore);
  }
  if (HomeAvailable(key)) {
    if (!g.last_error.empty()) return g.last_error.c_str();
    return "";
  }
  if (std::strcmp(key, "homeAutoWater") == 0) {
    if (!CropsReady()) {
      if (!kBuilds.Get(nullptr)) return MissingFieldReason(kBuilds);
      if (!kCrop.Get(nullptr)) return MissingFieldReason(kCrop);
      return MissingMethodReason(kCropState);
    }
    if (!kNeedWater.Ok()) return MissingMethodReason(kNeedWater);
    return MissingMethodReason(kWater);
  }
  if (std::strcmp(key, "homeAutoHarvest") == 0) {
    if (!CropsReady()) return "HomeBuildCropData 元数据未就绪";
    return MissingMethodReason(kHarvest);
  }
  if (std::strcmp(key, "homeAutoReplant") == 0) {
    if (!CropsReady()) return "HomeBuildCropData 元数据未就绪";
    if (!kPlant.Ok()) return MissingMethodReason(kPlant);
    if (!kSeedConfig.Ok()) return MissingMethodReason(kSeedConfig);
    return MissingMethodReason(kBeltItems);
  }
  if (std::strcmp(key, "homeAutoRanch") == 0) {
    if (!kRanches.Get(nullptr)) return MissingFieldReason(kRanches);
    if (!kRanchReward.Ok()) return MissingMethodReason(kRanchReward);
    if (!kRanchCollect.Ok()) return MissingMethodReason(kRanchCollect);
    if (!kRanchPick.Ok()) return MissingMethodReason(kRanchPick);
    return MissingFieldReason(kRanchDrops);
  }
  if (std::strcmp(key, "homeAutoCollect") == 0 || std::strcmp(key, "homeCollectNow") == 0) {
    if (!kCollectModule.Get(nullptr)) return MissingFieldReason(kCollectModule);
    if (!kBuildingsReady.Ok()) return MissingMethodReason(kBuildingsReady);
    if (!kBuildingsCollect.Ok()) return MissingMethodReason(kBuildingsCollect);
    if (!kCollectionsReady.Ok()) return MissingMethodReason(kCollectionsReady);
    return MissingMethodReason(kCollectionsCollect);
  }
  std::snprintf(buf, sizeof(buf), "家园控件不可用：%s", key != nullptr ? key : "?");
  return buf;
}

// ---------------------------------------------------------------- 家园对象
// PC Home()：加载中不请求；StoreManager->HomeStore。本移植用 HomeManager::GetHomeStore。
void* HomeStore(std::string* error) {
  if (Loading()) {
    if (error != nullptr) *error = "游戏加载中，家园请求暂缓";
    return nullptr;
  }
  void* mgr_fn = kHomeMgr.Get();
  if (mgr_fn == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kHomeMgr);
    return nullptr;
  }
  void* manager = CallStatic<void*>(mgr_fn);
  if (manager == nullptr) {
    if (error != nullptr) *error = "HomeManager 未激活（不在家园/未进游戏）";
    return nullptr;
  }
  void* get_store = kGetHomeStore.Get();
  if (get_store == nullptr) {
    if (error != nullptr) *error = MissingMethodReason(kGetHomeStore);
    return nullptr;
  }
  void* store = Call<void*>(get_store, manager);
  if (store == nullptr && error != nullptr) *error = "HomeStore 未激活";
  return store;
}

// PC SeedConfig()：itemId -> TDHomeSeeds.id（值类型返回，runtime_invoke 装箱后 unbox 取 id）。
uint32_t SeedConfig(uint32_t item, std::string* error) {
  if (item == 0) return 0;
  void* seed_id_fn = kSeedId.Get();
  if (seed_id_fn == nullptr) return 0;
  void* mi = game::MethodInfo("Azur.Gameplay.Table.TDHomeSeedsTable::GetConfigByItemId", 1);
  if (mi == nullptr) {
    if (error != nullptr) *error = "TDHomeSeedsTable::GetConfigByItemId 不可用";
    return 0;
  }
  int32_t arg_item = static_cast<int32_t>(item);
  void* args[1] = {&arg_item};
  void* boxed = InvokeBoxed(mi, nullptr, args);
  if (boxed == nullptr) return 0;
  void* config = api::Get().object_unbox(boxed);
  if (config == nullptr) return 0;
  const int32_t seed = Call<int32_t>(seed_id_fn, config);
  if (seed <= 0 && error != nullptr) {
    *error = "种子配置 id 不可用（GetConfigByItemId -> get_id 失败）";
  }
  return static_cast<uint32_t>(seed);
}

// PC SelectedSeed()：已选种子 -> 工具栏种子 -> 田里 current/oldSeedId（Lua 兜底未移植）。
uint32_t SelectedSeed(void* store) {
  // 1) HomeManager.InteractModule.selectSeedItemId（玩家当前选中的种子道具）。
  if (void* mgr_fn = kHomeMgr.Get()) {
    if (void* manager = CallStatic<void*>(mgr_fn)) {
      if (void* interact = ReadObj(manager, kInteractModule)) {
        if (void* select_fn = kSelectedSeed.Get()) {
          const int32_t item = Call<int32_t>(select_fn, interact);
          if (item > 0) {
            const uint32_t seed = SeedConfig(static_cast<uint32_t>(item), nullptr);
            if (seed > 0) return seed;
          }
        }
      }
    }
  }
  // 2) 工具栏（PC 0x180067650 -> 0x18006A2C0 的兜底）。
  if (store != nullptr) {
    if (void* belt_fn = kBeltItems.Get()) {
      void* items = Call<void*>(belt_fn, store, kBeltCrop);
      int length = 0;
      const int32_t* data = nullptr;
      if (ReadIntArray(items, &length, &data)) {
        for (int i = 0; i < length; ++i) {
          const int32_t item = data[i];
          if (item <= 0) continue;
          const uint32_t seed = SeedConfig(static_cast<uint32_t>(item), nullptr);
          if (seed > 0) return seed;
        }
      }
    }
  }
  return 0;
}

bool Due(std::unordered_map<uint32_t, uint64_t>& deadlines, uint32_t id, uint64_t now) {
  auto it = deadlines.find(id);
  return it == deadlines.end() || now >= it->second;
}


// PC Farm()：遍历 m_builds，按 收获(4) > 浇水(1..3 且需水) > 补种(0) 的优先级各做一次。
bool Farm(void* store, uint64_t now, bool water, bool harvest, bool replant, unsigned limit,
          std::string* error) {
  void* dict = ReadObj(store, kBuilds);
  if (dict == nullptr) {
    if (error != nullptr) *error = "家园建筑字典不可用（m_builds 为空）";
    return false;
  }
  unsigned sent = 0;
  uint32_t seed = 0;
  bool seed_loaded = false;
  DictEnum it;
  if (!it.Begin(dict)) {
    if (error != nullptr) *error = "家园建筑字典枚举器不可用";
    return false;
  }
  while (sent < limit && it.Next()) {
    uint32_t build_id = 0;
    if (!it.KeyU32(&build_id)) continue;
    void* build = it.Value();
    if (build == nullptr) continue;
    void* crop = ReadObj(build, kCrop);
    if (crop == nullptr) continue;
    void* state_fn = kCropState.Get();
    if (state_fn == nullptr) {
      if (error != nullptr) *error = MissingMethodReason(kCropState);
      return false;
    }
    const int32_t state = Call<int32_t>(state_fn, crop);
    bool quiet = false;
    if (harvest && state == kCropHarvest && Due(g.harvest_due, build_id, now)) {
      if (void* fn = kHarvest.Get()) {
        // Req_Harvest(OnNetMsgCallback, bool)：world::Call 按值传参（不是 PC 的 void**）。
        g.harvest_due[build_id] = now + kFarmDueMs;
        Call<void>(fn, crop, static_cast<void*>(nullptr), quiet);
        ++sent;
      }
    } else if (water && state >= 1 && state <= 3 && Due(g.water_due, build_id, now)) {
      void* need_fn = kNeedWater.Get();
      void* water_fn = kWater.Get();
      if (need_fn != nullptr && water_fn != nullptr && Call<bool>(need_fn, crop)) {
        // Req_Water(bool)
        g.water_due[build_id] = now + kFarmDueMs;
        Call<void>(water_fn, crop, quiet);
        ++sent;
      }
    } else if (replant && state == 0 && Due(g.plant_due, build_id, now)) {
      if (!seed_loaded) {
        seed = SelectedSeed(store);
        seed_loaded = true;
      }
      if (seed == 0) {
        // PC 0x180063C70：田里第一株 current/oldSeedId 兜底。
        DictEnum scan;
        if (scan.Begin(dict)) {
          while (scan.Next()) {
            void* other = scan.Value();
            if (other == nullptr) continue;
            void* other_crop = ReadObj(other, kCrop);
            if (other_crop == nullptr) continue;
            uintptr_t off = 0;
            if (kCurrentSeed.Get(&off)) {
              seed = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(other_crop) + off);
            }
            if (seed == 0 && kOldSeed.Get(&off)) {
              seed = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(other_crop) + off);
            }
            if (seed != 0) break;
          }
        }
      }
      if (seed == 0) continue;
      g.plant_due[build_id] = now + kPlantDueMs;
      // PC 用 managed Invoke 调 Req_Plant；失败（托管异常）时 FastPlantForGm 兜底。
      // 本 so 的 Call() 会吞掉托管异常，所以这里直接走 runtime_invoke 才能看到 exc。
      void* mi = game::MethodInfo("Lens.Gameplay.UI.Home.HomeBuildCropData::Req_Plant", 3);
      void* args[3] = {&seed, &quiet, nullptr};
      void* exc = nullptr;
      if (mi != nullptr && api::Get().runtime_invoke != nullptr) {
        api::Get().runtime_invoke(mi, crop, args, &exc);
      } else {
        exc = reinterpret_cast<void*>(1);  // 无法走 managed Invoke：直接走 FastPlantForGm 兜底
      }
      ++sent;
      if (exc != nullptr) {
        if (void* mgr_fn = kHomeMgr.Get()) {
          if (void* manager = CallStatic<void*>(mgr_fn)) {
            if (void* fast = kFastPlant.Get()) {
              Call<void>(fast, manager, seed);  // FastPlantForGm(uint)
            }
          }
        }
      }
    }
  }
  return true;
}

// PC StoredRanchReward()：牧场已存奖励。
bool StoredRanchReward(void* store, void* ranch, uint32_t id, uint64_t now, unsigned* sent) {
  void* ready_fn = kRanchReward.Get();
  void* collect_fn = kRanchCollect.Get();
  if (ready_fn == nullptr || collect_fn == nullptr) return false;
  if (!Due(g.ranch_due, id, now)) return true;
  if (!Call<bool>(ready_fn, ranch)) return true;
  // ReqRanchStoredRewards(uint, OnNetMsgCallback)
  g.ranch_due[id] = now + kRanchDueMs;
  Call<void>(collect_fn, store, id, static_cast<void*>(nullptr));
  ++(*sent);
  return true;
}

// PC Ranch()：每个牧场先领存仓奖励，再分别领 drops(false) / eggs(true)。
bool Ranch(void* store, uint64_t now, unsigned limit, std::string* error) {
  void* ranches = ReadObj(store, kRanches);
  if (ranches == nullptr) {
    if (error != nullptr) *error = "牧场字典不可用（ranchs 为空）";
    return false;
  }
  unsigned sent = 0;
  DictEnum it;
  if (!it.Begin(ranches)) {
    if (error != nullptr) *error = "牧场字典枚举器不可用";
    return false;
  }
  while (sent < limit && it.Next()) {
    uint32_t ranch_id = 0;
    if (!it.KeyU32(&ranch_id)) continue;
    void* ranch = it.Value();
    if (ranch == nullptr) continue;
    if (!StoredRanchReward(store, ranch, ranch_id, now, &sent)) {
      if (error != nullptr) *error = "牧场奖励名字未就绪";
      return false;
    }
    for (bool egg : {false, true}) {
      if (sent >= limit) break;
      void* dictionary = ReadObj(ranch, egg ? kRanchEggs : kRanchDrops);
      if (dictionary == nullptr) continue;
      DictEnum drops;
      if (!drops.Begin(dictionary)) {
        if (error != nullptr) *error = "牧场掉落字典枚举器不可用";
        return false;
      }
      while (sent < limit && drops.Next()) {
        uint32_t drop_id = 0;
        if (!drops.KeyU32(&drop_id)) continue;
        if (drops.Value() == nullptr) continue;
        const uint64_t identity = (static_cast<uint64_t>(ranch_id) << 32) | drop_id;
        auto deadline = g.drop_due.find(identity);
        if (deadline != g.drop_due.end() && now < deadline->second) continue;
        if (void* pick_fn = kRanchPick.Get()) {
          // Req_PickRanchDrop(uint ranchId, uint dropId, bool isEgg, Action callback)
          g.drop_due[identity] = now + kDropDueMs;
          Call<void>(pick_fn, store, ranch_id, drop_id, egg, static_cast<void*>(nullptr));
          ++sent;
        }
      }
    }
  }
  return true;
}

// PC Collect()：建筑中心可收取 -> 建筑一键收取；家园收集模块可收取 -> 一键收取。
bool Collect(void* store, uint64_t now, bool force, std::string* error) {
  (void)error;
  void* ready_fn = kBuildingsReady.Get();
  void* collect_fn = kBuildingsCollect.Get();
  if ((force || now >= g.next_buildings) && ready_fn != nullptr && collect_fn != nullptr &&
      Call<bool>(ready_fn, store)) {
    g.next_buildings = now + kBuildingsDueMs;
    Call<void>(collect_fn, store, static_cast<void*>(nullptr));  // Action 回调传 null
  }
  void* module = ReadObj(store, kCollectModule);
  void* coll_ready = kCollectionsReady.Get();
  void* coll_collect = kCollectionsCollect.Get();
  if (module != nullptr && (force || now >= g.next_collect) && coll_ready != nullptr &&
      coll_collect != nullptr && Call<bool>(coll_ready, module)) {
    g.next_collect = now + kCollectDueMs;
    Call<void>(coll_collect, module);
  }
  return true;
}


// ---------------------------------------------------------------- 模块接口
bool Owns(const char* id) {
  static const char* const kIds[] = {"world.homeAutoWater", "world.homeAutoHarvest",
                                     "world.homeAutoReplant", "world.homeAutoRanch",
                                     "world.homeAutoCollect", "world.homeCollectNow",
                                     "world.homeFarmNow", nullptr};
  for (const char* const* p = kIds; *p != nullptr; ++p) {
    if (std::strcmp(id, *p) == 0) return true;
  }
  return false;
}

const char* KeyOf(const char* id) {
  if (id == nullptr) return "";
  const char* dot = std::strrchr(id, '.');
  return dot != nullptr ? dot + 1 : id;
}

void Tick(uint64_t now_ms) {
  if (!(g.water || g.harvest || g.replant || g.ranch || g.collect)) {
    g.next_tick = 0;
    return;
  }
  if (now_ms < g.next_tick) return;
  g.next_tick = now_ms + 400;  // PC：400ms 一轮，单轮各动作有独立限额
  std::string error;
  void* store = HomeStore(&error);
  if (store == nullptr) {
    g.last_error = error;
    LogOnce("home.store", "[Kibo] home: %s", error.c_str());
    return;
  }
  if (g.water || g.harvest || g.replant) {
    if (!Farm(store, now_ms, g.water, g.harvest, g.replant, 2, &error)) {
      g.last_error = error;
      LogOnce("home.farm", "[Kibo] home: 农田请求失败 %s", error.c_str());
      return;
    }
  }
  if (g.ranch && !Ranch(store, now_ms, 3, &error)) {
    g.last_error = error;
    LogOnce("home.ranch", "[Kibo] home: 牧场请求失败 %s", error.c_str());
    return;
  }
  if (g.collect && !Collect(store, now_ms, false, &error)) {
    g.last_error = error;
    LogOnce("home.collect", "[Kibo] home: 建筑收取失败 %s", error.c_str());
    return;
  }
  g.last_error.clear();
}

bool SetValue(const char* id, double value, std::string* error) {
  if (!std::isfinite(value)) {
    if (error != nullptr) *error = "家园开关必须是有限数";
    return false;
  }
  const bool on = value != 0.0;
  const char* key = KeyOf(id);
  bool* target = nullptr;
  if (std::strcmp(key, "homeAutoWater") == 0) target = &g.water;
  else if (std::strcmp(key, "homeAutoHarvest") == 0) target = &g.harvest;
  else if (std::strcmp(key, "homeAutoReplant") == 0) target = &g.replant;
  else if (std::strcmp(key, "homeAutoRanch") == 0) target = &g.ranch;
  else if (std::strcmp(key, "homeAutoCollect") == 0) target = &g.collect;
  if (target == nullptr) {
    if (error != nullptr) *error = "未知家园控件";
    return false;
  }
  if (on && !HomeAvailable(key)) {
    if (error != nullptr) {
      const char* why = HomeReason(key);
      *error = (why != nullptr && *why != 0) ? why : "家园功能元数据未就绪";
    }
    return false;
  }
  *target = on;
  g.next_tick = 0;
  g.last_error.clear();
  LogAction(id, "[Kibo] home: %s %s", key, on ? "开启" : "关闭");
  LOGI("[Kibo] home: %s %s", key, on ? "开启" : "关闭");
  return true;
}

bool Action(const char* id, std::string* error) {
  const char* key = KeyOf(id);
  if (!HomeAvailable(key)) {
    if (error != nullptr) {
      const char* why = HomeReason(key);
      *error = (why != nullptr && *why != 0) ? why : "家园功能元数据未就绪";
    }
    return false;
  }
  std::string local;
  void* store = HomeStore(&local);
  if (store == nullptr) {
    if (error != nullptr) *error = local;
    return false;
  }
  const uint64_t now = NowMs();
  bool ok = false;
  if (std::strcmp(key, "homeFarmNow") == 0) {
    ok = Farm(store, now, true, true, true, 24, &local);
    LogAction(id, "[Kibo] home: 一键播种/浇水/收获 %s", ok ? "已提交" : local.c_str());
  } else if (std::strcmp(key, "homeCollectNow") == 0) {
    ok = Collect(store, now, true, &local);
    if (ok && HomeAvailable("homeAutoRanch")) ok = Ranch(store, now, 16, &local);
    LogAction(id, "[Kibo] home: 一键收取 %s", ok ? "已提交" : local.c_str());
  } else {
    if (error != nullptr) *error = "未知家园动作";
    return false;
  }
  g.last_error = ok ? std::string() : local;
  if (!ok && error != nullptr) *error = local;
  return ok;
}

const char* Reason(const char* id) {
  if (!Owns(id)) return "未知家园控件";
  return HomeReason(KeyOf(id));
}

void RegisterFeatures() {
  RegFeature("world.homeAutoWater", [] { return HomeAvailable("homeAutoWater"); });
  RegFeature("world.homeAutoHarvest", [] { return HomeAvailable("homeAutoHarvest"); });
  RegFeature("world.homeAutoReplant", [] { return HomeAvailable("homeAutoReplant"); });
  RegFeature("world.homeAutoRanch", [] { return HomeAvailable("homeAutoRanch"); });
  RegFeature("world.homeAutoCollect", [] { return HomeAvailable("homeAutoCollect"); });
  RegFeature("world.homeCollectNow", [] { return HomeAvailable("homeCollectNow"); });
  RegFeature("world.homeFarmNow", [] { return HomeAvailable("homeFarmNow"); });
}

bool Init(std::string* error) {
  if (!HomeAvailable("homeAutoWater") && !HomeAvailable("homeAutoHarvest") &&
      !HomeAvailable("homeAutoReplant") && !HomeAvailable("homeAutoRanch") &&
      !HomeAvailable("homeAutoCollect")) {
    if (error != nullptr) *error = "家园元数据未就绪（HomeManager::GetHomeStore / HomeStore 字段）";
    return false;
  }
  return true;
}

const Module kModule{RegisterFeatures, Init, Tick, Owns, SetValue, nullptr, Action, Reason};

}  // namespace

// ---------------------------------------------------------------- 供 pickup 模块复用
// PC world.cpp PickupRanch()：只领牧场存仓奖励，与自动收牧场的 scheduler 共用 per-ranch 冷却。
bool HomePickupRanchAvailable() { return HomeAvailable("pickupRanch"); }
const char* HomePickupRanchReason() { return HomeReason("pickupRanch"); }
bool HomePickupRanch(unsigned limit, unsigned* sent, std::string* error) {
  if (sent != nullptr) *sent = 0;
  if (!HomePickupRanchAvailable()) {
    if (error != nullptr) *error = HomePickupRanchReason();
    return false;
  }
  std::string local;
  void* store = HomeStore(&local);
  if (store == nullptr) {
    if (error != nullptr) *error = local;
    return false;
  }
  void* ranches = ReadObj(store, kRanches);
  if (ranches == nullptr) {
    if (error != nullptr) *error = "牧场字典不可用（ranchs 为空）";
    return false;
  }
  unsigned count = 0;
  DictEnum it;
  if (!it.Begin(ranches)) {
    if (error != nullptr) *error = "牧场字典枚举器不可用";
    return false;
  }
  const uint64_t now = NowMs();
  while (count < limit && it.Next()) {
    uint32_t ranch_id = 0;
    if (!it.KeyU32(&ranch_id)) continue;
    void* ranch = it.Value();
    if (ranch == nullptr) continue;
    if (!StoredRanchReward(store, ranch, ranch_id, now, &count)) {
      if (error != nullptr) *error = "牧场奖励名字未就绪";
      return false;
    }
  }
  if (sent != nullptr) *sent = count;
  if (count > 0) {
    LogAction("home.pickupRanch", "[Kibo] home: 牧场存仓奖励领取 %u 个", count);
    LOGI("[Kibo] home: 牧场存仓奖励领取 %u 个", count);
  }
  return true;
}

const Module& HomeModule() { return kModule; }

}  // namespace world
}  // namespace kibo


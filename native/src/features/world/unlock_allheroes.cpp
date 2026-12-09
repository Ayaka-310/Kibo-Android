// world.unlockAllHeroes —— PC virtual_heroes 完整移植 · 块 1（绑定 + 方法契约校验）。
//
// PC 参考（src/features/world.cpp）：
//   Binding 结构            1193-1211
//   Bind() 的组合         1556-1651：v.* 40+ 绑定 + validated_contracts 契约表
//   Set(unlockAllHeroes)  2515-2527（块 3）
//   FormationHook/替代表  1456-1490（块 2/3）
//   Restore/RestoreFormations 1450-1575（块 3）
//
// 本文件只做"把 PC 要求的每一个名字按**完整签名**解析出来并校验"，不做任何写入。
// 这样设备上一条日志就能确认 40+ 绑定与 45 条契约是否齐全，再决定装 hook / 造记录。
//
// 与 PC 的工程差异：
//   PC 的 api->Method(klass,name,params,result,is_static) 有签名匹配；本工程
//   api::Table 只提供 class_get_method_from_name（按名+argc），所以这里用
//   RawExport 的 il2cpp_method_get_return_type / il2cpp_method_get_param /
//   il2cpp_type_get_name / il2cpp_method_get_flags 自己实现同等签名匹配。
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_allheroes.hpp"
#include "features/world/unlock_heroes.hpp"
#include "hook/method_hook.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "kibo/game_api.hpp"

namespace kibo {
namespace world {
namespace unlock_allheroes {
namespace {

api::Table& T() { return api::Get(); }

std::mutex g_mu;
std::string g_missing;
std::string g_error;
bool g_bound = false;
std::atomic<uint64_t> g_next_try{0};

// ---------------------------------------------------------------- il2cpp 反射补充
using TypeNameFn = const char* (*)(void* type);
using MethodReturnFn = void* (*)(void* method);
using MethodParamFn = void* (*)(void* method, int index);
using MethodFlagsFn = uint32_t (*)(void* method, uint32_t* flags);
TypeNameFn TypeName() {
  static TypeNameFn fn = reinterpret_cast<TypeNameFn>(kibo::api::RawExport("il2cpp_type_get_name"));
  return fn;
}
MethodReturnFn MethRet() {
  static MethodReturnFn fn =
      reinterpret_cast<MethodReturnFn>(kibo::api::RawExport("il2cpp_method_get_return_type"));
  return fn;
}
MethodParamFn MethParam() {
  static MethodParamFn fn =
      reinterpret_cast<MethodParamFn>(kibo::api::RawExport("il2cpp_method_get_param"));
  return fn;
}
MethodFlagsFn MethFlags() {
  static MethodFlagsFn fn =
      reinterpret_cast<MethodFlagsFn>(kibo::api::RawExport("il2cpp_method_get_flags"));
  return fn;
}

constexpr uint32_t kMethodStatic = 0x0010;  // MethodAttributes.Static

void SetError(const std::string& what) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_error = what;
}
const char* ErrorPtr() {
  static thread_local char buf[768];
  std::lock_guard<std::mutex> lk(g_mu);
  std::snprintf(buf, sizeof(buf), "%s", g_error.empty() ? "全角色解锁绑定未就绪" : g_error.c_str());
  return buf;
}
void* ClassOf(void* obj) { return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr; }
void* FindClassFull(const char* full) { return api::FindClass(full); }

// 形状匹配：@ref=任意引用/值类型；@enum32=任意（PC 只用来做宽松校验）；其余按前缀比较
// （泛型实例化/数组的运行时名字可能带程序集后缀或空格）。
bool ShapeMatches(const char* actual, const char* shape) {
  if (actual == nullptr || shape == nullptr) return false;
  if (std::strcmp(shape, "@ref") == 0) return std::strcmp(actual, "System.Void") != 0;
  if (std::strcmp(shape, "@enum32") == 0) return true;
  if (std::strcmp(actual, shape) == 0) return true;
  const size_t n = std::strlen(shape);
  return std::strncmp(actual, shape, n) == 0;
}

// PC api->Method(klass,name,{params},result,is_static) 的等价物：
// 遍历类的所有方法，按 名字 + 参数个数 + 每个参数类型 + 返回类型 + 静态性 匹配。
void* FindMethodSig(void* klass, const char* name, const char* const* params, int argc,
                    const char* result, bool is_static = false) {
  if (klass == nullptr || name == nullptr || T().class_get_methods == nullptr ||
      T().method_get_name == nullptr || T().method_get_param_count == nullptr)
    return nullptr;
  if (TypeName() == nullptr || MethRet() == nullptr || MethParam() == nullptr) return nullptr;
  void* iter = nullptr;
  while (void* cand = T().class_get_methods(klass, &iter)) {
    const char* nm = T().method_get_name(cand);
    if (nm == nullptr || std::strcmp(nm, name) != 0) continue;
    if (T().method_get_param_count(cand) != argc) continue;
    if (MethFlags() != nullptr) {
      uint32_t flags = 0;
      MethFlags()(cand, &flags);
      const bool cand_static = (flags & kMethodStatic) != 0;
      if (cand_static != is_static) continue;
    }
    bool ok = true;
    for (int i = 0; i < argc && ok; ++i) {
      void* ptype = MethParam()(cand, i);
      const char* pname = ptype != nullptr ? TypeName()(ptype) : nullptr;
      ok = ShapeMatches(pname, params != nullptr ? params[i] : nullptr);
    }
    if (!ok) continue;
    void* rtype = MethRet()(cand);
    const char* rname = rtype != nullptr ? TypeName()(rtype) : nullptr;
    if (!ShapeMatches(rname, result)) continue;
    return cand;
  }
  return nullptr;
}

// 字段按名解析（PC 的 Field(klass,name) 不过滤类型），返回偏移。
void* FindFieldByName(void* klass, const char* name, uintptr_t* off) {
  if (klass == nullptr || name == nullptr || T().class_get_field_from_name == nullptr) return nullptr;
  void* f = T().class_get_field_from_name(klass, name);
  if (f != nullptr && off != nullptr)
    *off = T().field_get_offset != nullptr ? T().field_get_offset(f) : 0;
  return f;
}

// ---------------------------------------------------------------- Binding（PC 1193-1211）
struct Binding {
  void* all = nullptr;
  void* table = nullptr;
  void* usable = nullptr;
  void* collectible = nullptr;
  void* clothing = nullptr;
  void* clothing_id = nullptr;
  void* battle_id = nullptr;
  void* battle = nullptr;
  void* attack = nullptr;
  void* skill_lists[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
  void* refresh_skill = nullptr;
  void* sync_base = nullptr;
  void* sync_attr = nullptr;
  void* sync_battle = nullptr;
  void* info = nullptr;
  void* attr = nullptr;
  void* battle_info = nullptr;
  void* config_map = nullptr;
  uintptr_t config_map_off = 0;
  void* soul = nullptr;
  uintptr_t soul_off = 0;
  void* borrowed[4] = {nullptr, nullptr, nullptr, nullptr};
  void* skills = nullptr;
  uintptr_t skills_off = 0;
  void* skill_info = nullptr;
  uintptr_t skill_info_off = 0;
  void* formation_manager = nullptr;
  uintptr_t formation_manager_off = 0;
  void* sync_formation = nullptr;
  void* get_formation = nullptr;
  void* refresh_formation = nullptr;
  void* dispatch = nullptr;
  void* positions = nullptr;
  uintptr_t positions_off = 0;
  void* control = nullptr;
  uintptr_t control_off = 0;
  // hook 目标（块 2/3 用）：game::Method 解析（RVA 表）
  void* sync_formation_target = nullptr;
} v;

// ---------------------------------------------------------------- 契约（PC 1601-1649）
struct Contract {
  const char* cls;      // Protocal.Cs 下的类名；nullptr 表示 v.info/v.attr/v.battle_info
  const char* owner;    // 当 cls==nullptr：info/attr/battle_info
  const char* name;
  int argc;
  const char* params[2];
  const char* result;
  bool write;
};

const Contract kContracts[] = {
    {nullptr, "info", ".ctor", 0, {nullptr, nullptr}, "System.Void", false},
    {nullptr, "info", "set_guid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {nullptr, "info", "set_confId", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "info", "set_heroLv", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "info", "set_heroRank", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "info", "set_heroStar", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "info", "set_heroGrade", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "info", "set_heroSkin", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "attr", ".ctor", 0, {nullptr, nullptr}, "System.Void", false},
    {nullptr, "attr", "set_heroGuid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {nullptr, "attr", "set_heroConfId", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "attr", "set_type", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "battle_info", ".ctor", 0, {nullptr, nullptr}, "System.Void", false},
    {nullptr, "battle_info", "set_uuid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {nullptr, "battle_info", "set_hp", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "battle_info", "set_sp", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "battle_info", "set_reason", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {nullptr, "battle_info", "set_aliveState", 1, {"System.UInt32", nullptr}, "System.Void", true},
    {"CSLvUpHero", nullptr, "get_heroId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSWearPet", nullptr, "get_heroGuid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSWearPet", nullptr, "set_heroGuid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSSkillStart", nullptr, "get_unitId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"SkillTimelinePosInfo", nullptr, "get_uuid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSQuickChangeGroup", nullptr, "get_type", 0, {nullptr, nullptr}, "System.UInt32", false},
    {"CSQuickChangeGroup", nullptr, "get_id", 0, {nullptr, nullptr}, "System.UInt32", false},
    {"CSQuickChangeGroup", nullptr, "get_infos", 0, {nullptr, nullptr}, "@ref", false},
    {"CSChangeGroupIndex", nullptr, "get_type", 0, {nullptr, nullptr}, "System.UInt32", false},
    {"CSChangeGroupIndex", nullptr, "get_group", 0, {nullptr, nullptr}, "Protocal.Cs.Group", false},
    {"Group", nullptr, "get_id", 0, {nullptr, nullptr}, "System.UInt32", false},
    {"Group", nullptr, "get_heros", 0, {nullptr, nullptr}, "@ref", false},
    {"Group", nullptr, "get_control", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"Group", nullptr, "set_control", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"GroupHeroPos", nullptr, "get_heroId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"GroupHeroPos", nullptr, "set_heroId", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSSwitchGroupControl", nullptr, "get_type", 0, {nullptr, nullptr}, "System.UInt32", false},
    {"CSSwitchGroupControl", nullptr, "get_control", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSSwitchGroupControl", nullptr, "set_control", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"SwitchGroupControlEnd", nullptr, "get_uuid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"SwitchGroupControlEnd", nullptr, "set_uuid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"MoveMsg", nullptr, "get_moves", 0, {nullptr, nullptr}, "@ref", false},
    {"MoveItem", nullptr, "get_uuid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"MoveItem", nullptr, "set_uuid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSDamageText", nullptr, "get_attackUid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSDamageText", nullptr, "set_attackUid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSDamageText", nullptr, "get_damageTextInfos", 0, {nullptr, nullptr}, "@ref", false},
    {"DamageTextInfo", nullptr, "get_attackUid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"DamageTextInfo", nullptr, "set_attackUid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"DamageTextInfo", nullptr, "get_receiveUid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"DamageTextInfo", nullptr, "set_receiveUid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSDamageDoge", nullptr, "get_attackUid", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSDamageDoge", nullptr, "set_attackUid", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSDamageDoge", nullptr, "get_unitId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"CSDamageDoge", nullptr, "set_unitId", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"CSBattleInfo", nullptr, "get_elementInfo", 0, {nullptr, nullptr}, "Protocal.Cs.BufChgInfo", false},
    {"CSBattleInfo", nullptr, "get_hurtInfo", 0, {nullptr, nullptr}, "Protocal.Cs.HurtInfo", false},
    {"CSBattleInfo", nullptr, "get_entityInfo", 0, {nullptr, nullptr}, "Protocal.Cs.BattleEntityInfo", false},
    {"CSBattleInfo", nullptr, "get_skillInfo", 0, {nullptr, nullptr}, "Protocal.Cs.BattleSkillInfo", false},
    {"BufChgInfo", nullptr, "get_tarId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"BufChgInfo", nullptr, "set_tarId", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"HurtInfo", nullptr, "get_fromId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"HurtInfo", nullptr, "set_fromId", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"HurtInfo", nullptr, "get_tarId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"HurtInfo", nullptr, "set_tarId", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"BattleEntityInfo", nullptr, "get_tarId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"BattleEntityInfo", nullptr, "set_tarId", 1, {"System.UInt64", nullptr}, "System.Void", true},
    {"BattleSkillInfo", nullptr, "get_tarId", 0, {nullptr, nullptr}, "System.UInt64", false},
    {"BattleInfoReduce", nullptr, "get_uint64Dics", 0, {nullptr, nullptr}, "System.UInt64[]", false},
    {"BattleInfoReduce", nullptr, "get_battleInfoes", 0, {nullptr, nullptr}, "@ref", false},
    {"BattleInfoData", nullptr, "get_elementInfo", 0, {nullptr, nullptr}, "Protocal.Cs.BufChgInfo", false},
    {"BattleInfoData", nullptr, "get_hurtInfo", 0, {nullptr, nullptr}, "Protocal.Cs.HurtInfo", false},
};

void AddMissing(std::string* missing, const char* what) {
  if (missing->size() > 900) return;
  if (!missing->empty()) missing->append(", ");
  missing->append(what);
}

// 解析一个契约（PC 的 need() lamdba）。cache 用简单线性表避免重复遍历。
std::vector<std::string> g_contract_done;

bool NeedContract(const Contract& c, void* info, void* attr, void* battle_info,
                  std::string* missing) {
  void* owner = nullptr;
  std::string label;
  if (c.cls != nullptr) {
    owner = FindClassFull((std::string("Protocal.Cs.") + c.cls).c_str());
    label = std::string(c.cls) + "::" + c.name;
  } else {
    owner = std::strcmp(c.owner, "info") == 0 ? info
            : std::strcmp(c.owner, "attr") == 0 ? attr
                                                : battle_info;
    label = std::string("Protocal.Cs.") + (std::strcmp(c.owner, "info") == 0 ? "HeroItemInfo"
                          : std::strcmp(c.owner, "attr") == 0 ? "HeroAttrInfo"
                                                              : "ObjBattleInfo") +
            "::" + c.name;
  }
  if (owner == nullptr) {
    AddMissing(missing, label.c_str());
    return false;
  }
  // 已校验过同名同签名就跳过（PC validated_contracts 的作用）。
  if (std::find(g_contract_done.begin(), g_contract_done.end(), label) != g_contract_done.end())
    return true;
  void* m = FindMethodSig(owner, c.name, c.params, c.argc, c.result, false);
  if (m == nullptr) {
    AddMissing(missing, label.c_str());
    return false;
  }
  g_contract_done.push_back(label);
  return true;
}

bool OnGameThread() { return OnUnityGameThread() || kibo::features::OnFrameThread(); }

// ================================================================ 块 2 的 helper
// DictEnum（复用 home.cpp:310-380 的实现要点）：GetEnumerator 装箱 -> gchandle 加根 ->
// MoveNext / get_Current(装箱 KeyValuePair) -> unbox -> get_Key/get_Value。
using GhNewFn2 = void* (*)(void*, int);
using GhFreeFn2 = void (*)(void*);
GhNewFn2 GhAlloc() {
  static GhNewFn2 fn = reinterpret_cast<GhNewFn2>(kibo::api::RawExport("il2cpp_gchandle_new"));
  return fn;
}
GhFreeFn2 GhRelease() {
  static GhFreeFn2 fn = reinterpret_cast<GhFreeFn2>(kibo::api::RawExport("il2cpp_gchandle_free"));
  return fn;
}
void* ObjClass(void* obj) { return obj != nullptr ? *reinterpret_cast<void**>(obj) : nullptr; }
void* RawMethodByArgc(void* klass, const char* name, int argc) {
  return klass != nullptr && T().class_get_method_from_name != nullptr
             ? T().class_get_method_from_name(klass, name, argc)
             : nullptr;
}
void* InvokeBoxed(void* method, void* self, void** args) {
  if (method == nullptr || T().runtime_invoke == nullptr) return nullptr;
  void* exc = nullptr;
  void* r = T().runtime_invoke(method, self, args, &exc);
  return exc != nullptr ? nullptr : r;
}
bool InvokeVoidOk(void* method, void* self, void** args, std::string* error) {
  if (method == nullptr) {
    if (error != nullptr) *error = "方法缺失（绑定不完整）";
    return false;
  }
  if (T().runtime_invoke == nullptr) {
    if (error != nullptr) *error = "il2cpp_runtime_invoke 不可用";
    return false;
  }
  void* exc = nullptr;
  T().runtime_invoke(method, self, args, &exc);
  if (exc != nullptr) {
    if (error != nullptr) *error = "托管异常";
    return false;
  }
  return true;
}
int32_t BoxI32(void* box, int32_t def = 0) {
  if (box == nullptr || T().object_unbox == nullptr) return def;
  return *reinterpret_cast<int32_t*>(T().object_unbox(box));
}
uint64_t BoxU64(void* box, uint64_t def = 0) {
  if (box == nullptr || T().object_unbox == nullptr) return def;
  return *reinterpret_cast<uint64_t*>(T().object_unbox(box));
}

// Dictionary 枚举（PC Dictionary() 的等价物）。key 统一按 uint64（本子系统只有
// 64 位 guid 与 32 位 config 两种键，调用方自行截断）。
class DictEnum {
 public:
  DictEnum() = default;
  DictEnum(const DictEnum&) = delete;
  DictEnum& operator=(const DictEnum&) = delete;
  ~DictEnum() { Close(); }
  bool Begin(void* dict) {
    Close();
    if (dict == nullptr) return false;
    dict_klass_ = ObjClass(dict);
    void* get_enum = RawMethodByArgc(dict_klass_, "GetEnumerator", 0);
    if (get_enum == nullptr) return false;
    enumerator_ = InvokeBoxed(get_enum, dict, nullptr);
    if (enumerator_ == nullptr) return false;
    data_ = T().object_unbox != nullptr ? T().object_unbox(enumerator_) : nullptr;
    if (data_ == nullptr) return false;
    handle_ = GhAlloc() != nullptr ? GhAlloc()(enumerator_, 0) : nullptr;
    enum_klass_ = ObjClass(enumerator_);
    move_ = RawMethodByArgc(enum_klass_, "MoveNext", 0);
    current_ = RawMethodByArgc(enum_klass_, "get_Current", 0);
    return move_ != nullptr && current_ != nullptr;
  }
  bool Next() {
    if (move_ == nullptr || data_ == nullptr) return false;
    if (++count_ > 4096) return false;
    bool ok = false;
    try {
      ok = reinterpret_cast<bool (*)(void*, void*)>(move_)(data_, method_info_for(move_));
    } catch (...) {
      return false;
    }
    if (!ok) return false;
    pair_ = InvokeBoxed(current_, data_, nullptr);
    if (pair_ == nullptr) return false;
    pair_data_ = T().object_unbox != nullptr ? T().object_unbox(pair_) : nullptr;
    if (pair_data_ == nullptr) return false;
    pair_klass_ = ObjClass(pair_);
    if (key_ == nullptr) {
      key_ = RawMethodByArgc(pair_klass_, "get_Key", 0);
      value_ = RawMethodByArgc(pair_klass_, "get_Value", 0);
    }
    if (key_ == nullptr || value_ == nullptr) return false;
    return true;  // 调用方用 PairKey()/PairValue() 从 PairData() 取 key/value
  }
  void Close() {
    if (handle_ != nullptr && GhRelease() != nullptr) GhRelease()(handle_);
    handle_ = nullptr;
    enumerator_ = nullptr;
    data_ = nullptr;
    pair_ = nullptr;
    pair_data_ = nullptr;
    move_ = nullptr;
    current_ = nullptr;
    key_ = nullptr;
    value_ = nullptr;
    count_ = 0;
  }
  void* PairData() const { return pair_data_; }
  void* KeyMethod() const { return key_; }
  void* ValueMethod() const { return value_; }

 private:
  static void* method_info_for(void* fn) { return kibo::game::MethodInfoForPointer(fn); }
  void* dict_klass_ = nullptr;
  void* enum_klass_ = nullptr;
  void* enumerator_ = nullptr;
  void* data_ = nullptr;
  void* handle_ = nullptr;
  void* move_ = nullptr;
  void* current_ = nullptr;
  void* pair_ = nullptr;
  void* pair_data_ = nullptr;
  void* pair_klass_ = nullptr;
  void* key_ = nullptr;
  void* value_ = nullptr;
  int count_ = 0;
};

// 读 KeyValuePair 的 Key/Value（原始调用，无托管分配）。
uint64_t PairKey(void* pair_data, void* key_mi, void*  /*unused*/) {
  if (pair_data == nullptr || key_mi == nullptr) return 0;
  try {
    return reinterpret_cast<uint64_t (*)(void*, void*)>(key_mi)(
        pair_data, kibo::game::MethodInfoForPointer(key_mi));
  } catch (...) {
    return 0;
  }
}
void* PairValue(void* pair_data, void* value_mi) {
  if (pair_data == nullptr || value_mi == nullptr) return nullptr;
  try {
    return reinterpret_cast<void* (*)(void*, void*)>(value_mi)(
        pair_data, kibo::game::MethodInfoForPointer(value_mi));
  } catch (...) {
    return nullptr;
  }
}

// 读对象上的字段偏移（缓存）。
uintptr_t FieldOffOf(void* klass, const char* name) {
  if (klass == nullptr) return 0;
  void* f = T().class_get_field_from_name != nullptr
                ? T().class_get_field_from_name(klass, name)
                : nullptr;
  if (f == nullptr || T().field_get_offset == nullptr) return 0;
  return T().field_get_offset(f);
}
int32_t ReadI32At(void* obj, uintptr_t off) {
  if (obj == nullptr || off == 0) return 0;
  return *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(obj) + off);
}
uint64_t ReadU64At(void* obj, uintptr_t off) {
  if (obj == nullptr || off == 0) return 0;
  return *reinterpret_cast<uint64_t*>(reinterpret_cast<uintptr_t>(obj) + off);
}
void* ReadPtrAt(void* obj, uintptr_t off) {
  if (obj == nullptr || off == 0) return nullptr;
  return *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(obj) + off);
}
void WriteI32At(void* obj, uintptr_t off, int32_t value) {
  if (obj == nullptr || off == 0) return;
  *reinterpret_cast<int32_t*>(reinterpret_cast<uintptr_t>(obj) + off) = value;
}
void WriteU64At(void* obj, uintptr_t off, uint64_t value) {
  if (obj == nullptr || off == 0) return;
  *reinterpret_cast<uint64_t*>(reinterpret_cast<uintptr_t>(obj) + off) = value;
}

bool Bind() {
  g_contract_done.clear();
  std::string missing;
  auto cls = [](const char* full) { return FindClassFull(full); };
  void* hero = cls("Azur.Gameplay.PlayerModule.HeroData");
  void* store = cls("Azur.Gameplay.PlayerModule.HeroStore");
  void* table = cls("Azur.Gameplay.Table.TDHeroTable");
  void* row = cls("Azur.Gameplay.Table.TDHero");
  void* clothing = cls("Azur.Gameplay.Table.TDHeroClothing");
  void* battle = cls("Azur.Gameplay.Table.TDHeroBattleInfo");
  void* formation_mgr_class = cls("Azur.Gameplay.PlayerModule.FormationManager");
  void* formation = cls("Azur.Gameplay.PlayerModule.Formation");
  void* azur_world = cls("Lens.Gameplay.Modules.Azur.AzurWorld");
  v.info = cls("Protocal.Cs.HeroItemInfo");
  v.attr = cls("Protocal.Cs.HeroAttrInfo");
  v.battle_info = cls("Protocal.Cs.ObjBattleInfo");
  for (void* k : {hero, store, table, row, clothing, battle, formation_mgr_class, formation,
                  azur_world, v.info, v.attr, v.battle_info}) {
    if (k == nullptr) {
      AddMissing(&missing, "class");
      break;
    }
  }
  // PC 1556-1585 逐条
  v.all = FindMethodSig(table, "GetAllHeroList", nullptr, 0, "@ref", true);
  if (v.all == nullptr) AddMissing(&missing, "TDHeroTable::GetAllHeroList");
  const char* p_int_bool[2] = {"System.Int32", "System.Boolean"};
  v.table = FindMethodSig(table, "GetData", p_int_bool, 2, "Azur.Gameplay.Table.TDHero", true);
  if (v.table == nullptr) AddMissing(&missing, "TDHeroTable::GetData(int,bool)");
  v.usable = FindMethodSig(row, "get_isUsable", nullptr, 0, "System.Int32", false);
  if (v.usable == nullptr) AddMissing(&missing, "TDHero::get_isUsable");
  v.collectible = FindMethodSig(row, "get_isCollect", nullptr, 0, "System.Int32", false);
  if (v.collectible == nullptr) AddMissing(&missing, "TDHero::get_isCollect");
  const char* p_int[1] = {"System.Int32"};
  v.clothing = FindMethodSig(cls("Azur.Gameplay.Table.TDHeroClothingTable"), "GetHeroClothingData",
                             p_int, 1, "Azur.Gameplay.Table.TDHeroClothing", true);
  if (v.clothing == nullptr) AddMissing(&missing, "TDHeroClothingTable::GetHeroClothingData");
  v.clothing_id = FindMethodSig(clothing, "get_clothingid", nullptr, 0, "System.Int32", false);
  v.battle_id = FindMethodSig(clothing, "get_battleInfo", nullptr, 0, "System.Int32", false);
  v.battle = FindMethodSig(cls("Azur.Gameplay.Table.TDHeroBattleInfoTable"), "GetData", p_int_bool, 2,
                           "Azur.Gameplay.Table.TDHeroBattleInfo", true);
  v.attack = FindMethodSig(battle, "get_attackSkill", nullptr, 0, "System.Int32", false);
  const char* skill_list_names[5] = {"GetSkillList", "GetAerialSkillList", "GetPassiveSkillList",
                                     "GetBackupSkillList", "GetSkillSystem"};
  for (int i = 0; i < 5; ++i) {
    v.skill_lists[i] = FindMethodSig(battle, skill_list_names[i], nullptr, 0, "@ref", false);
    if (v.skill_lists[i] == nullptr) AddMissing(&missing, skill_list_names[i]);
  }
  const char* p_int_int_ref[3] = {"System.Int32", "System.Int32", "@ref"};
  v.refresh_skill = FindMethodSig(cls("Lens.Gameplay.UI.Util.GameUtil"), "RefreshSkill",
                                  p_int_int_ref, 3, "System.Void", true);
  if (v.refresh_skill == nullptr) AddMissing(&missing, "GameUtil::RefreshSkill");
  const char* p_info[1] = {"Protocal.Cs.HeroItemInfo"};
  v.sync_base = FindMethodSig(store, "SyncOneHeroBaseInfo", p_info, 1,
                              "Azur.Gameplay.PlayerModule.HeroData", false);
  const char* p_attr[1] = {"Protocal.Cs.HeroAttrInfo"};
  v.sync_attr = FindMethodSig(store, "SyncHeroAttrInfo", p_attr, 1, "System.Void", false);
  const char* p_bi[1] = {"Protocal.Cs.ObjBattleInfo"};
  v.sync_battle = FindMethodSig(store, "SyncHeroBattleInfo", p_bi, 1, "System.Void", false);
  if (v.sync_base == nullptr) AddMissing(&missing, "HeroStore::SyncOneHeroBaseInfo");
  if (v.sync_attr == nullptr) AddMissing(&missing, "HeroStore::SyncHeroAttrInfo");
  if (v.sync_battle == nullptr) AddMissing(&missing, "HeroStore::SyncHeroBattleInfo");
  v.config_map = FindFieldByName(store, "<heroConfigId2Guid>k__BackingField", &v.config_map_off);
  if (v.config_map == nullptr) AddMissing(&missing, "HeroStore::<heroConfigId2Guid>");
  v.soul = FindFieldByName(hero, "soulEssenceGuid", &v.soul_off);
  if (v.soul == nullptr) AddMissing(&missing, "HeroData::soulEssenceGuid");
  const char* borrowed_names[4] = {"systemSkillLevel", "attrInfoCollection",
                                   "displayAttrInfoCollection", "attrModuleInfo"};
  for (int i = 0; i < 4; ++i) {
    uintptr_t off = 0;
    v.borrowed[i] = FindFieldByName(hero, borrowed_names[i], &off);
    if (v.borrowed[i] == nullptr) AddMissing(&missing, borrowed_names[i]);
  }
  v.skills = FindFieldByName(hero, "skillDic", &v.skills_off);
  v.skill_info = FindFieldByName(hero, "skillInfoDic", &v.skill_info_off);
  if (v.skills == nullptr) AddMissing(&missing, "HeroData::skillDic");
  if (v.skill_info == nullptr) AddMissing(&missing, "HeroData::skillInfoDic");
  v.formation_manager =
      FindFieldByName(azur_world, "<formationMgr>k__BackingField", &v.formation_manager_off);
  if (v.formation_manager == nullptr) AddMissing(&missing, "AzurWorld::<formationMgr>");
  const char* p_ref[1] = {"@ref"};
  v.sync_formation =
      FindMethodSig(formation_mgr_class, "SyncMyPlayerFormationData", p_ref, 1, "System.Void", false);
  const char* p_u32_u32[2] = {"System.UInt32", "System.UInt32"};
  v.get_formation = FindMethodSig(formation_mgr_class, "GetFormation", p_u32_u32, 2,
                                  "Azur.Gameplay.PlayerModule.Formation", false);
  v.refresh_formation =
      FindMethodSig(formation_mgr_class, "RefreshMyPlayerFormationData", nullptr, 0, "System.Void",
                    false);
  const char* p_bool[1] = {"System.Boolean"};
  v.dispatch = FindMethodSig(formation_mgr_class, "TempDispatchSwitchToFormation", p_bool, 1,
                             "System.Void", false);
  const char* names[4] = {"sync_formation", "get_formation", "refresh_formation", "dispatch"};
  void* slots[4] = {v.sync_formation, v.get_formation, v.refresh_formation, v.dispatch};
  for (int i = 0; i < 4; ++i) {
    if (slots[i] == nullptr) AddMissing(&missing, names[i]);
  }
  v.positions = FindFieldByName(formation, "posData", &v.positions_off);
  v.control = FindFieldByName(formation, "mainControl", &v.control_off);
  if (v.positions == nullptr) AddMissing(&missing, "Formation::posData");
  if (v.control == nullptr) AddMissing(&missing, "Formation::mainControl");
  // 块 2/3 的 hook 目标：RVA 表解析（缺了块 3 装不了 hook）
  v.sync_formation_target = kibo::game::Method("Azur.Gameplay.PlayerModule.FormationManager::SyncMyPlayerFormationData", 1);
  if (v.sync_formation_target == nullptr) AddMissing(&missing, "RVA: SyncMyPlayerFormationData");

  // 契约（PC 1601-1649）
  for (const Contract& c : kContracts) NeedContract(c, v.info, v.attr, v.battle_info, &missing);

  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_missing = missing;
    if (!missing.empty()) g_error = std::string("全角色解锁绑定不完整: ") + missing;
  }
  if (!missing.empty()) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_bound = false;
    LOGW("[Kibo/allhero] 绑定失败：缺失清单（一次）：%s", g_missing.c_str());
    return false;
  }
  g_bound = true;
  LOGI("[Kibo/allhero] 绑定成功：v.* 34 项 + 契约 %zu 条全部命中（HeroData/HeroStore/TDHero Table 已解析）；"
       "下一步块2/3（虚拟记录+编队 hook）未移植",
       sizeof(kContracts) / sizeof(kContracts[0]));
  return true;
}


// ================================================================ 块 2/3：virtual_heroes
// 状态（PC 1196-1245）
struct Options {
  bool enabled = false;
  std::uint32_t level = 80, rank = 6, star = 6, grade = 6;
} g_opt;
struct Created {
  std::uint64_t guid = 0;
  std::uint32_t config = 0;
  void* handle = nullptr;  // gchandle 保活
  void* obj = nullptr;
};
std::vector<Created> g_created;
struct SavedFormation {
  std::uint32_t type = 0, index = 0;
  std::uint64_t control = 0;
  std::vector<std::uint64_t> heroes;
};
std::vector<SavedFormation> g_formations;
std::uint64_t g_replacement_seed = 0;
std::vector<std::uint64_t> g_owned;
bool g_owned_known = false;
void* g_store = nullptr;
void* g_store_handle = nullptr;
// BuildStamp（PC 1213-1245 / 1390-1450）
void* g_stamp_map = nullptr;
void* g_stamp_handle = nullptr;
void* g_stamp_version_field = nullptr;
void* g_stamp_count_method = nullptr;
std::uint32_t g_stamp_count = 0, g_stamp_version = 0;
std::uint32_t g_stamp_stats[4] = {0, 0, 0, 0};
bool g_stamp_complete = false;
bool g_extras_ok = false;
std::uintptr_t g_off_guid = 0, g_off_config = 0, g_off_clothing = 0, g_off_soul = 0;
std::uintptr_t g_off_stats[4] = {0, 0, 0, 0};
void* g_cls_hero = nullptr;
void* g_cls_store = nullptr;
void* g_cls_row_table = nullptr;
kibo::hook::MethodHook g_formation_hook;
std::atomic<uint64_t> g_hits{0};
std::atomic<uint64_t> g_last_hit_log{0};
std::mutex g_build_mu;
bool g_reentry = false;

template <class... A>
void LogA(const char* fmt, A... args) {
  LOGI("[Kibo/allhero] ");
  LOGI(fmt, args...);
}

void ResolveExtras() {
  g_cls_hero = FindClassFull("Azur.Gameplay.PlayerModule.HeroData");
  g_cls_store = FindClassFull("Azur.Gameplay.PlayerModule.HeroStore");
  g_cls_row_table = FindClassFull("Azur.Gameplay.Table.TDHeroTable");
  if (g_cls_hero != nullptr) {
    g_off_guid = FieldOffOf(g_cls_hero, "guid");
    g_off_config = FieldOffOf(g_cls_hero, "configId");
    g_off_clothing = FieldOffOf(g_cls_hero, "clothingId");
    g_off_soul = FieldOffOf(g_cls_hero, "soulEssenceGuid");
    g_off_stats[0] = FieldOffOf(g_cls_hero, "lv");
    g_off_stats[1] = FieldOffOf(g_cls_hero, "heroRank");
    g_off_stats[2] = FieldOffOf(g_cls_hero, "heroStar");
    g_off_stats[3] = FieldOffOf(g_cls_hero, "heroGrade");
    g_extras_ok = g_off_guid && g_off_config && g_off_stats[0] && g_off_stats[1] && g_off_stats[2] &&
                  g_off_stats[3];
  }
  if (!g_extras_ok) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_error.empty()) g_error = "HeroData 字段偏移解析失败（guid/configId/lv/heroRank/heroStar/heroGrade）";
    LOGW("[Kibo/allhero] 字段偏移缺失：guid=%d config=%d lv=%d rank=%d star=%d grade=%d",
         (int)g_off_guid, (int)g_off_config, (int)g_off_stats[0], (int)g_off_stats[1],
         (int)g_off_stats[2], (int)g_off_stats[3]);
  }
}

// Demo：把 PC 的 Put()（set_<prop>）与 New() 落到本仓库。
bool PutProp(void* obj, const char* prop, const char* shape, void* value) {
  const std::string setter = std::string("set_") + prop;
  const char* params[1] = {shape};
  void* m = FindMethodSig(ObjClass(obj), setter.c_str(), params, 1, "System.Void", false);
  void* args[1] = {value};
  std::string err;
  if (!InvokeVoidOk(m, obj, args, &err)) {
    LogOnce((std::string("allhero.put.") + prop).c_str(), "[Kibo/allhero] set_%s 失败：%s", prop,
            err.c_str());
    return false;
  }
  return true;
}
void* NewOf(void* klass, const char* tag) {
  if (klass == nullptr || T().object_new == nullptr) return nullptr;
  void* obj = T().object_new(klass);
  if (obj == nullptr) return nullptr;
  void* ctor = FindMethodSig(klass, ".ctor", nullptr, 0, "System.Void", false);
  std::string err;
  if (!InvokeVoidOk(ctor, obj, nullptr, &err)) {
    LogOnce((std::string("allhero.new.") + tag).c_str(), "[Kibo/allhero] %s..ctor 失败：%s", tag,
            err.c_str());
    return nullptr;
  }
  return obj;
}
void* HeroMap() {
  if (g_store == nullptr) return nullptr;
  return ReadPtrAt(g_store, FieldOffOf(g_cls_store, "<heroDic>k__BackingField"));
}
void* PlayerObj() {
  void* mgr = InvokeBoxed(FindMethodSig(FindClassFull("Lens.Gameplay.Modules.Azur.AzurWorld"),
                                        "get_playerMgr", nullptr, 0, "@ref", true),
                          nullptr, nullptr);
  if (mgr == nullptr) return nullptr;
  return InvokeBoxed(FindMethodSig(FindClassFull("Azur.Gameplay.PlayerModule.PlayerManager"),
                                   "get_myPlayerData", nullptr, 0, "@ref", false),
                     mgr, nullptr);
}

// ---------- 记录创建（PC 673-760 + 1352-1447）
void FreeCreated() {
  for (auto& c : g_created) {
    if (c.handle != nullptr && GhRelease() != nullptr) GhRelease()(c.handle);
  }
  g_created.clear();
}
bool RemoveRecord(std::uint64_t guid, std::uint32_t config) {
  void* map = HeroMap();
  void* configs = g_store != nullptr ? ReadPtrAt(g_store, FieldOffOf(g_cls_store, "<heroConfigId2Guid>k__BackingField")) : nullptr;
  bool ok = true;
  if (map != nullptr) {
    void* m = FindMethodSig(ObjClass(map), "Remove", (const char*[]){"System.UInt64"}, 1,
                            "System.Boolean", false);
    void* args[1] = {&guid};
    std::string err;
    ok = InvokeVoidOk(m, map, args, &err) && ok;
  }
  if (configs != nullptr) {
    void* m = FindMethodSig(ObjClass(configs), "Remove", (const char*[]){"System.Int32"}, 1,
                            "System.Boolean", false);
    void* args[1] = {&config};
    std::string err;
    ok = InvokeVoidOk(m, configs, args, &err) && ok;
  }
  return ok;
}
bool Skills(void* hero, std::uint32_t battle_id) {
  bool flag = false;
  void* targs[2] = {&battle_id, &flag};
  void* data = InvokeBoxed(v.battle, nullptr, targs);
  if (data == nullptr) {
    LogOnce("allhero.skills.nobattle", "[Kibo/allhero] Skills：战斗表无数据 battle=%u", battle_id);
    return false;
  }
  // attack + 5 个技能列表：前两个是 Dictionary<id,slot>，后三个是 List<int>
  std::vector<std::pair<std::uint32_t, std::uint32_t>> values;
  void* attack_box = InvokeBoxed(v.attack, data, nullptr);
  const std::uint32_t attack = (std::uint32_t)BoxI32(attack_box);
  if (attack) values.push_back({attack, 1});
  for (int i = 0; i < 5; ++i) {
    void* list = InvokeBoxed(v.skill_lists[i], data, nullptr);
    if (list == nullptr) continue;
    if (i < 2) {
      DictEnum it;
      if (!it.Begin(list)) continue;
      while (it.Next()) {
        const std::uint64_t key = PairKey(it.PairData(), it.KeyMethod(), nullptr);
        void* val_box = PairValue(it.PairData(), it.ValueMethod());
        const std::uint32_t id = (std::uint32_t)key;
        const std::uint32_t slot = (std::uint32_t)BoxI32(val_box);
        if (id) values.push_back({id, slot});
      }
      it.Close();
    } else {
      // List<int>：get_Count + get_Item(i)
      void* cnt_m = FindMethodSig(ObjClass(list), "get_Count", nullptr, 0, "System.Int32", false);
      const int n = BoxI32(InvokeBoxed(cnt_m, list, nullptr));
      void* item_m = FindMethodSig(ObjClass(list), "get_Item", (const char*[]){"System.Int32"}, 1,
                                   "System.Int32", false);
      for (int k = 0; k < n && k < 4096; ++k) {
        void* ia[1] = {&k};
        const std::uint32_t id = (std::uint32_t)BoxI32(InvokeBoxed(item_m, list, ia));
        if (id) values.push_back({id, 0});
      }
    }
  }
  void* skills = ReadPtrAt(hero, FieldOffOf(g_cls_hero, "skillDic"));
  void* infos = ReadPtrAt(hero, FieldOffOf(g_cls_hero, "skillInfoDic"));
  if (skills == nullptr || infos == nullptr) {
    LogOnce("allhero.skills.dict", "[Kibo/allhero] Skills：hero.skillDic/skillInfoDic 为空");
    return false;
  }
  void* set_item = FindMethodSig(ObjClass(infos), "set_Item",
                                 (const char*[]){"System.Int32", "@ref"}, 2, "System.Void", false);
  if (set_item == nullptr) {
    LogOnce("allhero.skills.setitem", "[Kibo/allhero] Skills：Dictionary.set_Item 签名缺失");
    return false;
  }
  // SkillInfo 类：从 set_Item 的第 2 参数类型取（PC 1290-1330 同法）
  void* info_klass = nullptr;
  if (T().class_from_il2cpp_type != nullptr && MethParam() != nullptr) {
    void* ptype = MethParam()(set_item, 1);
    if (ptype != nullptr) info_klass = T().class_from_il2cpp_type(ptype);
  }
  if (info_klass == nullptr) info_klass = FindClassFull("Protocal.Cs.SkillInfo");
  if (info_klass == nullptr) {
    LogOnce("allhero.skills.klass", "[Kibo/allhero] Skills：SkillInfo 类无法解析");
    return false;
  }
  const std::uintptr_t off_skill_id = FieldOffOf(info_klass, "skillId");
  const std::uintptr_t off_level = FieldOffOf(info_klass, "level");
  const std::uintptr_t off_slot = FieldOffOf(info_klass, "skillSlot");
  const std::uintptr_t off_type = FieldOffOf(info_klass, "type");
  for (const auto& kv : values) {
    std::uint32_t id = kv.first, slot = kv.second, level = 1, zero = 0;
    void* refresh[3] = {&id, &level, skills};
    std::string err;
    InvokeVoidOk(v.refresh_skill, nullptr, refresh, &err);
    void* info = NewOf(info_klass, "SkillInfo");
    if (info == nullptr) return false;
    WriteI32At(info, off_skill_id, (int32_t)id);
    WriteI32At(info, off_level, (int32_t)level);
    WriteI32At(info, off_slot, (int32_t)slot);
    WriteI32At(info, off_type, (int32_t)zero);
    void* args[2] = {&id, info};
    if (!InvokeVoidOk(set_item, infos, args, &err)) return false;
  }
  return true;
}
bool CreateOne(std::uint64_t guid, std::uint32_t config, std::uint32_t clothing_id,
               std::uint32_t battle_id, void* template_hero, const std::uint32_t stats[4]) {
  void* info = NewOf(v.info, "HeroItemInfo");
  if (info == nullptr) return false;
  std::uint64_t g = guid;
  if (!PutProp(info, "guid", "System.UInt64", &g)) return false;
  const std::uint32_t vals[6] = {config, stats[0], stats[1], stats[2], stats[3], clothing_id};
  const char* names[6] = {"confId", "heroLv", "heroRank", "heroStar", "heroGrade", "heroSkin"};
  for (int i = 0; i < 6; ++i) {
    std::uint32_t vv = vals[i];
    if (!PutProp(info, names[i], "System.UInt32", &vv)) return false;
  }
  void* sargs[1] = {info};
  void* hero = InvokeBoxed(v.sync_base, g_store, sargs);
  if (hero == nullptr) {
    LogOnce("allhero.create.syncbase", "[Kibo/allhero] SyncOneHeroBaseInfo 返回空（config=%u）", config);
    return false;
  }
  Created rec;
  rec.guid = guid;
  rec.config = config;
  rec.obj = hero;
  rec.handle = GhAlloc() != nullptr ? GhAlloc()(hero, 0) : nullptr;
  g_created.push_back(rec);
  // 衣装/魂/借用字段（PC 1410-1440）
  if (g_off_clothing) WriteI32At(hero, g_off_clothing, (int32_t)clothing_id);
  if (template_hero != nullptr && g_off_soul) {
    const int32_t soul = ReadI32At(template_hero, g_off_soul);
    if (soul && ReadI32At(hero, g_off_soul) == 0) WriteI32At(hero, g_off_soul, soul);
  }
  void* attr = NewOf(v.attr, "HeroAttrInfo");
  if (attr == nullptr) return false;
  std::uint32_t zero = 0;
  if (!PutProp(attr, "heroGuid", "System.UInt64", &g)) return false;
  if (!PutProp(attr, "heroConfId", "System.UInt32", &config)) return false;
  if (!PutProp(attr, "type", "System.UInt32", &zero)) return false;
  void* aargs[1] = {attr};
  std::string err;
  InvokeVoidOk(v.sync_attr, g_store, aargs, &err);
  if (!Skills(hero, battle_id)) return false;
  void* battle = NewOf(v.battle_info, "ObjBattleInfo");
  if (battle == nullptr) return false;
  std::uint32_t hp = 5000, sp = 100;
  if (!PutProp(battle, "uuid", "System.UInt64", &g)) return false;
  if (!PutProp(battle, "hp", "System.UInt32", &hp)) return false;
  if (!PutProp(battle, "sp", "System.UInt32", &sp)) return false;
  if (!PutProp(battle, "reason", "System.UInt32", &zero)) return false;
  if (!PutProp(battle, "aliveState", "System.UInt32", &zero)) return false;
  void* bargs[1] = {battle};
  InvokeVoidOk(v.sync_battle, g_store, bargs, &err);
  return true;
}
// PC 1330-1340 Restore
bool RestoreAll(std::string* error) {
  for (auto& c : g_created) RemoveRecord(c.guid, c.config);
  FreeCreated();
  for (auto& f : g_formations) (void)f;
  g_formations.clear();
  g_owned.clear();
  g_owned_known = false;
  if (g_store_handle != nullptr && GhRelease() != nullptr) GhRelease()(g_store_handle);
  g_store_handle = nullptr;
  g_store = nullptr;
  if (g_stamp_handle != nullptr && GhRelease() != nullptr) GhRelease()(g_stamp_handle);
  g_stamp_handle = nullptr;
  g_stamp_map = nullptr;
  g_stamp_complete = false;
  if (error != nullptr) error->clear();
  LogA("记录还原完成（created=0）");
  return true;
}
// PC 1352-1447 Build()
bool Build(std::string* error) {
  std::lock_guard<std::mutex> lk(g_build_mu);
  if (!g_opt.enabled) return true;
  void* player = PlayerObj();
  if (player == nullptr) {
    if (error != nullptr) *error = "等待玩家数据（未进入世界）";
    return false;
  }
  g_store = ReadPtrAt(player, FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.MyPlayerData"),
                                        "heroData"));
  if (g_store == nullptr) {
    if (error != nullptr) *error = "等待 HeroStore 激活";
    return false;
  }
  if (g_store_handle == nullptr && GhAlloc() != nullptr) g_store_handle = GhAlloc()(g_store, 0);
  void* map = HeroMap();
  if (map == nullptr) {
    if (error != nullptr) *error = "等待已有角色列表加载";
    return false;
  }
  const std::uint32_t stats[4] = {unlock_heroes::MaxLevelOn() ? 100u : g_opt.level,
                                  unlock_heroes::MaxTuningOn() ? 6u : g_opt.rank,
                                  unlock_heroes::MaxTuningOn() ? 6u : g_opt.star,
                                  unlock_heroes::MaxTuningOn() ? 6u : g_opt.grade};
  // BuildStamp 判脏（PC 1390-1450）：heroDic 的 _version/get_Count 变化就重建
  void* count_m = FindMethodSig(ObjClass(map), "get_Count", nullptr, 0, "System.Int32", false);
  std::uint32_t count = (std::uint32_t)BoxI32(InvokeBoxed(count_m, map, nullptr));
  std::uintptr_t off_ver = FieldOffOf(ObjClass(map), "_version");
  std::uint32_t version = off_ver ? (std::uint32_t)ReadI32At(map, off_ver) : 0;
  if (g_stamp_complete && map == g_stamp_map && count == g_stamp_count && version == g_stamp_version) {
    bool same = true;
    for (int i = 0; i < 4; ++i) same = same && stats[i] == g_stamp_stats[i];
    if (!same) {
      for (auto& c : g_created)
        for (int i = 0; i < 4; ++i) WriteI32At(c.obj, g_off_stats[i], (int32_t)stats[i]);
      for (int i = 0; i < 4; ++i) g_stamp_stats[i] = stats[i];
      LogA("BuildStamp：配置未变，按新数值刷新 %zu 条记录（lv=%u rank=%u star=%u grade=%u）",
           g_created.size(), stats[0], stats[1], stats[2], stats[3]);
    }
    if (error != nullptr) error->clear();
    return true;
  }
  // 扫描已有英雄：owned 列表 + 模板（PC 1370-1390）
  std::vector<std::uint64_t> present_guids;
  std::vector<std::uint32_t> present_configs;
  void* template_hero = nullptr;
  int32_t best_level = -1;
  DictEnum it;
  if (!it.Begin(map)) {
    if (error != nullptr) *error = "heroDic 枚举失败（DictEnum）";
    return false;
  }
  while (it.Next()) {
    void* value = PairValue(it.PairData(), it.ValueMethod());
    if (value == nullptr) continue;
    const std::uint64_t guid = ReadU64At(value, g_off_guid);
    present_guids.push_back(guid);
    present_configs.push_back((std::uint32_t)ReadI32At(value, g_off_config));
    const int32_t lv = ReadI32At(value, g_off_stats[0]);
    if (template_hero == nullptr || lv > best_level) {
      template_hero = value;
      best_level = lv;
    }
  }
  it.Close();
  g_owned = present_guids;
  g_owned_known = true;
  // 清理已消失的记录（PC 1370-1375）
  for (size_t i = 0; i < g_created.size();) {
    bool present = false;
    for (auto g : present_guids) present = present || g == g_created[i].guid;
    if (!present) {
      if (g_created[i].handle != nullptr && GhRelease() != nullptr) GhRelease()(g_created[i].handle);
      g_created.erase(g_created.begin() + (long)i);
    } else {
      ++i;
    }
  }
  if (!g_replacement_seed) {
    for (auto g : present_guids) {
      if ((g >> 56) == 1) {
        g_replacement_seed = g;
        break;
      }
    }
  }
  // 全量配置扫描（PC 1400-1420）：TDHeroTable.GetAllHeroList -> int[]
  void* all = InvokeBoxed(v.all, nullptr, nullptr);
  if (all == nullptr) {
    if (error != nullptr) *error = "GetAllHeroList 返回空";
    return false;
  }
  void* all_count_m = FindMethodSig(ObjClass(all), "get_Count", nullptr, 0, "System.Int32", false);
  const int all_count = BoxI32(InvokeBoxed(all_count_m, all, nullptr));
  void* all_item_m = FindMethodSig(ObjClass(all), "get_Item", (const char*[]){"System.Int32"}, 1,
                                   "System.Int32", false);
  std::uint32_t created = 0, skipped = 0, no_table = 0;
  std::uint64_t guid_seed = g_replacement_seed != 0 ? g_replacement_seed : 0;
  for (int i = 0; i < all_count; ++i) {
    void* ia[1] = {&i};
    const std::uint32_t config = (std::uint32_t)BoxI32(InvokeBoxed(all_item_m, all, ia));
    if (config == 0 || config == 199998 || config == 199999 || config == 100001 || config == 100002) {
      ++skipped;
      continue;
    }
    bool own = false;
    for (auto c : present_configs) own = own || c == config;
    if (own) {
      ++skipped;
      continue;
    }
    bool flag = false;
    std::uint32_t cfg_arg = config;
    void* ta[2] = {&cfg_arg, &flag};
    void* row = InvokeBoxed(v.table, nullptr, ta);
    if (row == nullptr) {
      ++no_table;
      continue;
    }
    const int32_t usable = BoxI32(InvokeBoxed(v.usable, row, nullptr));
    const int32_t collectible = BoxI32(InvokeBoxed(v.collectible, row, nullptr));
    if (!usable || !collectible) {
      ++skipped;
      continue;
    }
    // 虚拟 guid：沿用 PC 的「高位 1」约定（种子从已有 GUID 复制高位）
    void* cloth_m = InvokeBoxed(v.clothing, nullptr, ta);
    std::uint32_t clothing_id = 0;
    if (cloth_m != nullptr) {
      clothing_id = (std::uint32_t)BoxI32(InvokeBoxed(v.clothing_id, cloth_m, nullptr));
    }
    if (clothing_id == 0) clothing_id = config;
    std::uint32_t battle_id = 0;
    if (cloth_m != nullptr) {
      battle_id = (std::uint32_t)BoxI32(InvokeBoxed(v.battle_id, cloth_m, nullptr));
    }
    if (battle_id == 0) battle_id = config;
    const std::uint64_t guid = (guid_seed & 0xFF00000000000000ULL) | (0x0100000000000000ULL) |
                               (static_cast<std::uint64_t>(config) << 8) | 0x01ULL;
    if (!CreateOne(guid, config, clothing_id, battle_id, template_hero, stats)) {
      LogA("虚拟记录创建中断：config=%u（后续先回滚，避免半成品）", config);
      std::string ignored;
      RestoreAll(&ignored);
      if (error != nullptr) *error = "创建虚拟 HeroData 失败（已回滚）";
      return false;
    }
    ++created;
  }
  g_stamp_map = map;
  if (g_stamp_handle != nullptr && GhRelease() != nullptr) GhRelease()(g_stamp_handle);
  g_stamp_handle = GhAlloc() != nullptr ? GhAlloc()(map, 0) : nullptr;
  g_stamp_count = count;
  g_stamp_version = version;
  for (int i = 0; i < 4; ++i) g_stamp_stats[i] = stats[i];
  g_stamp_complete = true;
  LogA("虚拟记录：创建 %u 条（配置总数 %d，跳过 %u，无表 %u），已有英雄 %zu 个，lv=%u rank=%u star=%u grade=%u",
       created, all_count, skipped, no_table, present_guids.size(), stats[0], stats[1], stats[2],
       stats[3]);
  if (error != nullptr) error->clear();
  return true;
}
// ---------- 块 3：编队替换 / hook / 还原（PC 1456-1560）
std::uint64_t Replacement(std::uint64_t guid, const std::vector<std::uint64_t>* used) {
  bool is_virtual = false;
  for (auto& c : g_created) is_virtual = is_virtual || c.guid == guid;
  if (!is_virtual) return guid;
  const auto allowed = [&](std::uint64_t id) {
    if (used == nullptr) return true;
    for (auto u : *used) if (u == id) return false;
    return true;
  };
  for (auto id : g_owned) if (allowed(id)) return id;
  if (!g_owned.empty()) return g_owned.front();
  return 0;
}
void* GetProp(void* obj, const char* getter, const char* result) {
  void* m = FindMethodSig(ObjClass(obj), getter, nullptr, 0, result, false);
  return InvokeBoxed(m, obj, nullptr);
}
bool PutPropU64(void* obj, const char* prop, std::uint64_t value) {
  const std::string setter = std::string("set_") + prop;
  void* m = FindMethodSig(ObjClass(obj), setter.c_str(), (const char*[]){"System.UInt64"}, 1,
                          "System.Void", false);
  void* args[1] = {&value};
  std::string err;
  return InvokeVoidOk(m, obj, args, &err);
}
bool MapGuid(void* obj, const char* prop, std::vector<std::uint64_t>* used) {
  if (obj == nullptr) return true;
  void* box = GetProp(obj, (std::string("get_") + prop).c_str(), "System.UInt64");
  const std::uint64_t guid = BoxU64(box);
  const std::uint64_t repl = Replacement(guid, used);
  if (guid != 0 && repl == 0) return false;
  if (used != nullptr && repl != 0) used->push_back(repl);
  return repl == guid || PutPropU64(obj, prop, repl);
}
bool ApplyFormationSaved(const SavedFormation& saved) {
  void* mgr = InvokeBoxed(FindMethodSig(
                              FindClassFull("Lens.Gameplay.Modules.Azur.AzurWorld"),
                              "get_formationMgr", nullptr, 0, "@ref", true),
                          nullptr, nullptr);
  if (mgr == nullptr) return false;
  std::uint32_t type = saved.type, index = saved.index;
  void* args[2] = {&type, &index};
  void* f = InvokeBoxed(v.get_formation, mgr, args);
  if (f == nullptr) return false;
  void* positions = ReadPtrAt(f, FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.Formation"), "posData"));
  if (positions == nullptr) return false;
  void* set_item = FindMethodSig(ObjClass(positions), "set_Item",
                                 (const char*[]){"System.Int32", "System.UInt64"}, 2,
                                 "System.Void", false);
  for (size_t i = 0; i < saved.heroes.size(); ++i) {
    int32_t idx = (int32_t)i;
    std::uint64_t guid = saved.heroes[i];
    void* ia[2] = {&idx, &guid};
    std::string err;
    if (!InvokeVoidOk(set_item, positions, ia, &err)) return false;
  }
  if (saved.control) {
    const uintptr_t ctrl_off =
        FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.Formation"), "mainControl");
    WriteU64At(f, ctrl_off, saved.control);
  }
  return true;
}
bool RefreshFormation() {
  void* mgr = InvokeBoxed(FindMethodSig(
                              FindClassFull("Lens.Gameplay.Modules.Azur.AzurWorld"),
                              "get_formationMgr", nullptr, 0, "@ref", true),
                          nullptr, nullptr);
  if (mgr == nullptr) return false;
  g_reentry = true;
  std::string err;
  bool ok = InvokeVoidOk(v.refresh_formation, mgr, nullptr, &err);
  bool flag = true;
  void* args[1] = {&flag};
  ok = InvokeVoidOk(v.dispatch, mgr, args, &err) && ok;
  g_reentry = false;
  return ok;
}
bool Reapply() {
  bool changed = false;
  for (auto& f : g_formations) {
    if (!ApplyFormationSaved(f)) return false;
    changed = true;
  }
  return !changed || RefreshFormation();
}
bool Group(void* proto, bool quick) {
  void* type_box = GetProp(proto, "type", "System.UInt32");
  void* group = quick ? proto : GetProp(proto, "group", "@ref");
  if (group == nullptr) return false;
  void* id_box = GetProp(group, "id", "System.UInt32");
  void* list = GetProp(group, quick ? "infos" : "heros", "@ref");
  SavedFormation saved;
  saved.type = (std::uint32_t)BoxI32(type_box);
  saved.index = (std::uint32_t)BoxI32(id_box);
  if (!quick) saved.control = BoxU64(GetProp(group, "control", "System.UInt64"));
  // 收集 guid（List<@ref>）
  void* cnt_m = list != nullptr ? FindMethodSig(ObjClass(list), "get_Count", nullptr, 0, "System.Int32", false) : nullptr;
  const int n = cnt_m != nullptr ? BoxI32(InvokeBoxed(cnt_m, list, nullptr)) : 0;
  void* item_m = list != nullptr
                     ? FindMethodSig(ObjClass(list), "get_Item", (const char*[]){"System.Int32"}, 1,
                                     "@ref", false)
                     : nullptr;
  bool has_virtual = false;
  for (int i = 0; i < n && i < 4096; ++i) {
    void* ia[1] = {&i};
    void* item = InvokeBoxed(item_m, list, ia);
    if (item == nullptr) continue;
    const char* prop = quick ? "heroGuid" : "heroId";
    const std::uint64_t guid = BoxU64(GetProp(item, (std::string("get_") + prop).c_str(), "System.UInt64"));
    saved.heroes.push_back(guid);
    for (auto& c : g_created) has_virtual = has_virtual || c.guid == guid;
  }
  if (!has_virtual) return true;
  std::vector<std::uint64_t> used;
  for (int i = 0; i < n && i < 4096; ++i) {
    void* ia[1] = {&i};
    void* item = InvokeBoxed(item_m, list, ia);
    if (item == nullptr) continue;
    const char* prop = quick ? "heroGuid" : "heroId";
    if (!MapGuid(item, prop, &used)) return false;
  }
  if (!quick && !MapGuid(group, "control", nullptr)) return false;
  g_formations.push_back(saved);
  return ApplyFormationSaved(g_formations.back());
}
// PC 1456-1464 FormationHook
void FormationDetour(void* self, void* data, const void* mi) {
  auto* orig = reinterpret_cast<void (*)(void*, void*, const void*)>(g_formation_hook.Original());
  if (orig != nullptr) {
    try {
      orig(self, data, mi);
    } catch (...) {
    }
  }
  g_formation_hook.NoteHit();
  const uint64_t hits = g_hits.fetch_add(1) + 1;
  const uint64_t now = NowMs();
  if (now - g_last_hit_log.load() > 30000) {
    g_last_hit_log.store(now);
    LOGI("[Kibo/allhero] hook 命中累计 %llu 次（30s 汇总）", (unsigned long long)hits);
  }
  if (!g_opt.enabled || g_reentry || g_formations.empty() || !g_formation_hook.MatchesMethod(mi)) return;
  try {
    if (!Reapply()) LogOnce("allhero.reapply.fail", "[Kibo/allhero] Reapply 失败（已跳过本次命中）");
  } catch (...) {
    LogOnce("allhero.reapply.ex", "[Kibo/allhero] Reapply 异常（已吞掉，不影响游戏）");
  }
}
// PC 1520-1560 Packet()：换装/编队/伤害包里的虚拟 GUID 替换。
// 说明：Packets 入口在 PC 的 SendHook（本仓库由 unlock_skin 持有 SendMsg hook），
// 这里只提供 HandlePacket 供那边调用，避免重复 hook SendMsg。
bool HandlePacket(void* proto, std::string* error) {
  if (!g_opt.enabled || g_created.empty() || proto == nullptr) return false;
  void* klass = ObjClass(proto);
  const char* ns = T().class_get_namespace != nullptr ? T().class_get_namespace(klass) : nullptr;
  const char* name = T().class_get_name != nullptr ? T().class_get_name(klass) : nullptr;
  if (ns == nullptr || name == nullptr || std::strcmp(ns, "Protocal.Cs") != 0) return false;
  if (std::strcmp(name, "CSWearPet") == 0 || std::strcmp(name, "CSLvUpHero") == 0 ||
      std::strcmp(name, "CSSkillStart") == 0 || std::strcmp(name, "SkillTimelinePosInfo") == 0) {
    const char* prop = std::strcmp(name, "CSLvUpHero") == 0   ? "heroId"
                       : std::strcmp(name, "CSWearPet") == 0  ? "heroGuid"
                       : std::strcmp(name, "CSSkillStart") == 0 ? "unitId"
                                                                : "uuid";
    return !MapGuid(proto, prop, nullptr);
  }
  if (std::strcmp(name, "CSQuickChangeGroup") == 0 || std::strcmp(name, "CSChangeGroupIndex") == 0) {
    return !Group(proto, std::strcmp(name, "CSQuickChangeGroup") == 0);
  }
  if (std::strcmp(name, "CSSwitchGroupControl") == 0) {
    void* type_box = GetProp(proto, "type", "System.UInt32");
    const std::uint32_t type = (std::uint32_t)BoxI32(type_box);
    const std::uint64_t control = BoxU64(GetProp(proto, "control", "System.UInt64"));
    bool is_virtual = false;
    for (auto& c : g_created) is_virtual = is_virtual || c.guid == control;
    for (auto& f : g_formations) if (f.type == type) f.control = is_virtual ? control : 0;
    return !MapGuid(proto, "control", nullptr);
  }
  if (std::strcmp(name, "SwitchGroupControlEnd") == 0) return !MapGuid(proto, "uuid", nullptr);
  if (std::strcmp(name, "MoveMsg") == 0) {
    void* moves = GetProp(proto, "moves", "@ref");
    void* cnt_m = moves != nullptr ? FindMethodSig(ObjClass(moves), "get_Count", nullptr, 0, "System.Int32", false) : nullptr;
    const int n = cnt_m != nullptr ? BoxI32(InvokeBoxed(cnt_m, moves, nullptr)) : 0;
    void* item_m = moves != nullptr ? FindMethodSig(ObjClass(moves), "get_Item", (const char*[]){"System.Int32"}, 1, "@ref", false) : nullptr;
    for (int i = 0; i < n && i < 4096; ++i) {
      void* ia[1] = {&i};
      if (!MapGuid(InvokeBoxed(item_m, moves, ia), "uuid", nullptr)) return true;
    }
    return false;
  }
  if (std::strcmp(name, "CSDamageText") == 0) {
    if (!MapGuid(proto, "attackUid", nullptr)) return true;
    return false;
  }
  if (std::strcmp(name, "CSDamageDoge") == 0) {
    if (!MapGuid(proto, "attackUid", nullptr)) return true;
    if (!MapGuid(proto, "unitId", nullptr)) return true;
    return false;
  }
  if (std::strcmp(name, "CSBattleInfo") == 0) {
    void* skill = GetProp(proto, "skillInfo", "@ref");
    if (skill != nullptr) {
      const std::uint64_t tar = BoxU64(GetProp(skill, "tarId", "System.UInt64"));
      for (auto& c : g_created) if (c.guid == tar) return true;
    }
    void* buff = GetProp(proto, "elementInfo", "@ref");
    if (buff != nullptr && !MapGuid(buff, "tarId", nullptr)) return true;
    void* hurt = GetProp(proto, "hurtInfo", "@ref");
    if (hurt != nullptr) {
      if (!MapGuid(hurt, "fromId", nullptr)) return true;
      if (!MapGuid(hurt, "tarId", nullptr)) return true;
    }
    void* entity = GetProp(proto, "entityInfo", "@ref");
    if (entity != nullptr && !MapGuid(entity, "tarId", nullptr)) return true;
    return false;
  }
  if (error != nullptr) error->clear();
  return false;
}

}  // namespace

bool EnsureBindings() {
  if (!g_bound) {
    const uint64_t now = NowMs();
    if (now < g_next_try.exchange(now + 2000)) return false;
  }
  if (g_bound) {
    if (!g_extras_ok && OnGameThread()) ResolveExtras();
    return g_bound;
  }
  if (!api::Ready()) return false;
  if (!OnGameThread()) return false;
  if (!Bind()) return false;
  ResolveExtras();
  return g_bound;
}

// PC 2515-2527 Set(unlockAllHeroes)
bool SetEnabled(bool on, std::string* error) {
  if (error != nullptr) error->clear();
  if (!EnsureBindings()) {
    if (error != nullptr) *error = Reason();
    return false;
  }
  if (!OnGameThread()) {
    if (error != nullptr) *error = "全角色解锁必须在游戏线程执行（等下一次游戏帧）";
    return false;
  }
  if (on == g_opt.enabled) return true;
  if (on) {
    if (!g_formation_hook.Installed()) {
      std::string install_error;
      void* original = nullptr;
      if (!g_formation_hook.Install(kibo::hook::DefaultApi(), v.sync_formation_target,
                                    reinterpret_cast<void*>(&FormationDetour), &original,
                                    install_error)) {
        LogOnce("allhero.hook.install.fail",
                "[Kibo/allhero] hook 安装失败：%s（建议：确认 RVA 表含 FormationManager::SyncMyPlayerFormationData）",
                install_error.c_str());
        if (error != nullptr) *error = "编队 hook 安装失败：" + install_error;
        return false;
      }
      LOGI("[Kibo/allhero] hook 安装成功 target=%p trampoline=%p mi=%p", v.sync_formation_target,
           original, g_formation_hook.MethodInfo());
    }
    g_opt.enabled = true;
    std::string build_error;
    if (!Build(&build_error)) {
      g_opt.enabled = false;
      LogOnce("allhero.build.fail", "[Kibo/allhero] 开启失败：%s（已回滚）", build_error.c_str());
      if (error != nullptr) *error = build_error;
      return false;
    }
    LOGI("[Kibo/allhero] 开启：虚拟记录=%zu，已拥有=%zu，lv=%u rank=%u star=%u grade=%u",
         g_created.size(), g_owned.size(), g_opt.level, g_opt.rank, g_opt.star, g_opt.grade);
    return true;
  }
  g_opt.enabled = false;
  std::string ignored;
  RestoreAll(&ignored);
  if (g_formation_hook.Enabled()) {
    std::string disable_error;
    if (!g_formation_hook.Disable(disable_error)) {
      LogOnce("allhero.hook.disable.fail", "[Kibo/allhero] hook 停用失败：%s", disable_error.c_str());
    }
  }
  LOGI("[Kibo/allhero] 关闭：记录已回滚（hook 停用=%d）", g_formation_hook.Enabled() ? 0 : 1);
  return true;
}

void Tick(uint64_t now_ms) {
  if (!g_opt.enabled) return;
  static uint64_t next = 0;
  if (now_ms < next) return;
  next = now_ms + 2000;
  std::string error;
  if (!Build(&error)) {
    LogOnce("allhero.build.retry", "[Kibo/allhero] 重试构建失败：%s", error.c_str());
  }
}

bool Ready() {
  // 块 2/3 已移植：绑定 + HeroData 字段偏移都就绪才报可用（PC Available 1372 同义）。
  return g_bound && g_extras_ok;
}

const char* Reason() {
  static thread_local char buf[900];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_missing.empty()) {
      std::snprintf(buf, sizeof(buf), "block1 绑定了失败（缺 %s）", g_missing.c_str());
      return buf;
    }
  }
  if (!g_bound) return "全角色解锁：绑定尚未解析（需游戏线程，失败原因见 [Kibo/allhero] 日志）";
  return "全角色解锁：块 1（绑定+契约）已就绪，块 2/3（虚拟 HeroData 创建、SyncMyPlayerFormationData hook、RestoreFormations）未移植";
}

}  // namespace unlock_allheroes
}  // namespace world
}  // namespace kibo

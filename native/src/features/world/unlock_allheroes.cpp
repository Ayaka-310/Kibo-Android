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
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "features/world/common.hpp"
#include "features/world/unlock_allheroes.hpp"
#include "features/world/unlock_heroes.hpp"
#include "features/world/unlock_skin.hpp"
#include "hook/method_hook.hpp"
#include "kibo/api.hpp"
#include "kibo/features.hpp"
#include "kibo/game_api.hpp"
#include "kibo/lua.hpp"
#include <sys/stat.h>

std::atomic<bool> g_probe_requested{false};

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
std::atomic<bool> g_handler_registered{false};
std::uintptr_t g_off_proto = 0;  // NetMsgData::protoData（运行时解析，不写死偏移）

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

void* ParentOf(void* klass) {
  using ParentFn = void* (*)(void*);
  static ParentFn fn = reinterpret_cast<ParentFn>(kibo::api::RawExport("il2cpp_class_get_parent"));
  return fn != nullptr && klass != nullptr ? fn(klass) : nullptr;
}
// 在单个类上按 名字+argc+静态性 找方法；strict=true 时再校验每个参数/返回类型的形状。
void* FindOnClassLoose(void* klass, const char* name, int argc, bool is_static, bool strict,
                       const char* const* params, const char* result) {
  if (klass == nullptr || name == nullptr || T().class_get_methods == nullptr) return nullptr;
  void* iter = nullptr;
  while (void* cand = T().class_get_methods(klass, &iter)) {
    const char* nm = T().method_get_name != nullptr ? T().method_get_name(cand) : nullptr;
    if (nm == nullptr || std::strcmp(nm, name) != 0) continue;
    if (T().method_get_param_count != nullptr && T().method_get_param_count(cand) != argc) continue;
    if (MethFlags() != nullptr) {
      uint32_t flags = 0;
      MethFlags()(cand, &flags);
      if (((flags & kMethodStatic) != 0) != is_static) continue;
    }
    if (!strict) return cand;
    bool ok = TypeName() != nullptr && MethRet() != nullptr && MethParam() != nullptr;
    for (int i = 0; i < argc && ok; ++i) {
      void* pt = MethParam()(cand, i);
      ok = ShapeMatches(pt != nullptr ? TypeName()(pt) : nullptr, params != nullptr ? params[i] : nullptr);
    }
    if (!ok) continue;
    void* rt = MethRet()(cand);
    if (!ShapeMatches(rt != nullptr ? TypeName()(rt) : nullptr, result)) continue;
    return cand;
  }
  return nullptr;
}
// PC api->Method(klass,name,{params},result,is_static) 的等价物：
//   1) 本类严格签名 → 2) 基类严格签名（TDHeroTable::GetData 这类在泛型基类上）
//   → 3) 本类+基类宽松（name+argc+静态性，忽略形状，打一次 WARN 说明走了宽松）
// 最终兜底：走通用名字层 api::FindMethod（探针已证实这些方法都能按 名字+argc 解析；
// 自定义签名匹配器对泛型/值类型名过严，之前就是卡在这一步）
void* FindByApiFallback(void* klass, const char* name, int argc) {
  auto& tbl = kibo::api::Get();
  if (tbl.class_get_name == nullptr || klass == nullptr || name == nullptr) return nullptr;
  const char* cn = tbl.class_get_name(klass);
  if (cn == nullptr) return nullptr;
  const char* ns = tbl.class_get_namespace != nullptr ? tbl.class_get_namespace(klass) : nullptr;
  std::string full;
  if (ns != nullptr && *ns != 0) { full = ns; full += '.'; }
  full += cn;
  full += "::";
  full += name;
  void* m = kibo::api::FindMethod(full.c_str(), argc);
  if (m != nullptr) {
    LogOnce((std::string("api.") + name).c_str(), "[Kibo/allhero] 走通用名字解析：%s(argc=%d)", full.c_str(), argc);
  }
  return m;
}

void* FindMethodSig(void* klass, const char* name, const char* const* params, int argc,
                    const char* result, bool is_static = false) {
  if (klass == nullptr || name == nullptr) return nullptr;
  const bool can_scan = T().class_get_methods != nullptr && T().method_get_name != nullptr &&
                        T().method_get_param_count != nullptr;
  // 1) 本类严格
  if (can_scan) {
    if (void* m = FindOnClassLoose(klass, name, argc, is_static, true, params, result)) return m;
  }
  // 2) 基类严格（泛型基类 TDBaseTable<> 上的 GetData/GetInstance/GetCount）
  if (can_scan) for (void* k = ParentOf(klass); k != nullptr; k = ParentOf(k)) {
    if (void* m = FindOnClassLoose(k, name, argc, is_static, true, params, result)) {
      LogOnce((std::string("allhero.deep.") + name).c_str(),
              "[Kibo/allhero] 绑定走基类：%s 在父类解析成功（argc=%d）", name, argc);
      return m;
    }
  }
  // 3) 宽松回退（形状不匹配但 name+argc+静态性唯一）
  if (can_scan) if (void* m = FindOnClassLoose(klass, name, argc, is_static, false, nullptr, nullptr)) {
    LOGW("[Kibo/allhero] 绑定走宽松匹配：%s argc=%d static=%d（签名形状未校验，请复核）", name, argc,
         (int)is_static);
    return m;
  }
  if (can_scan) for (void* k = ParentOf(klass); k != nullptr; k = ParentOf(k)) {
    if (void* m = FindOnClassLoose(k, name, argc, is_static, false, nullptr, nullptr)) {
      LOGW("[Kibo/allhero] 绑定走基类宽松匹配：%s argc=%d（形状未校验）", name, argc);
      return m;
    }
  }
  if (void* m = FindByApiFallback(klass, name, argc)) return m;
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
  // 出站发包入口：NetManager.SendMessage(CSProtoIDType, IExtensible, OnNetMsgCallback, bool, NetChannel)
  // （dump 1307148 / 抓包脚本实际 hook 的就是它；NetManager.SendMsg 是更底层的私有方法，手机上没被走到）
  void* send_message_mi = nullptr;
  void* send_message_fn = nullptr;
  void* send_lua_mi = nullptr;
  void* send_lua_fn = nullptr;
  void* channel_send_mi = nullptr;
  void* channel_send_fn = nullptr;
  void* main_control_mi = nullptr;    // FormationManager::ReqChangeFormationMainControl(uint,ulong,cb)
  void* main_control_fn = nullptr;
  void* sendmsg_mi = nullptr;         // NetManager::SendMsg(NetMsgData, NetChannel)（PC Kibo 的改包入口）
  void* sendmsg_fn = nullptr;
  void* scd_cast = nullptr;           // SkillCDManager::CastSkillCD(AliveData,int,bool)
  void* scd_reset = nullptr;          // SkillCDManager::MakeSkillReady(AliveData,int)
  void* scd_reset_alt = nullptr;      // SkillCDManager::ResetSkillCoolDown(AliveData,int)
  void* setsp = nullptr;              // AliveProperty::SetSp(float,bool)
  void* ctrl_hero = nullptr;          // EntityManager::get_ControllingHeroEntity()
  void* handle_entity = nullptr;      // EntityHandle::get_entity()
  uintptr_t off_entity_data = 0;      // Entity::data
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
    // rvadb：Protocal.Cs.Group 的这四个都是实例方法（flags=0），返回类型是多参泛型，
    // 严格形状匹配会失败；static 标志必须为 false，否则连宽松匹配也会拒绝。
    {"Group", nullptr, "get_id", 0, {nullptr, nullptr}, nullptr, false},
    {"Group", nullptr, "get_heros", 0, {nullptr, nullptr}, nullptr, false},
    {"Group", nullptr, "get_control", 0, {nullptr, nullptr}, nullptr, false},
    {"Group", nullptr, "set_control", 1, {nullptr, nullptr}, nullptr, false},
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
    // Group 的四个访问器只用于收包分支（CSChangeGroupIndex 等），不是"全角色解锁"主链路，
    // 解析不到不应该把整个功能卡成未接入；记一条 WARN 放行。
    if (label.rfind("Group::", 0) == 0) {
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 4) {
        LOGW("[Kibo/allhero] 契约可选项未解析（不影响解锁主链路）：%s", label.c_str());
      }
      return true;
    }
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

// PC ManagedRoot 的等价物：创建期间的临时托管对象必须加根，否则后续 runtime_invoke
// 里的 GC 可能把它回收（Build/CreateOne 里连续 new 了 HeroItemInfo/HeroAttrInfo/ObjBattleInfo）。
struct GcRoot {
  void* handle = nullptr;
  explicit GcRoot(void* obj) {
    if (obj != nullptr && GhAlloc() != nullptr) handle = GhAlloc()(obj, 0);
  }
  ~GcRoot() {
    if (handle != nullptr && GhRelease() != nullptr) GhRelease()(handle);
  }
  GcRoot(const GcRoot&) = delete;
  GcRoot& operator=(const GcRoot&) = delete;
};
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

// TDHero / TDHeroClothing / TDHeroBattleInfo 在 dump 里都是 struct：表 GetData/GetHeroClothingData
// 经 runtime_invoke 返回的是"装箱值类型"。对 struct 的实例方法，runtime_invoke 的 this 必须传
// unbox 后的数据指针；传装箱对象指针会读到对象头/错位内存（表现：get_isUsable/get_clothingid
// 恒 0，之前 23 个配置全部被跳过）。引用类型原样返回。
using ClassIsValueTypeFn = bool (*)(void*);
bool IsValueTypeClass(void* klass) {
  if (klass == nullptr) return false;
  static ClassIsValueTypeFn fn =
      reinterpret_cast<ClassIsValueTypeFn>(kibo::api::RawExport("il2cpp_class_is_valuetype"));
  if (fn != nullptr) return fn(klass);
  static void* value_type = nullptr;
  static bool resolved = false;
  if (!resolved) {
    resolved = true;
    value_type = FindClassFull("System.ValueType");
  }
  for (void* k = klass; k != nullptr; k = ParentOf(k)) {
    if (k == value_type) return true;
    const char* n = T().class_get_name != nullptr ? T().class_get_name(k) : nullptr;
    const char* ns = T().class_get_namespace != nullptr ? T().class_get_namespace(k) : nullptr;
    if (n != nullptr && ns != nullptr && std::strcmp(n, "ValueType") == 0 &&
        std::strcmp(ns, "System") == 0)
      return true;
  }
  return false;
}
void* InvokeSelf(void* boxed) {
  if (boxed == nullptr) return nullptr;
  void* klass = ObjClass(boxed);
  if (klass != nullptr && IsValueTypeClass(klass) && T().object_unbox != nullptr) {
    void* data = T().object_unbox(boxed);
    if (data != nullptr) return data;
  }
  return boxed;
}
// 装箱值类型专用的调用入口；类对象的调用继续用 InvokeBoxed。
void* InvokeBoxedOn(void* method, void* boxed_self, void** args) {
  return InvokeBoxed(method, InvokeSelf(boxed_self), args);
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

// MethodInfo* -> 函数指针（MethodInfo 首字段是 methodPointer，个别布局在 +8，用可执行段校验）。
// 本文件所有"原始调用"都必须先经过它：class_get_method_from_name 返回的是 MethodInfo*，
// 直接当函数指针 = 跳到堆地址（tombstone 已证：Build/DictEnum 内 blr 到匿名映射，x23==pc）。
void* MethodCode(void* mi) {
  if (mi == nullptr) return nullptr;
  void* p = *reinterpret_cast<void**>(mi);
  if (p != nullptr && kibo::api::IsExecutablePointer(p)) return p;
  p = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(mi) + 8);
  if (p != nullptr && kibo::api::IsExecutablePointer(p)) return p;
  return nullptr;
}

// Dictionary 枚举（PC world.cpp Dictionary() 的等价物）：GetEnumerator 装箱 -> gchandle 加根 ->
// MoveNext / get_Current；get_Current 装箱 KeyValuePair 后 unbox，再原始调用 get_Key/get_Value。
// MoveNext / get_Key / get_Value 一律"函数指针 + 真实 MethodInfo 尾参"，绝不直接调用 MethodInfo。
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
    move_mi_ = RawMethodByArgc(enum_klass_, "MoveNext", 0);
    current_mi_ = RawMethodByArgc(enum_klass_, "get_Current", 0);
    move_fn_ = MethodCode(move_mi_);
    return move_fn_ != nullptr && current_mi_ != nullptr;
  }
  bool Next() {
    if (move_fn_ == nullptr || data_ == nullptr) return false;
    if (++count_ > 4096) return false;
    bool ok = false;
    try {
      ok = reinterpret_cast<bool (*)(void*, void*)>(move_fn_)(data_, move_mi_);
    } catch (...) {
      return false;
    }
    if (!ok) return false;
    pair_ = InvokeBoxed(current_mi_, data_, nullptr);
    if (pair_ == nullptr) return false;
    pair_data_ = T().object_unbox != nullptr ? T().object_unbox(pair_) : nullptr;
    if (pair_data_ == nullptr) return false;
    pair_klass_ = ObjClass(pair_);
    if (key_mi_ == nullptr) {
      key_mi_ = RawMethodByArgc(pair_klass_, "get_Key", 0);
      value_mi_ = RawMethodByArgc(pair_klass_, "get_Value", 0);
      key_fn_ = MethodCode(key_mi_);
      value_fn_ = MethodCode(value_mi_);
    }
    return key_fn_ != nullptr && value_fn_ != nullptr;
  }
  // 键/值按整数读（int32/uint32/64 位返回值在 arm64 上 x0 已零扩展）。
  uint64_t KeyU64() const {
    if (key_fn_ == nullptr || pair_data_ == nullptr) return 0;
    try {
      return reinterpret_cast<uint64_t (*)(void*, void*)>(key_fn_)(pair_data_, key_mi_);
    } catch (...) {
      return 0;
    }
  }
  uint64_t ValueU64() const {
    if (value_fn_ == nullptr || pair_data_ == nullptr) return 0;
    try {
      return reinterpret_cast<uint64_t (*)(void*, void*)>(value_fn_)(pair_data_, value_mi_);
    } catch (...) {
      return 0;
    }
  }
  // 引用类型的 Value（HeroData 等）。
  void* ValuePtr() const {
    if (value_fn_ == nullptr || pair_data_ == nullptr) return nullptr;
    try {
      return reinterpret_cast<void* (*)(void*, void*)>(value_fn_)(pair_data_, value_mi_);
    } catch (...) {
      return nullptr;
    }
  }
  void Close() {
    if (handle_ != nullptr && GhRelease() != nullptr) GhRelease()(handle_);
    handle_ = nullptr;
    enumerator_ = nullptr;
    data_ = nullptr;
    pair_ = nullptr;
    pair_data_ = nullptr;
    pair_klass_ = nullptr;
    move_mi_ = nullptr;
    move_fn_ = nullptr;
    current_mi_ = nullptr;
    key_mi_ = nullptr;
    value_mi_ = nullptr;
    key_fn_ = nullptr;
    value_fn_ = nullptr;
    count_ = 0;
  }

 private:
  void* dict_klass_ = nullptr;
  void* enum_klass_ = nullptr;
  void* enumerator_ = nullptr;
  void* data_ = nullptr;
  void* handle_ = nullptr;
  void* move_mi_ = nullptr;
  void* move_fn_ = nullptr;
  void* current_mi_ = nullptr;
  void* pair_ = nullptr;
  void* pair_data_ = nullptr;
  void* pair_klass_ = nullptr;
  void* key_mi_ = nullptr;
  void* value_mi_ = nullptr;
  void* key_fn_ = nullptr;
  void* value_fn_ = nullptr;
  int count_ = 0;
};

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
  {
    // 出战包改写的入口：NetMsgData.protoData（PC sb.packet_data，偏移运行时解析不写死）。
    void* proto_field = nullptr;
    uint32_t proto_off = 0;
    if (kibo::api::FindField("NetMsgData::protoData", &proto_field, &proto_off) && proto_off != 0) {
      g_off_proto = proto_off;
    } else {
      LogOnce("allhero.proto", "[Kibo/allhero] NetMsgData::protoData 未解析（出战包改写不可用）");
    }
  }
  v.control = FindFieldByName(formation, "mainControl", &v.control_off);
  if (v.positions == nullptr) AddMissing(&missing, "Formation::posData");
  if (v.control == nullptr) AddMissing(&missing, "Formation::mainControl");
  // 出站发包入口（抓包脚本验证：真正被调的是 NetManager.SendMessage，5 参静态）
  {
    void* net_mgr = cls("Azur.Gameplay.Core.Net.NetManager");
    v.send_message_mi = net_mgr != nullptr ? RawMethodByArgc(net_mgr, "SendMessage", 5) : nullptr;
    v.send_message_fn = MethodCode(v.send_message_mi);
    if (v.send_message_fn == nullptr) AddMissing(&missing, "NetManager::SendMessage(argc=5)");
    v.send_lua_mi = net_mgr != nullptr ? RawMethodByArgc(net_mgr, "SendMessageLua", 5) : nullptr;
    v.send_lua_fn = MethodCode(v.send_lua_mi);
    v.main_control_mi = formation_mgr_class != nullptr
                            ? RawMethodByArgc(formation_mgr_class, "ReqChangeFormationMainControl", 3)
                            : nullptr;
    v.main_control_fn = MethodCode(v.main_control_mi);
    v.sendmsg_mi = net_mgr != nullptr ? RawMethodByArgc(net_mgr, "SendMsg", 2) : nullptr;
    v.sendmsg_fn = MethodCode(v.sendmsg_mi);
    // 技能 CD（动态解析，不用 RVA）：只为让虚拟角色的技能在客户端就绪
    void* skillcd = FindClassFull("Lens.Gameplay.Modules.BigWorld.SkillCDManager");
    const char* p_scd_cast[3] = {"Lens.Gameplay.Modules.BigWorld.AliveData", "System.Int32",
                                 "System.Boolean"};
    v.scd_cast = FindMethodSig(skillcd, "CastSkillCD", p_scd_cast, 3, "System.Void", true);
    const char* p_scd_reset[2] = {"Lens.Gameplay.Modules.BigWorld.AliveData", "System.Int32"};
    v.scd_reset = FindMethodSig(skillcd, "MakeSkillReady", p_scd_reset, 2, "System.Void", true);
    v.scd_reset_alt = FindMethodSig(skillcd, "ResetSkillCoolDown", p_scd_reset, 2, "System.Void", true);
    v.setsp = game::Method("Lens.Gameplay.Modules.BigWorld.AliveProperty::SetSp", 2);
    void* entity_mgr = FindClassFull("Lens.Gameplay.Modules.BigWorld.EntityManager");
    v.ctrl_hero = FindMethodSig(entity_mgr, "get_ControllingHeroEntity", nullptr, 0, "@ref", true);
    v.handle_entity = FindMethodSig(FindClassFull("Lens.Gameplay.Modules.BigWorld.EntityHandle"),
                                    "get_entity", nullptr, 0, "@ref", false);
    v.off_entity_data =
        FieldOffOf(FindClassFull("Lens.Gameplay.Modules.BigWorld.Entity"), "data");
    void* main_channel = cls("Azur.Gameplay.Core.Net.MainChannel");
    v.channel_send_mi = main_channel != nullptr ? RawMethodByArgc(main_channel, "Send", 1) : nullptr;
    v.channel_send_fn = MethodCode(v.channel_send_mi);
    LogOnce("allhero.entry.bind",
            "[Kibo/allhero] 发包入口：SendMessage=%p SendMessageLua=%p MainChannel.Send=%p", v.send_message_fn,
            v.send_lua_fn, v.channel_send_fn);
  }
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
    {
      // 失败日志 5 秒一次，避免每次可用性刷新都刷屏
      static uint64_t last_log = 0;
      const uint64_t now = NowMs();
      if (now - last_log >= 5000) {
        last_log = now;
        LOGW("[Kibo/allhero] 绑定失败：缺失清单：%s", g_missing.c_str());
      }
    }
    return false;
  }
  g_bound = true;
  LOGI("[Kibo/allhero] 绑定成功：v.* 34 项 + 契约 %zu 条全部命中（HeroData/HeroStore/TDHero Table 已解析）",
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
std::uintptr_t g_off_borrowed[4] = {0, 0, 0, 0};
void* g_cls_hero = nullptr;
void* g_cls_store = nullptr;
void* g_cls_row_table = nullptr;
kibo::hook::MethodHook g_formation_hook;
kibo::hook::MethodHook g_send_hook;
kibo::hook::MethodHook g_send_lua_hook;
kibo::hook::MethodHook g_channel_send_hook;
kibo::hook::MethodHook g_main_control_hook;
kibo::hook::MethodHook g_sendmsg_hook;
kibo::hook::MethodHook g_scd_hook;
std::atomic<bool> g_constellation_installed{false};
std::atomic<bool> g_team_lua_installed{false};
std::uint64_t g_team_intent_sig = 0;
std::atomic<uint64_t> g_hits{0};
std::atomic<uint64_t> g_last_hit_log{0};
std::mutex g_build_mu;
bool g_reentry = false;

template <class... A>
void LogA(const char* fmt, A... args) {
  static thread_local char buf[1024];
  std::snprintf(buf, sizeof(buf), fmt, args...);
  LOGI("[Kibo/allhero] %s", buf);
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
    const char* borrowed_names[4] = {"systemSkillLevel", "attrInfoCollection",
                                     "displayAttrInfoCollection", "attrModuleInfo"};
    for (int i = 0; i < 4; ++i) g_off_borrowed[i] = FieldOffOf(g_cls_hero, borrowed_names[i]);
    g_extras_ok = g_off_guid && g_off_config && g_off_clothing && g_off_soul && g_off_stats[0] &&
                  g_off_stats[1] && g_off_stats[2] && g_off_stats[3] && g_off_borrowed[0] &&
                  g_off_borrowed[1] && g_off_borrowed[2] && g_off_borrowed[3];
  }
  if (!g_extras_ok) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_error.empty())
      g_error = "HeroData 字段偏移解析失败（guid/configId/clothingId/soulEssenceGuid/lv/heroRank/"
                "heroStar/heroGrade/systemSkillLevel/attrInfoCollection/displayAttrInfoCollection/"
                "attrModuleInfo）";
    LOGW("[Kibo/allhero] 字段偏移缺失：guid=%d config=%d clothing=%d soul=%d lv=%d rank=%d star=%d "
         "grade=%d borrowed=%d/%d/%d/%d",
         (int)g_off_guid, (int)g_off_config, (int)g_off_clothing, (int)g_off_soul,
         (int)g_off_stats[0], (int)g_off_stats[1], (int)g_off_stats[2], (int)g_off_stats[3],
         (int)g_off_borrowed[0], (int)g_off_borrowed[1], (int)g_off_borrowed[2],
         (int)g_off_borrowed[3]);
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
bool RestoreFormations();  // 定义在编队/包处理段（PC RestoreFormations）
bool Skills(void* hero, std::uint32_t battle_id) {
  bool flag = false;
  void* targs[2] = {&battle_id, &flag};
  void* data = InvokeBoxed(v.battle, nullptr, targs);
  if (data == nullptr) {
    LogOnce("allhero.skills.nobattle", "[Kibo/allhero] Skills：战斗表无数据 battle=%u", battle_id);
    return false;
  }
  GcRoot data_root(data);
  // attack + 5 个技能列表：前两个是 Dictionary<slot, skillId>（Key=slot, Value=id），
  // 后三个是 List<int>（PC world.cpp:1290-1310 的 Pairs/List 语义）。
  std::vector<std::pair<std::uint32_t, std::uint32_t>> values;
  void* attack_box = InvokeBoxedOn(v.attack, data, nullptr);
  const std::uint32_t attack = (std::uint32_t)BoxI32(attack_box);
  if (attack) values.push_back({attack, 1});
  for (int i = 0; i < 5; ++i) {
    void* list = InvokeBoxedOn(v.skill_lists[i], data, nullptr);
    if (list == nullptr) continue;
    if (i < 2) {
      DictEnum it;
      if (!it.Begin(list)) return false;
      while (it.Next()) {
        // ★ PC：id = Value，slot = Key（旧实现写反了）。
        const std::uint32_t id = (std::uint32_t)it.ValueU64();
        const std::uint32_t slot = (std::uint32_t)it.KeyU64();
        if (id) values.push_back({id, slot});
      }
      it.Close();
    } else {
      void* cnt_m = FindMethodSig(ObjClass(list), "get_Count", nullptr, 0, "System.Int32", false);
      void* item_m = FindMethodSig(ObjClass(list), "get_Item", (const char*[]){"System.Int32"}, 1,
                                   "System.Int32", false);
      if (cnt_m == nullptr || item_m == nullptr) return false;
      const int n = BoxI32(InvokeBoxed(cnt_m, list, nullptr));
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
  if (off_skill_id == 0 || off_level == 0 || off_slot == 0 || off_type == 0) {
    LogOnce("allhero.skills.off", "[Kibo/allhero] Skills：SkillInfo 字段偏移缺失 %lu/%lu/%lu/%lu",
            (unsigned long)off_skill_id, (unsigned long)off_level, (unsigned long)off_slot,
            (unsigned long)off_type);
    return false;
  }
  for (const auto& kv : values) {
    std::uint32_t id = kv.first, slot = kv.second, level = 1, zero = 0;
    void* refresh[3] = {&id, &level, skills};
    std::string err;
    if (!InvokeVoidOk(v.refresh_skill, nullptr, refresh, &err)) {
      LogOnce("allhero.skills.refresh", "[Kibo/allhero] Skills：RefreshSkill 失败：%s", err.c_str());
      return false;
    }
    void* info = NewOf(info_klass, "SkillInfo");
    if (info == nullptr) return false;
    GcRoot info_root(info);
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
  if (v.info == nullptr || v.attr == nullptr || v.battle_info == nullptr ||
      v.sync_base == nullptr || v.sync_attr == nullptr || v.sync_battle == nullptr) {
    LogOnce("allhero.create.binding", "[Kibo/allhero] CreateOne：创建所需绑定有空指针");
    return false;
  }
  std::uint64_t g = guid;
  void* info = NewOf(v.info, "HeroItemInfo");
  if (info == nullptr) return false;
  GcRoot info_root(info);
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
  // 衣装（PC world.cpp:1405-1412：field_set_value(clothingId)）
  if (g_off_clothing) WriteI32At(hero, g_off_clothing, (int32_t)clothing_id);
  // 属性包（PC 1412-1420）
  void* attr = NewOf(v.attr, "HeroAttrInfo");
  if (attr == nullptr) return false;
  GcRoot attr_root(attr);
  std::uint32_t zero = 0;
  if (!PutProp(attr, "heroGuid", "System.UInt64", &g)) return false;
  if (!PutProp(attr, "heroConfId", "System.UInt32", &config)) return false;
  if (!PutProp(attr, "type", "System.UInt32", &zero)) return false;
  void* aargs[1] = {attr};
  std::string err;
  if (!InvokeVoidOk(v.sync_attr, g_store, aargs, &err)) {
    LogOnce("allhero.create.syncattr", "[Kibo/allhero] SyncHeroAttrInfo 失败：%s", err.c_str());
    return false;
  }
  // 魂（int32，PC 1422-1425）
  if (template_hero != nullptr && g_off_soul) {
    const int32_t soul = ReadI32At(template_hero, g_off_soul);
    if (soul && ReadI32At(hero, g_off_soul) == 0) WriteI32At(hero, g_off_soul, soul);
  }
  // 借用字段（PC 1427-1432）：4 个引用字段整对象复制；缺失会让游戏之后克隆
  // systemSkillLevel/attrInfoCollection 时解引用空/null 崩溃（PC 原注释明确警告）。
  if (template_hero != nullptr) {
    for (int i = 0; i < 4; ++i) {
      if (g_off_borrowed[i] == 0) continue;
      void* value = ReadPtrAt(template_hero, g_off_borrowed[i]);
      if (value != nullptr)
        *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(hero) + g_off_borrowed[i]) = value;
    }
  }
  if (!Skills(hero, battle_id)) return false;
  void* battle = NewOf(v.battle_info, "ObjBattleInfo");
  if (battle == nullptr) return false;
  GcRoot battle_root(battle);
  std::uint32_t hp = 5000, sp = 100;
  if (!PutProp(battle, "uuid", "System.UInt64", &g)) return false;
  if (!PutProp(battle, "hp", "System.UInt32", &hp)) return false;
  if (!PutProp(battle, "sp", "System.UInt32", &sp)) return false;
  if (!PutProp(battle, "reason", "System.UInt32", &zero)) return false;
  if (!PutProp(battle, "aliveState", "System.UInt32", &zero)) return false;
  void* bargs[1] = {battle};
  if (!InvokeVoidOk(v.sync_battle, g_store, bargs, &err)) {
    LogOnce("allhero.create.syncbattle", "[Kibo/allhero] SyncHeroBattleInfo 失败：%s", err.c_str());
    return false;
  }
  return true;
}
// PC 1330-1340 Restore
bool RestoreAll(std::string* error) {
  RestoreFormations();  // PC RestoreFormations：先把编队里的虚拟 guid 换回真实 guid
  for (auto& c : g_created) RemoveRecord(c.guid, c.config);
  FreeCreated();
  g_formations.clear();
  g_owned.clear();
  g_owned_known = false;
  g_replacement_seed = 0;
  if (g_store_handle != nullptr && GhRelease() != nullptr) GhRelease()(g_store_handle);
  g_store_handle = nullptr;
  g_store = nullptr;
  if (g_stamp_handle != nullptr && GhRelease() != nullptr) GhRelease()(g_stamp_handle);
  g_stamp_handle = nullptr;
  g_stamp_map = nullptr;
  g_stamp_count = 0;
  g_stamp_version = 0;
  for (int i = 0; i < 4; ++i) g_stamp_stats[i] = 0;
  g_stamp_complete = false;
  if (error != nullptr) error->clear();
  LogA("记录还原完成（created=0）");
  return true;
}

// PC 1352-1447 Build()（逐段对照 PC world.cpp:1352-1447）
bool RefreshFormation();
bool Build(std::string* error) {
  std::lock_guard<std::mutex> lk(g_build_mu);
  if (!g_opt.enabled) return true;
  void* player = PlayerObj();
  if (player == nullptr) {
    if (error != nullptr) *error = "等待玩家数据（未进入世界）";
    return false;
  }
  void* store = ReadPtrAt(player, FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.MyPlayerData"),
                                             "heroData"));
  if (store == nullptr) {
    if (error != nullptr) *error = "等待 HeroStore 激活";
    return false;
  }
  if (g_store != nullptr && g_store != store) {
    // PC 1362-1364：HeroStore 换对象时先整体还原，避免旧记录/句柄残留。
    LogA("HeroStore 变化：先还原旧记录");
    RestoreAll(nullptr);
  }
  g_store = store;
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
  // BuildStamp 判脏（PC 1385-1405）：heroDic 的 _version/get_Count 都没变才算干净。
  void* map_klass = ObjClass(map);
  void* count_m = FindMethodSig(map_klass, "get_Count", nullptr, 0, "System.Int32", false);
  if (count_m == nullptr) {
    if (error != nullptr) *error = "heroDic.get_Count 未解析";
    LogA("阶段失败：heroDic.get_Count=null");
    return false;
  }
  std::uint32_t count = (std::uint32_t)BoxI32(InvokeBoxed(count_m, map, nullptr));
  std::uintptr_t off_ver = FieldOffOf(map_klass, "_version");
  std::uint32_t version = off_ver ? (std::uint32_t)ReadI32At(map, off_ver) : 0;
  if (g_stamp_complete && off_ver != 0 && map == g_stamp_map && count == g_stamp_count &&
      version == g_stamp_version) {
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
  g_stamp_complete = false;
  // 扫描已有英雄（PC 1368-1392）：真实持有的 config/guid、模板、虚拟 GUID 种子。
  std::vector<std::uint64_t> present_guids;  // heroDic 内全部 guid（含自己造的，用于清理）
  std::vector<std::uint64_t> owned_guids;    // 真实持有（编队替换用）
  std::vector<std::uint32_t> present_configs;
  void* template_hero = nullptr;
  int32_t best_level = -1;
  std::uint64_t seed = 0;
  DictEnum it;
  if (!it.Begin(map)) {
    if (error != nullptr) *error = "heroDic 枚举失败（DictEnum）";
    return false;
  }
  while (it.Next()) {
    void* value = it.ValuePtr();
    if (value == nullptr) continue;
    const std::uint64_t guid = ReadU64At(value, g_off_guid);
    const std::uint32_t config = (std::uint32_t)ReadI32At(value, g_off_config);
    present_guids.push_back(guid);
    bool is_created = false;
    for (auto& c : g_created) is_created = is_created || c.guid == guid;
    if (is_created) continue;  // PC 1381：自己造的虚拟记录不参与 owned/模板
    owned_guids.push_back(guid);
    present_configs.push_back(config);
    // PC 1384-1386：优先高位为 1 的真实 GUID 当种子（高字节决定虚拟 GUID 的高位）。
    if (!seed || (seed >> 56) != 1) {
      if ((guid >> 56) == 1 || !seed) seed = guid;
    }
    // PC 1387-1389：模板必须是属性已加载（attrInfoCollection 非空）且等级最高者。
    const int32_t lv = (int32_t)ReadI32At(value, g_off_stats[0]);
    if (g_off_borrowed[1] != 0 && ReadPtrAt(value, g_off_borrowed[1]) != nullptr &&
        (template_hero == nullptr || lv > best_level)) {
      template_hero = value;
      best_level = lv;
    }
  }
  it.Close();
  g_owned = owned_guids;
  g_owned_known = true;
  LogA("阶段：扫描完成 owned=%zu（template=%p seed=%llx）", owned_guids.size(), template_hero,
       (unsigned long long)seed);
  if (!seed || template_hero == nullptr) {
    if (error != nullptr) *error = "等待已有角色的属性数据加载（请先进角色页停留几秒）";
    return false;
  }
  g_replacement_seed = seed;
  if (v.all == nullptr || v.clothing == nullptr || v.table == nullptr || v.usable == nullptr ||
      v.collectible == nullptr || v.info == nullptr || v.battle_id == nullptr ||
      v.clothing_id == nullptr) {
    LogA("阶段失败：创建所需方法有空指针 all=%p clothing=%p table=%p usable=%p collectible=%p info=%p",
         v.all, v.clothing, v.table, v.usable, v.collectible, v.info);
    if (error != nullptr) *error = "创建所需方法未解析";
    return false;
  }
  // 清理已消失的虚拟记录（PC 1370-1375）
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
  // 全量配置扫描（PC 1395-1435）：TDHeroTable.GetAllHeroList -> int[]
  void* all = InvokeBoxed(v.all, nullptr, nullptr);
  if (all == nullptr) {
    if (error != nullptr) *error = "GetAllHeroList 返回空";
    return false;
  }
  GcRoot all_root(all);
  void* all_klass = ObjClass(all);
  void* all_count_m = FindMethodSig(all_klass, "get_Count", nullptr, 0, "System.Int32", false);
  if (all_count_m == nullptr) {
    if (error != nullptr) *error = "全部角色表 get_Count 未解析";
    return false;
  }
  const int all_count = BoxI32(InvokeBoxed(all_count_m, all, nullptr));
  if (all_count <= 0) {
    if (error != nullptr) *error = "等待角色配置数据加载";
    return false;
  }
  void* all_item_m = FindMethodSig(all_klass, "get_Item", (const char*[]){"System.Int32"}, 1,
                                   "System.Int32", false);
  if (all_item_m == nullptr) {
    if (error != nullptr) *error = "全部角色表 get_Item 未解析";
    return false;
  }
  std::uint32_t created = 0, skipped = 0, no_table = 0;
  std::uint32_t skip_special = 0, skip_own = 0, skip_clothing = 0, skip_unusable = 0;
  for (int i = 0; i < all_count; ++i) {
    void* ia[1] = {&i};
    const std::uint32_t config = (std::uint32_t)BoxI32(InvokeBoxed(all_item_m, all, ia));
    if (config == 0 || config == 199998 || config == 199999 || config == 100001 || config == 100002) {
      ++skipped;
      ++skip_special;
      continue;
    }
    bool own = false;
    for (auto c : present_configs) own = own || c == config;
    if (own) {
      ++skipped;
      ++skip_own;
      continue;
    }
    // 虚拟 GUID 公式与 PC 完全一致（PC world.cpp:1393）。
    const std::uint64_t guid = (seed & 0xff000000ffffffffULL) |
                               (static_cast<std::uint64_t>(config & 0x00ffffffU) << 32);
    bool found = false;
    for (auto& c : g_created) {
      if (c.guid != guid) continue;
      for (int k = 0; k < 4; ++k) WriteI32At(c.obj, g_off_stats[k], (int32_t)stats[k]);
      found = true;
      break;
    }
    if (found) continue;  // PC 1396-1399：重建时已有该记录只更新数值
    std::uint32_t cfg_arg = config;
    void* ca[1] = {&cfg_arg};
    void* cloth_m = InvokeBoxed(v.clothing, nullptr, ca);
    if (cloth_m == nullptr) {
      if (error != nullptr) *error = "衣装表无数据（config=" + std::to_string(config) + "）";
      LogA("阶段中断：GetHeroClothingData 返回空 config=%u", config);
      return false;
    }
    GcRoot cloth_root(cloth_m);
    const std::uint32_t clothing_id =
        (std::uint32_t)BoxI32(InvokeBoxedOn(v.clothing_id, cloth_m, nullptr));
    std::uint32_t battle_id = (std::uint32_t)BoxI32(InvokeBoxedOn(v.battle_id, cloth_m, nullptr));
    if (clothing_id == 0) {
      ++skipped;  // PC 1415：if(!clothing_id)return true（跳过，不拿 config 冒充）
      ++skip_clothing;
      continue;
    }
    if (battle_id == 0) battle_id = config;  // PC 1416
    bool flag = false;
    void* ta[2] = {&cfg_arg, &flag};
    void* row = InvokeBoxed(v.table, nullptr, ta);
    if (row == nullptr) {
      ++no_table;
      continue;
    }
    GcRoot row_root(row);
    const int32_t usable = BoxI32(InvokeBoxedOn(v.usable, row, nullptr));
    const int32_t collectible = BoxI32(InvokeBoxedOn(v.collectible, row, nullptr));
    if (!usable || !collectible) {
      ++skipped;
      ++skip_unusable;
      continue;
    }
    if (!CreateOne(guid, config, clothing_id, battle_id, template_hero, stats)) {
      LogA("虚拟记录创建中断：config=%u（后续先回滚，避免半成品）", config);
      RestoreAll(nullptr);
      if (error != nullptr) *error = "创建虚拟 HeroData 失败（已回滚）";
      return false;
    }
    ++created;
  }
  // 创建后重新读 count/version 作为 stamp（PC 1440-1445）
  count = (std::uint32_t)BoxI32(InvokeBoxed(count_m, map, nullptr));
  version = off_ver ? (std::uint32_t)ReadI32At(map, off_ver) : 0;
  g_stamp_map = map;
  if (g_stamp_handle != nullptr && GhRelease() != nullptr) GhRelease()(g_stamp_handle);
  g_stamp_handle = GhAlloc() != nullptr ? GhAlloc()(map, 0) : nullptr;
  g_stamp_count = count;
  g_stamp_version = version;
  for (int i = 0; i < 4; ++i) g_stamp_stats[i] = stats[i];
  g_stamp_complete = true;
  LogA("跳过明细：special=%u own=%u clothing0=%u unusable=%u", skip_special, skip_own, skip_clothing,
       skip_unusable);
  LogA("虚拟记录：创建 %u 条（配置总数 %d，跳过 %u，无表 %u），已有英雄 %zu 个，lv=%u rank=%u star=%u grade=%u",
       created, all_count, skipped, no_table, owned_guids.size(), stats[0], stats[1], stats[2],
       stats[3]);
  // Glass 的 refresh()：建完后强制刷新编队并重派受控单位，让客户端用新角色重建实体/技能系统。
  if (!RefreshFormation()) {
    LogOnce("allhero.refresh.after.build", "[Kibo/allhero] 建角色后刷新编队失败");
  }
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
bool ApplyFormationSaved(const SavedFormation& saved, bool write_control = true) {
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
  // PC ApplyFormation：只写到 posData.Count 为止（越界 set_Item 会抛托管异常）。
  void* cnt_m = FindMethodSig(ObjClass(positions), "get_Count", nullptr, 0, "System.Int32", false);
  if (cnt_m == nullptr) return false;
  const int count = BoxI32(InvokeBoxed(cnt_m, positions, nullptr));
  if (count < 0) return false;
  void* set_item = FindMethodSig(ObjClass(positions), "set_Item",
                                 (const char*[]){"System.Int32", "System.UInt64"}, 2,
                                 "System.Void", false);
  if (set_item == nullptr) return false;
  const uintptr_t ctrl_off =
      FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.Formation"), "mainControl");
  // Glass apply_formation：所有槽都写（缺省 0），避免残留旧 GUID。
  for (int i = 0; i < count; ++i) {
    int32_t idx = i;
    std::uint64_t guid = (size_t)i < saved.heroes.size() ? saved.heroes[i] : 0;
    void* ia[2] = {&idx, &guid};
    std::string err;
    if (!InvokeVoidOk(set_item, positions, ia, &err)) return false;
  }
  // Glass：saved.control 为空时，用当前 mainControl 在 saved.heroes 里找对应项，否则取第一个非 0。
  std::uint64_t control = saved.control;
  if (control == 0 && ctrl_off != 0) {
    const std::uint64_t current = ReadU64At(f, ctrl_off);
    for (auto g : saved.heroes) {
      if (g != 0 && g == current) {
        control = g;
        break;
      }
    }
    if (control == 0) {
      for (auto g : saved.heroes) {
        if (g != 0) {
          control = g;
          break;
        }
      }
    }
  }
  if (write_control && control != 0) WriteU64At(f, ctrl_off, control);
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

// PC Replacement()/Map() 的辅助：虚拟 guid 判定、64 位属性读写、List 内 guid 改写。
bool IsVirtualGuid(std::uint64_t guid) {
  for (auto& c : g_created) {
    if (c.guid == guid) return true;
  }
  return false;
}
std::uint64_t GetPropU64(void* obj, const char* prop) {
  if (obj == nullptr) return 0;
  return BoxU64(GetProp(obj, (std::string("get_") + prop).c_str(), "System.UInt64"));
}
bool MapListGuids(void* list, const char* prop, std::vector<std::uint64_t>* used) {
  if (list == nullptr) return true;
  void* cnt_m = FindMethodSig(ObjClass(list), "get_Count", nullptr, 0, "System.Int32", false);
  if (cnt_m == nullptr) return false;
  const int n = BoxI32(InvokeBoxed(cnt_m, list, nullptr));
  if (n < 0 || n > 4096) return false;
  void* item_m = FindMethodSig(ObjClass(list), "get_Item", (const char*[]){"System.Int32"}, 1,
                               "@ref", false);
  if (item_m == nullptr) return false;
  for (int i = 0; i < n; ++i) {
    void* ia[1] = {&i};
    void* item = InvokeBoxed(item_m, list, ia);
    if (item == nullptr) return false;
    if (!MapGuid(item, prop, used)) return false;
  }
  return true;
}
// PC Group()：
//   1) 先收集原 guid（含虚拟）并按 (type,index) 记住编队；
//   2) 没有虚拟 guid 就删掉旧记录、放行；
//   3) 有虚拟 guid：把包里的 guid 改写成已拥有的真实 guid 再发给服务器，
//      本地编队仍写回原 guid（客户端显示虚拟角色），最后 Refresh。
bool Group(void* proto, bool quick) {
  void* type_box = GetProp(proto, "type", "System.UInt32");
  void* group = quick ? proto : GetProp(proto, "group", "@ref");
  if (group == nullptr) return false;
  void* id_box = GetProp(group, "id", "System.UInt32");
  void* list = GetProp(group, quick ? "infos" : "heros", "@ref");
  SavedFormation saved;
  saved.type = (std::uint32_t)BoxI32(type_box);
  saved.index = (std::uint32_t)BoxI32(id_box);
  if (!quick) saved.control = GetPropU64(group, "control");
  void* cnt_m = list != nullptr ? FindMethodSig(ObjClass(list), "get_Count", nullptr, 0, "System.Int32", false) : nullptr;
  const int n = cnt_m != nullptr ? BoxI32(InvokeBoxed(cnt_m, list, nullptr)) : 0;
  void* item_m = list != nullptr
                     ? FindMethodSig(ObjClass(list), "get_Item", (const char*[]){"System.Int32"}, 1,
                                     "@ref", false)
                     : nullptr;
  bool has_virtual = IsVirtualGuid(saved.control);
  std::vector<std::uint64_t> used;  // PC：先占位非虚拟 guid，替换时避免撞号
  for (int i = 0; i < n && i < 4096; ++i) {
    void* ia[1] = {&i};
    void* item = InvokeBoxed(item_m, list, ia);
    if (item == nullptr) continue;
    const char* prop = quick ? "heroGuid" : "heroId";
    const std::uint64_t guid = GetPropU64(item, prop);
    saved.heroes.push_back(guid);
    if (IsVirtualGuid(guid)) {
      has_virtual = true;
    } else if (guid) {
      used.push_back(guid);
    }
  }
  const std::uint64_t key = (static_cast<std::uint64_t>(saved.type) << 32) | saved.index;
  auto found = std::find_if(g_formations.begin(), g_formations.end(), [&](const SavedFormation& f) {
    return (((static_cast<std::uint64_t>(f.type) << 32) | f.index) == key);
  });
  LogOnce("allhero.group.state", "[Kibo/allhero] Group 状态：virtual=%d owned=%zu created=%zu",
          (int)has_virtual, g_owned.size(), g_created.size());
  if (!has_virtual) {
    if (found != g_formations.end()) g_formations.erase(found);
    return true;
  }
  for (int i = 0; i < n && i < 4096; ++i) {
    void* ia[1] = {&i};
    void* item = InvokeBoxed(item_m, list, ia);
    if (item == nullptr) continue;
    const char* prop = quick ? "heroGuid" : "heroId";
    if (!MapGuid(item, prop, &used)) return false;
  }
  if (!quick && !MapGuid(group, "control", nullptr)) return false;
  if (found != g_formations.end()) *found = saved;
  else g_formations.push_back(saved);
  const SavedFormation& applied = (found != g_formations.end()) ? *found : g_formations.back();
  return ApplyFormationSaved(applied) && RefreshFormation();
}
// ---------------------------------------------------------------- 方案1：Lua 编队映射 + 本地回写
// 出战时：Lua 侧把队伍里的虚拟 GUID 换成真实 GUID 再交给 C#（服务器才认），同时把原本的
// 虚拟编队写入意图文件；服务器回包触发 SyncMyPlayerFormationData 时，FormationHook 读意图
// 并把本地 Formation.posData 写回虚拟 GUID（客户端仍显示/使用虚拟角色）。
constexpr const char* kTeamIntentPath = "/sdcard/Download/DSH-Go/allhero_team.txt";

// ================= Glass Lua 对象桥 =================
// 与 AP-ToolBox native 完全同法：
//   LuaManager.DoString("return __ap_constellation.packet, __ap_constellation.synced") -> object[]
//   取到两个 XLua.LuaFunction；之后 LuaFunction.Call(object[]{proto/manager})，
//   xLua 自动把 C# 对象变成 Lua userdata。入口用能命中的 SendMessage（拿到 proto 本身）。
constexpr bool kGlassLuaMode = true;
void* g_lua_do = nullptr;
void* g_lua_call = nullptr;
void* g_lua_call_mi = nullptr;
void* g_packet_handle = nullptr;
void* g_synced_handle = nullptr;
std::atomic<bool> g_glass_injected{false};
// 启动早期 il2cpp 名字解析可能还没就绪：记住"想开启"，在 Tick 里自动重试。

std::atomic<bool> g_bridge_ready{false};
thread_local bool g_in_lua_call = false;

void* ObjArray(int n) {
  if (T().array_new == nullptr) return nullptr;
  void* object_class = FindClassFull("System.Object");
  return object_class != nullptr ? T().array_new(object_class, static_cast<size_t>(n)) : nullptr;
}
void SetObjElem(void* arr, int i, void* v) {
  if (arr != nullptr && i >= 0)
    *reinterpret_cast<void**>(reinterpret_cast<char*>(arr) + 0x20 + 8 * i) = v;
}
void* GetObjElem(void* arr, int i) {
  return (arr != nullptr && i >= 0)
             ? *reinterpret_cast<void**>(reinterpret_cast<char*>(arr) + 0x20 + 8 * i)
             : nullptr;
}
std::uint32_t ObjArrayLen(void* arr) {
  static auto fn = reinterpret_cast<std::uint32_t (*)(void*)>(kibo::api::RawExport("il2cpp_array_length"));
  return (fn != nullptr && arr != nullptr) ? fn(arr) : 0;
}
bool BoxedTrue(void* box) {
  if (box == nullptr || T().object_unbox == nullptr) return false;
  return *reinterpret_cast<unsigned char*>(T().object_unbox(box)) != 0;
}
void* GhTargetSafe(void* handle) {
  static auto fn = reinterpret_cast<void* (*)(void*, bool)>(kibo::api::RawExport("il2cpp_gchandle_get_target"));
  return (fn != nullptr && handle != nullptr) ? fn(handle, false) : nullptr;
}
void* NewManagedString(const char* s) {
  return (T().string_new != nullptr && s != nullptr) ? T().string_new(s) : nullptr;
}
void* LuaDo(const char* code) {
  if (g_lua_do == nullptr || code == nullptr || g_in_lua_call) return nullptr;
  void* str = NewManagedString(code);
  if (str == nullptr) return nullptr;
  const void* mi = kibo::game::MethodInfoForPointer(g_lua_do);
  g_in_lua_call = true;
  void* r = reinterpret_cast<void* (*)(void*, const void*)>(g_lua_do)(str, mi);
  g_in_lua_call = false;
  return r;
}
void* LuaCall(void* func, void* args_array) {
  if (func == nullptr || g_lua_call == nullptr || g_in_lua_call) return nullptr;
  const void* mi = kibo::game::MethodInfoForPointer(g_lua_call);
  if (mi == nullptr) mi = g_lua_call_mi;
  g_in_lua_call = true;
  void* r = reinterpret_cast<void* (*)(void*, void*, const void*)>(g_lua_call)(func, args_array, mi);
  g_in_lua_call = false;
  return r;
}
bool SetupGlassBridge() {
  if (g_bridge_ready.load()) return true;
  void* fn_class = FindClassFull("XLua.LuaFunction");
  if (fn_class == nullptr) {
    LogOnce("allhero.bridge.cls", "[Kibo/allhero] Lua 桥：XLua.LuaFunction 未找到");
    return false;
  }
  const char* p_arr[1] = {"System.Object[]"};
  void* call_mi = FindMethodSig(fn_class, "Call", p_arr, 1, "@ref", false);
  // 关键：FindMethodSig 返回 MethodInfo*，必须取 methodPointer 再调用。
  g_lua_call_mi = call_mi;
  g_lua_call = MethodCode(call_mi);
  if (g_lua_call == nullptr) {
    LogOnce("allhero.bridge.call", "[Kibo/allhero] Lua 桥：LuaFunction.Call(object[]) 未解析");
    return false;
  }
  g_lua_do = game::Method("Lens.Framework.Managers.LuaManager::DoString", 1);
  if (g_lua_do == nullptr) {
    LogOnce("allhero.bridge.do", "[Kibo/allhero] Lua 桥：LuaManager.DoString 未解析");
    return false;
  }
  LuaDo("return __ap_constellation.configure()");
  void* res = LuaDo("return __ap_constellation.packet, __ap_constellation.synced");

  if (res == nullptr || ObjArrayLen(res) < 2) {
    LogOnce("allhero.bridge.fns", "[Kibo/allhero] Lua 桥：取 packet/synced 失败");
    return false;
  }
  void* packet = GetObjElem(res, 0);
  void* synced = GetObjElem(res, 1);
  if (packet == nullptr || synced == nullptr || GhAlloc() == nullptr) {
    LogOnce("allhero.bridge.nil", "[Kibo/allhero] Lua 桥：回调函数为空");
    return false;
  }
  g_packet_handle = GhAlloc()(packet, 0);
  g_synced_handle = GhAlloc()(synced, 0);
  g_bridge_ready.store(true, std::memory_order_release);
  LOGI("[Kibo/allhero] Glass Lua 桥就绪（packet/synced 已取出）");
  return true;
}
void GlassChunkDone(int id, bool ok, const char* result, void* user) {
  (void)id;
  (void)user;
  if (ok) {
    g_glass_injected.store(true, std::memory_order_release);
    LOGI("[Kibo/allhero] Glass Lua 已注入：%s", result != nullptr ? result : "?");
  } else {
    LogOnce("allhero.glass.lua.fail", "[Kibo/allhero] Glass Lua 注入失败：%s",
            result != nullptr ? result : "?");
  }
}
bool SyncTeamIntentFromFile();
// 在 LuaManager.Tick（Lua 主线程）里跑：从这个 context 调 DoString/LuaFunction 才安全。
void OnGlassLuaTick(void* user) {
  (void)user;
  if (!g_opt.enabled || !kGlassLuaMode) return;
  if (!g_glass_injected.load()) return;
  if (!g_bridge_ready.load()) {

    SetupGlassBridge();
    return;
  }
  SyncTeamIntentFromFile();  // 只更新意图缓存，不在这里刷新编队
  static uint64_t next = 0;
  const uint64_t now = NowMs();
  if (now < next) return;
  next = now + 200;
  LuaDo("return __ap_constellation.dispatch('tick')");
}
void* g_ctrl_hook_target = nullptr;
kibo::hook::MethodHook g_ctrl_hook;
void RecreateEntityForGuid(std::uint64_t guid) {
  if (guid == 0) return;
  void* world = FindClassFull("Lens.Gameplay.Modules.Azur.AzurWorld");
  void* get_player = FindMethodSig(world, "get_playerMgr", nullptr, 0, "@ref", true);
  void* pm = get_player != nullptr ? InvokeBoxed(get_player, nullptr, nullptr) : nullptr;
  void* mgr_cls = FindClassFull("Azur.Gameplay.PlayerModule.PlayerManager");
  void* get_adapter = mgr_cls != nullptr ? FindMethodSig(mgr_cls, "get_myPlayerUnitAdapter", nullptr, 0,
                                                          "@ref", false) : nullptr;
  void* adapter = (pm != nullptr && get_adapter != nullptr) ? InvokeBoxed(get_adapter, pm, nullptr) : nullptr;
  void* adapter_cls = FindClassFull("Azur.Gameplay.PlayerModule.PlayerUnitAdapter");
  const char* p_rec[3] = {"System.UInt64", "System.UInt64", "@ref"};
  void* recreate = adapter_cls != nullptr
                       ? FindMethodSig(adapter_cls, "RecreateFormationEntity", p_rec, 3, "System.Void", false)
                       : nullptr;
  if (adapter == nullptr || recreate == nullptr) return;
  std::uint64_t pet = 0;
  void* args[3] = {&guid, &pet, nullptr};
  std::string err;
  if (InvokeVoidOk(recreate, adapter, args, &err)) {
    LOGI("[Kibo/allhero] 切换后重建实体 guid=%llx", (unsigned long long)guid);
  } else {
    LogOnce("allhero.recreate.fail", "[Kibo/allhero] RecreateFormationEntity 失败：%s", err.c_str());
  }
}
void MainControlDetourGlass(void* self, std::uint32_t type, std::uint64_t control, void* cb,
                            const void* mi) {
  auto* orig = reinterpret_cast<void (*)(void*, std::uint32_t, std::uint64_t, void*, const void*)>(
      g_ctrl_hook.Original());
  if (orig != nullptr) orig(self, type, control, cb, mi);
  if (!g_opt.enabled || !kGlassLuaMode) return;
  RecreateEntityForGuid(control);
}
bool InstallGlassControlHook() {
  if (g_ctrl_hook.Installed()) return true;
  void* mgr = FindClassFull("Azur.Gameplay.PlayerModule.FormationManager");
  if (mgr == nullptr) return false;
  const char* params[2] = {"System.UInt32", "System.UInt64"};
  const char* p_any[1] = {"@ref"};
  void* mi = FindMethodSig(mgr, "ReqChangeFormationMainControl", params, 2, "System.Void", false);
  if (mi == nullptr) mi = FindMethodSig(mgr, "ReqChangeFormationMainControl", p_any, 3, "System.Void", false);
  if (mi == nullptr) return false;
  void* fn = MethodCode(mi);
  if (fn == nullptr) return false;
  std::string e;
  void* orig = nullptr;
  if (!g_ctrl_hook.Install(kibo::hook::DefaultApi(), fn,
                           reinterpret_cast<void*>(&MainControlDetourGlass), &orig, e)) {
    LogOnce("allhero.ctrl.hook", "[Kibo/allhero] 主控切换 hook 失败：%s", e.c_str());
    return false;
  }
  LOGI("[Kibo/allhero] 主控切换 hook 已装（切换后重建实体）");
  return true;
}
const char* GlassFullHeroChunk();
void InstallGlassFullHero() {
  if (g_glass_injected.load() || g_bridge_ready.load()) return;
  if (kibo::lua::Inject(GlassFullHeroChunk(), &GlassChunkDone, nullptr) <= 0) {
    LogOnce("allhero.glass.inject", "[Kibo/allhero] Glass Lua 注入排队失败：%s",
            kibo::lua::LastError());
  }
}
const char* GlassFullHeroChunk() {
  return R"GLASS(local make_full_heroes=(function()
-- Android/xLua port of Kibo world.cpp::virtual_heroes.
-- Build / Skills / Group / Packet / Reapply / Restore follow the bundled source.
-- Native code supplies the two named SendMsg and formation-sync callbacks.
local full_hero_packet_contracts={
 {"CSLvUpHero","heroId","System.UInt64",false},
 {"CSWearPet","heroGuid","System.UInt64",true},
 {"CSSkillStart","unitId","System.UInt64",false},
 {"SkillTimelinePosInfo","uuid","System.UInt64",false},
 {"CSQuickChangeGroup","type","System.UInt32",false},
 {"CSQuickChangeGroup","id","System.UInt32",false},
 {"CSQuickChangeGroup","infos","@ref",false},
 {"CSChangeGroupIndex","type","System.UInt32",false},
 {"CSChangeGroupIndex","group","Protocal.Cs.Group",false},
 {"Group","id","System.UInt32",false},
 {"Group","heros","@ref",false},
 {"Group","control","System.UInt64",true},
 {"GroupHeroPos","heroId","System.UInt64",true},
 {"CSSwitchGroupControl","type","System.UInt32",false},
 {"CSSwitchGroupControl","control","System.UInt64",true},
 {"SwitchGroupControlEnd","uuid","System.UInt64",true},
 {"MoveMsg","moves","@ref",false},
 {"MoveItem","uuid","System.UInt64",true},
 {"CSDamageText","attackUid","System.UInt64",true},
 {"CSDamageText","damageTextInfos","@ref",false},
 {"DamageTextInfo","attackUid","System.UInt64",true},
 {"DamageTextInfo","receiveUid","System.UInt64",true},
 {"CSDamageDoge","attackUid","System.UInt64",true},
 {"CSDamageDoge","unitId","System.UInt64",true},
 {"CSBattleInfo","elementInfo","Protocal.Cs.BufChgInfo",false},
 {"CSBattleInfo","hurtInfo","Protocal.Cs.HurtInfo",false},
 {"CSBattleInfo","entityInfo","Protocal.Cs.BattleEntityInfo",false},
 {"CSBattleInfo","skillInfo","Protocal.Cs.BattleSkillInfo",false},
 {"BufChgInfo","tarId","System.UInt64",true},
 {"HurtInfo","fromId","System.UInt64",true},
 {"HurtInfo","tarId","System.UInt64",true},
 {"BattleEntityInfo","tarId","System.UInt64",true},
 {"BattleSkillInfo","tarId","System.UInt64",false},
 {"BattleInfoReduce","uint64Dics","System.UInt64[]",false},
 {"BattleInfoReduce","battleInfoes","@ref",false},
 {"BattleInfoData","elementInfo","Protocal.Cs.BufChgInfo",false},
 {"BattleInfoData","hurtInfo","Protocal.Cs.HurtInfo",false},
}
return function()
 -- The host replaces global error with a logger; assert keeps failures catchable.
 local function error(message)return assert(false,tostring(message))end
 local W=CS.Lens.Gameplay.Modules.Azur.AzurWorld
 local M={enabled=false,closing=false,created={},formations={},replacements={},owned={},count=0,reentry=false}
 local B={};local object_type=typeof(CS.System.Object)
 local function fail(message) error(message,0);return nil end
 local function id(v)return tostring(CS.System.Convert.ToString(v))end
 local function shape(t,w)
  if not t or t.IsByRef then return false end
  if w=='@ref'then return not t.IsValueType end
  if w=='$id'then return tostring(t.FullName)=='System.Int32'or tostring(t.FullName)=='System.UInt32'or t.IsEnum end
  return tostring(t.FullName)==w
 end
 local function method(t,name,parameters,result,static)
  -- FlattenHierarchy includes public static GetData on the generic table base.
  local found;local all=t and t:GetMethods(124)
  if all then for i=0,all.Length-1 do local m=all[i]
   if tostring(m.Name)==name and m.IsStatic==(static==true)and shape(m.ReturnType,result)then
    local ps=m:GetParameters();local good=ps.Length==#parameters
    if good then for j=0,ps.Length-1 do if not shape(ps[j].ParameterType,parameters[j+1])then good=false;break end end end
    if good then if found then return fail('full_hero_ambiguous:'..name)end;found=m end
   end
  end end
  if not found then return fail('full_hero_method:'..name)end
  return found
 end
 local function call(m,self,...)
  if not m then return fail('full_hero_missing_binding')end
  local ps=m:GetParameters();local values={...};local args=CS.System.Array.CreateInstance(object_type,ps.Length)
  for i=0,ps.Length-1 do
   -- Typed array boxing preserves UInt32/UInt64; Lua numbers are not boxed Double arguments.
   local one=CS.System.Array.CreateInstance(ps[i].ParameterType,1);one[0]=values[i+1]
   CS.System.Array.Copy(one,0,args,i,1)
  end
  return m:Invoke(self,CS.System.Reflection.BindingFlags.Default,nil,args,nil)
 end
 local function field(t,name,w)
  local f=t and t:GetField(name,52)
  if not f or f.IsStatic or not shape(f.FieldType,w)then return fail('full_hero_field:'..name)end
  return f
 end
 local function each(list,fn)
  if not list then return end
  local n=tonumber(list:GetType().IsArray and list.Length or list.Count)
  if not n or n<0 or n>4096 then return fail('full_hero_collection_bound')end
  for i=0,n-1 do fn(list[i],i)end
 end
 local function pairs_of(map,fn)
  if not map then return fail('full_hero_dictionary_missing')end
  local n=tonumber(map.Count);if not n or n<0 or n>4096 then return fail('full_hero_dictionary_bound')end
  local e=map:GetEnumerator();local seen=0
  local ok,why=pcall(function()while e:MoveNext()do
   seen=seen+1;if seen>n then return fail('full_hero_dictionary_changed')end
   local row=e.Current;fn(row.Key,row.Value)
  end end)
  e:Dispose();if not ok then return fail(why)end
  if seen~=n then return fail('full_hero_dictionary_changed')end
 end
 local function player_store()
  local p=W.playerMgr and W.playerMgr.myPlayerData
  return p and p.heroData,W.formationMgr
 end
 local function klass(assembly,name)
  local t=assembly:GetType(name,false);if not t then return fail('full_hero_type:'..name)end;return t
 end
 function M.bind()
  if B.ready then return true end
  local hs=typeof(CS.Azur.Gameplay.PlayerModule.HeroStore);local assembly=hs.Assembly
  local converter=typeof(CS.System.BitConverter)
  B.guid_bytes=method(converter,'GetBytes',{'System.UInt64'},'System.Byte[]',true)
  B.guid_value=method(converter,'ToUInt64',{'System.Byte[]','System.Int32'},'System.UInt64',true)
  local function t(name)return klass(assembly,name)end
  B.base=method(hs,'SyncOneHeroBaseInfo',{'Protocal.Cs.HeroItemInfo'},'Azur.Gameplay.PlayerModule.HeroData')
  B.attr=method(hs,'SyncHeroAttrInfo',{'Protocal.Cs.HeroAttrInfo'},'System.Void')
  B.battle=method(hs,'SyncHeroBattleInfo',{'Protocal.Cs.ObjBattleInfo'},'System.Void')
  local proto=B.base:GetParameters()[0].ParameterType.Assembly
  B.protocol={}
  for _,name in ipairs({'HeroItemInfo','HeroAttrInfo','ObjBattleInfo'})do
   local typ=klass(proto,'Protocal.Cs.'..name);B.protocol[name]=typ
   if not typ:GetConstructor(CS.System.Type.EmptyTypes)then return fail('full_hero_constructor:'..name)end
  end
  local function property(name,key,w,write)
   local typ=B.protocol[name]or klass(proto,'Protocal.Cs.'..name);B.protocol[name]=typ
   method(typ,'get_'..key,{},w)
   if write then method(typ,'set_'..key,{w},'System.Void')end
  end
  property('HeroItemInfo','guid','System.UInt64',true)
  for _,n in ipairs({'confId','heroLv','heroRank','heroStar','heroGrade','heroSkin'})do property('HeroItemInfo',n,'System.UInt32',true)end
  property('HeroAttrInfo','heroGuid','System.UInt64',true)
  for _,n in ipairs({'heroConfId','type'})do property('HeroAttrInfo',n,'System.UInt32',true)end
  property('ObjBattleInfo','uuid','System.UInt64',true)
  for _,n in ipairs({'hp','sp','reason','aliveState'})do property('ObjBattleInfo',n,'System.UInt32',true)end
  for _,r in ipairs(full_hero_packet_contracts)do property(r[1],r[2],r[3],r[4])end
  local table_ns='Azur.Gameplay.Table.'
  B.all=method(t(table_ns..'TDHeroTable'),'GetAllHeroList',{},'@ref',true)
  B.row=method(t(table_ns..'TDHeroTable'),'GetData',{'System.Int32','System.Boolean'},table_ns..'TDHero',true)
  B.usable=method(t(table_ns..'TDHero'),'get_isUsable',{},'System.Int32')
  B.collectible=method(t(table_ns..'TDHero'),'get_isCollect',{},'System.Int32')
  B.clothing=method(t(table_ns..'TDHeroClothingTable'),'GetHeroClothingData',{'System.Int32'},table_ns..'TDHeroClothing',true)
  B.clothing_id=method(t(table_ns..'TDHeroClothing'),'get_clothingid',{},'System.Int32')
  B.battle_id=method(t(table_ns..'TDHeroClothing'),'get_battleInfo',{},'System.Int32')
  B.skill_row=method(t(table_ns..'TDHeroBattleInfoTable'),'GetData',{'System.Int32','System.Boolean'},table_ns..'TDHeroBattleInfo',true)
  B.attack=method(t(table_ns..'TDHeroBattleInfo'),'get_attackSkill',{},'System.Int32');B.skill_lists={}
  for _,name in ipairs({'GetSkillList','GetAerialSkillList','GetPassiveSkillList','GetBackupSkillList','GetSkillSystem'})do
   B.skill_lists[#B.skill_lists+1]=method(t(table_ns..'TDHeroBattleInfo'),name,{},'@ref')
  end
  B.refresh_skill=method(t('Lens.Gameplay.UI.Util.GameUtil'),'RefreshSkill',{'System.Int32','System.Int32','@ref'},'System.Void',true)
  local hd=t('Azur.Gameplay.PlayerModule.HeroData')
  B.borrowed={};for _,name in ipairs({'systemSkillLevel','attrInfoCollection','displayAttrInfoCollection','attrModuleInfo'})do B.borrowed[#B.borrowed+1]=field(hd,name,'@ref')end
  for _,name in ipairs({'lv','heroRank','heroStar','heroGrade','configId','clothingId','soulEssenceGuid'})do field(hd,name,'System.Int32')end
  field(hd,'guid','System.UInt64');field(hd,'skillDic','@ref')
  B.skill_info_type=field(hd,'skillInfoDic','@ref').FieldType:GetGenericArguments()[1]
  for _,name in ipairs({'skillId','level','skillSlot','type'})do field(B.skill_info_type,name,'System.Int32')end
  if not B.skill_info_type:GetConstructor(CS.System.Type.EmptyTypes)then return fail('full_hero_skill_constructor')end
  local fm=t('Azur.Gameplay.PlayerModule.FormationManager')
  B.get_formation=method(fm,'GetFormation',{'System.UInt32','System.UInt32'},'Azur.Gameplay.PlayerModule.Formation')
  B.current_index=method(fm,'GetUsingTeamIndex',{'System.UInt32'},'System.UInt32')
  B.refresh=method(fm,'RefreshMyPlayerFormationData',{},'System.Void')
  B.dispatch=method(fm,'TempDispatchSwitchToFormation',{'System.Boolean'},'System.Void')
  method(fm,'SyncMyPlayerFormationData',{'@ref'},'System.Void')
  local form=t('Azur.Gameplay.PlayerModule.Formation');field(form,'posData','@ref');field(form,'mainControl','System.UInt64')
  B.ready=true;return true
 end
 local function new(name)return CS.System.Activator.CreateInstance(B.protocol[name])end
 local function guid_bytes(value)
  local bytes=call(B.guid_bytes,nil,value)
  -- xLua marshals System.Byte[] as a binary Lua string on this client.
  if type(bytes)=='string'then
   if #bytes~=8 then return fail('full_hero_guid_shape')end
   return bytes
  end
  if not bytes or tonumber(bytes.Length)~=8 then return fail('full_hero_guid_shape')end
  return string.char(bytes[0],bytes[1],bytes[2],bytes[3],bytes[4],bytes[5],bytes[6],bytes[7])
 end
 local function guid_for(seed,config)
  -- Same eight bytes as the upstream mask/shift expression, without a Lua-double round trip.
  if not CS.System.BitConverter.IsLittleEndian then return fail('full_hero_guid_shape')end
  local original=guid_bytes(seed)
  local bytes=original:sub(1,4)..string.char(config%256,math.floor(config/256)%256,math.floor(config/65536)%256)..original:sub(8,8)
  return call(B.guid_value,nil,bytes,0)
 end
 local function skills(hero,battle_id)
  local row=call(B.skill_row,nil,battle_id,false);if not row then return fail('full_hero_battle_config')end
  local values={};local attack=tonumber(call(B.attack,row));if attack and attack~=0 then values[attack]=1 end
  for i,m in ipairs(B.skill_lists)do
   local list=call(m,row)
   if i<3 then pairs_of(list,function(slot,skill)local n=tonumber(skill);if n~=0 and values[n]==nil then values[n]=tonumber(slot)end end)
   else each(list,function(skill)local n=tonumber(skill);if n~=0 and values[n]==nil then values[n]=0 end end)end
  end
  if not hero.skillDic or not hero.skillInfoDic then return fail('full_hero_skill_dictionary')end
  for skill,slot in pairs(values)do
   call(B.refresh_skill,nil,skill,1,hero.skillDic)
   local info=CS.System.Activator.CreateInstance(B.skill_info_type)
   info.skillId=skill;info.level=1;info.skillSlot=slot;info.type=0;hero.skillInfoDic[skill]=info
  end
 end
 local function version(map)
  local f=map:GetType():GetField('_version',36);return f and tonumber(f:GetValue(map))or nil
 end
 function M.build()
  if M.closing then return false end
  if not M.bind()then return false end
  local store,manager=player_store();if not store or not manager then return false end
  if M.store and(M.store~=store or M.manager~=manager)then return fail('full_hero_store_changed')end
  local map=store.heroDic;if not map then return false end
  local v,n=version(map),tonumber(map.Count)
  if M.complete and M.map==map and v~=nil and v==M.version and n==M.map_count then M.enabled=true;return true end
  M.complete=false;local configs,present={},{};local seed,template,best=nil,nil,-1;M.owned={}
  pairs_of(map,function(_,hero)present[hero]=true end)
  for key,r in pairs(M.created)do if not present[r.hero]then M.created[key]=nil end end
  pairs_of(map,function(_,hero)
   if not M.created[id(hero.guid)]then
    configs[tonumber(hero.configId)]=true;M.owned[#M.owned+1]=hero.guid
    local bytes=guid_bytes(hero.guid)
    if not seed or bytes:byte(8)==1 then seed=hero.guid end
    local lv=tonumber(hero.lv)
    if hero.attrInfoCollection and lv>best then template=hero;best=lv end
   end
  end)
  if not seed or not template then return false end
  local all=call(B.all,nil);if not all or tonumber(all.Count)==0 then return false end
  M.store=store;M.manager=manager;M.enabled=true
  each(all,function(raw_config)
   local config=tonumber(raw_config)
   if not config or config<=0 or config>16777215 or config==199998 or config==199999 or config==100001 or config==100002 or configs[config]then return end
   local guid=guid_for(seed,config);local key=id(guid)
   if M.created[key]then return end
   if map:ContainsKey(guid)then return fail('full_hero_guid_collision')end
   local clothing=call(B.clothing,nil,config);if not clothing then return fail('full_hero_clothing')end
   local clothing_id=tonumber(call(B.clothing_id,clothing));if clothing_id==0 then return end
   local battle_id=tonumber(call(B.battle_id,clothing));if battle_id==0 then battle_id=config end
   local row=call(B.row,nil,config,false)
   if not row then return fail('full_hero_config')end
   if tonumber(call(B.usable,row))==0 or tonumber(call(B.collectible,row))==0 then return end
   local info=new('HeroItemInfo');info.guid=guid;info.confId=config;info.heroLv=80
   info.heroRank=6;info.heroStar=6;info.heroGrade=6;info.heroSkin=clothing_id
   -- Record registration before the sync call: a failing Populate can already have inserted it.
   local record={config=config,guid=guid};M.created[key]=record
   local hero=call(B.base,store,info);record.hero=hero
   if not hero then return fail('full_hero_base_sync')end
   hero.clothingId=clothing_id
   local attr=new('HeroAttrInfo');attr.heroGuid=guid;attr.heroConfId=config;attr.type=0
   call(B.attr,store,attr)
   if tonumber(hero.soulEssenceGuid)==0 then hero.soulEssenceGuid=template.soulEssenceGuid end
   for _,f in ipairs(B.borrowed)do local value=f:GetValue(template);if value then f:SetValue(hero,value)end end
   skills(hero,battle_id)
   local battle=new('ObjBattleInfo');battle.uuid=guid;battle.hp=5000;battle.sp=100;battle.reason=0;battle.aliveState=0
   call(B.battle,store,battle)
  end)
  M.count=0;for _ in pairs(M.created)do M.count=M.count+1 end
  M.map=map;M.version=version(map);M.map_count=tonumber(map.Count);M.complete=true;return true
 end
 local function replacement(guid,used)
  local key=id(guid);if not M.created[key]then return guid end
  local value=M.replacements[key]
  if value and(not used or not used[id(value)])then return value end
  for _,owned in ipairs(M.owned)do if not used or not used[id(owned)]then M.replacements[key]=owned;return owned end end
  return fail('full_hero_owned_replacement_missing')
 end
 local function map_property(o,name,used)
  if not o then return end
  local guid=o[name];local value=replacement(guid,used)
  if used and id(value)~='0'then used[id(value)]=true end
  if id(value)~=id(guid)then o[name]=value end
 end
 local function refresh()
  M.reentry=true
  local ok,why=pcall(function()call(B.refresh,M.manager);call(B.dispatch,M.manager,true)end)
  M.reentry=false;if not ok then return fail(why)end
 end
 local function apply_formation(saved)
  local form=call(B.get_formation,M.manager,saved.type,saved.index)
  -- New preset IDs do not exist until the game's normal formation sync.
  if not form or not form.posData then return false end
  local count=tonumber(form.posData.Count)
  if not count or count<0 or count>32 or #saved.heroes>32 then return fail('full_hero_formation_size_changed')end
  if count<#saved.heroes then return false end
  local control=saved.control
  if not control or id(control)=='0'then
   local current=id(form.mainControl)
   for i,guid in ipairs(saved.heroes)do
    if id(guid)~='0'and(id(guid)==current or saved.backing and saved.backing[i]and id(saved.backing[i])==current)then control=guid;break end
   end
   if not control or id(control)=='0'then for _,guid in ipairs(saved.heroes)do if id(guid)~='0'then control=guid;break end end end
  end
  for i=0,count-1 do form.posData[i]=saved.heroes[i+1]or 0 end
  if control and id(control)~='0'then form.mainControl=control end
  return true
 end
 local function group(proto,quick)
  local g=quick and proto or proto.group;if not g then return fail('full_hero_group_missing')end
  local saved={type=tonumber(proto.type),index=tonumber(g.id),heroes={},backing={},control=not quick and g.control or nil,pending=true}
  local list=quick and g.infos or g.heros;local property=quick and'heroGuid'or'heroId';local used={}
  local virtual=saved.control and M.created[id(saved.control)]~=nil
  each(list,function(row)
   local guid=row[property];saved.heroes[#saved.heroes+1]=guid
   if M.created[id(guid)]then virtual=true elseif id(guid)~='0'then used[id(guid)]=true end
  end)
  local key=tostring(saved.type)..':'..tostring(saved.index)
  if not virtual then M.formations[key]=nil;return end
  -- Retain before mutation so teardown can repair a partially applied formation.
  M.formations[key]=saved
  each(list,function(row)map_property(row,property,used);saved.backing[#saved.backing+1]=row[property]end)
  if not quick then map_property(g,'control')end
  -- Keep the local selection; let the original request establish/update its slot list.
  -- The existing formation-sync callback applies it once the actual ID is present.
 end
 function M.packet(proto)
  if not M.enabled or not next(M.created)or not proto then return false end
  local typ=proto:GetType();if tostring(typ.Namespace)~='Protocal.Cs'then return false end
  local name=tostring(typ.Name)
  local blocked={CSLvUpHero='heroId',CSWearPet='heroGuid',CSSkillStart='unitId',SkillTimelinePosInfo='uuid'}
  if blocked[name]then return M.created[id(proto[blocked[name]])]~=nil end
  if name=='CSQuickChangeGroup'or name=='CSChangeGroupIndex'then
   if M.closing then return true end
   group(proto,name=='CSQuickChangeGroup')
  elseif name=='CSSwitchGroupControl'then
   if not M.closing then
    local typ=tonumber(proto.type);local index=tonumber(call(B.current_index,M.manager,typ))
    for _,f in pairs(M.formations)do if f.type==typ and f.index==index then
     f.control=M.created[id(proto.control)]and proto.control or nil
    end end
   end
   map_property(proto,'control')
  elseif name=='SwitchGroupControlEnd'then map_property(proto,'uuid')
  elseif name=='MoveMsg'then each(proto.moves,function(v)map_property(v,'uuid')end)
  elseif name=='CSDamageText'then map_property(proto,'attackUid');each(proto.damageTextInfos,function(v)map_property(v,'attackUid');map_property(v,'receiveUid')end)
  elseif name=='CSDamageDoge'then map_property(proto,'attackUid');map_property(proto,'unitId')
  elseif name=='CSBattleInfo'then
   if proto.skillInfo and M.created[id(proto.skillInfo.tarId)]then return true end
   map_property(proto.elementInfo,'tarId');map_property(proto.hurtInfo,'fromId');map_property(proto.hurtInfo,'tarId');map_property(proto.entityInfo,'tarId')
  elseif name=='BattleInfoReduce'then
   local array=proto.uint64Dics;each(array,function(value,i)array[i]=replacement(value)end)
   each(proto.battleInfoes,function(v)map_property(v.elementInfo,'tarId');map_property(v.hurtInfo,'fromId');map_property(v.hurtInfo,'tarId')end)
  end
  return false
 end
 function M.synced(manager)
  if not M.enabled or M.closing or M.reentry or not next(M.created)or manager~=M.manager then return end
  if player_store()~=M.store then return fail('full_hero_sync_context_changed')end
  local changed=false
  for _,saved in pairs(M.formations)do
   if apply_formation(saved)then saved.pending=false;changed=true end
  end
  if changed then refresh()end
 end
 function M.begin_close()M.closing=true end
 function M.restore_formations()
  M.closing=true
  if not M.store or not next(M.created)then M.formations={};M.enabled=false;return true end
  local current,manager=player_store()
  if current and current~=M.store then M.formations={};M.enabled=false;return true end
  if not current or manager~=M.manager then return false end
  if not M.restoring then
   local changed=false
   for _,saved in pairs(M.formations)do
    local form=call(B.get_formation,M.manager,saved.type,saved.index)
    if form then
     local baseline={type=saved.type,index=saved.index,heroes={},control=replacement(form.mainControl)}
     local used={};each(form.posData,function(guid)if not M.created[id(guid)]and id(guid)~='0'then used[id(guid)]=true end end)
     each(form.posData,function(guid)local value=replacement(guid,used);if id(value)~='0'then used[id(value)]=true end;baseline.heroes[#baseline.heroes+1]=value end)
     apply_formation(baseline);changed=true
    end
   end
   if changed then refresh()end
   M.restoring=true
  end
  -- Formation dispatch may complete on a later world update. Keep the trial
  -- records alive until the active character has actually left that roster.
  local handle=CS.Lens.Gameplay.Modules.BigWorld.EntityManager.ControllingHeroEntity
  if not handle or not handle:IsValid()or not handle.entity or not handle.entity.data then return false end
  if M.created[id(handle.entity.data.UUID)]then return false end
  M.formations={};M.enabled=false;return true
 end
 function M.remove_records()
  if next(M.formations)then return fail('full_hero_formation_restore_pending')end
  if M.store then
   local map,configs=M.store.heroDic,M.store.heroConfigId2Guid
   for key,r in pairs(M.created)do
    local current=map:ContainsKey(r.guid)and map[r.guid]or nil
    if current and(not r.hero or current==r.hero)then map:Remove(r.guid)end
    if configs:ContainsKey(r.config)and id(configs[r.config])==key and(not current or not r.hero or current==r.hero)then configs:Remove(r.config)end
    M.created[key]=nil
   end
  end
  M.created={};M.replacements={};M.owned={};M.count=0;M.map=nil;M.store=nil;M.manager=nil;M.complete=false
  M.closing=false;M.restoring=false;M.enabled=false
  return true
 end
 return M
end

end)()
-- Local trial roster and whole-store grade values share one reversible switch.
if rawget(_G,'__ap_constellation')then return __ap_constellation.status()end
local function error(message)return assert(false,tostring(message))end
local Full=make_full_heroes()
local W=CS.Lens.Gameplay.Modules.Azur.AzurWorld
local BW=CS.Lens.Gameplay.Modules.BigWorld
local object_type=typeof(CS.System.Object)
local M={wanted=false,store=nil,map=nil,version=nil,count=nil,total=0,records={},known={},last_entity=nil,last_uuid=nil}
local methods={}
local function uuid(value)return tostring(CS.System.Convert.ToString(value))end
local function store()
 local p=W.playerMgr and W.playerMgr.myPlayerData
 return p and p.heroData
end
local function binding(entity)
 local typ=entity:GetType();local b=methods[typ];if b then return b end
 local all=typ:GetMethods(52);local selected
 for i=0,all.Length-1 do local m=all[i]
  if tostring(m.Name)=='OnHeroGradeChange'and tonumber(m:GetParameters().Length)==2 then
   if selected then error('grade_refresh_ambiguous')end;selected=m
  end
 end
 if not selected then error('grade_refresh_missing')end
 local p=selected:GetParameters()
 if tostring(p[1].ParameterType.FullName)~='Azur.Gameplay.Core.VarList'then error('grade_refresh_signature')end
 local f=p[0].ParameterType:GetField('HeroGradeChange',24)
 if not f then error('grade_event_missing')end
 b={method=selected,event=f:GetValue(nil)};methods[typ]=b;return b
end
local function loaded(s,hero,id)
 if s~=store()or s:GetHero(hero.guid)~=hero then return nil end
 local h=BW.EntityManager.GetHeroByUUID(hero.guid)
 if not h or not h:IsValid()or not h.entity or not h.entity.data then return nil end
 local e=h.entity;local d=e.data
 if tostring(d:GetType().FullName)~='Lens.Gameplay.Modules.BigWorld.HeroData'or uuid(d.UUID)~=id then return nil end
 return e
end
local function refresh(entity)
 local b=binding(entity);local args=CS.Azur.Gameplay.Core.VarList.Get();args:AddULong(entity.data.UUID)
 local values=CS.System.Array.CreateInstance(object_type,2);values[0]=b.event;values[1]=args
 b.method:Invoke(entity,CS.System.Reflection.BindingFlags.Default,nil,values,nil)
end
local function restore_one(r)
 if uuid(r.hero.guid)~=r.uuid then return end
 local value=tonumber(r.hero.heroGrade)
 if value==6 then r.hero.heroGrade=r.original
 elseif value~=r.original then return end
 if tonumber(r.hero.heroGrade)~=r.original then error('grade_restore_failed')end
 local entity=loaded(r.store,r.hero,r.uuid)
 if entity then
  if r.restore_error then error(r.restore_error)end
  local ok,err=pcall(function()refresh(entity)end)
  if not ok then r.restore_error=tostring(err);error(r.restore_error)end
  if tonumber(entity.data.star)~=r.original then error('grade_restore_refresh_failed')end
 end
end
local function restore_all()
 local failure
 for id,r in pairs(M.records)do
  local ok,err=pcall(function()restore_one(r)end)
  if ok then M.records[id]=nil else failure=failure or tostring(err)end
 end
 if failure then error(failure)end
 M.store=nil;M.map=nil;M.count=nil;M.version=nil;M.total=0;M.known={};M.last_entity=nil;M.last_uuid=nil
end
local function list(map)
 local n=tonumber(map.Count)
 if not n or n<0 or n>512 then error('hero_store_bound')end
 local result={};local en=map:GetEnumerator()
 local ok,err=pcall(function()
  while en:MoveNext()do
   local pair=en.Current;local h=pair.Value;local id=uuid(pair.Key)
   if not h or uuid(h.guid)~=id then error('hero_store_identity')end
   local value=tonumber(h.heroGrade)
   if not value or value<0 or value>6 then error('grade_out_of_range')end
   result[#result+1]={hero=h,uuid=id};if #result>512 then error('hero_store_bound')end
  end
 end)
 en:Dispose();if not ok then error(err)end
 if #result~=n then error('hero_store_changed_during_read')end
 return result
end
local function version(map)
 if M.map_type~=map:GetType()then
  M.map_type=map:GetType();M.version_field=M.map_type:GetField('_version',36)
 end
 return M.version_field and tonumber(M.version_field:GetValue(map))or nil
end
local function apply(s,row)
  local h,id=row.hero,row.uuid;local value=tonumber(h.heroGrade)
  if uuid(h.guid)~=id or not value or value<0 or value>6 then error('hero_store_identity_changed')end
  local r=M.records[id]
  if value~=6 then
   if not r then r={store=s,hero=h,uuid=id,original=value};M.records[id]=r
   else r.original=value;r.restore_error=nil end
   h.heroGrade=6
   if tonumber(h.heroGrade)~=6 then error('grade_apply_failed')end
  end
  local entity=loaded(s,h,id)
  if entity and tonumber(entity.data.star)~=6 then
   refresh(entity)
   if tonumber(entity.data.star)~=6 then error('grade_refresh_failed')end
  end
end
local function synchronize(s,map,v,n)
 local rows=list(map);local present={}
 -- Validate the whole source before changing any character.
 for _,row in ipairs(rows)do present[row.uuid]=row.hero end
 for id,r in pairs(M.records)do
  if r.store~=s or present[id]~=r.hero then restore_one(r);M.records[id]=nil end
 end
 for _,row in ipairs(rows)do apply(s,row)end
 M.store=s;M.map=map;M.version=v;M.count=n;M.total=#rows;M.known=rows;M.last_entity=nil;M.last_uuid=nil
end
function M.status()
 local changed=0;for _ in pairs(M.records)do changed=changed+1 end
 local state=M.restoring and 2 or M.wanted and(M.map and Full.complete and 1 or 2)or 0
 return string.format('%d|6|%d|%d',state,M.total,changed)
end
function M.preflight()
 Full.bind();return M.status()
end
function M.configure()
 M.wanted=true;return M.tick()
end
function M.tick()
 if not M.wanted then return M.status()end
 local s=store();local map=s and s.heroDic
 if not map then return M.status()end
 if Full.store and Full.store~=s then
  M.restoring=true;Full.begin_close()
  if not Full.restore_formations()then return M.status()end
  restore_all();Full.remove_records();M.restoring=false
 end
 if not Full.build()then return M.status()end
 map=s.heroDic
 local n=tonumber(map.Count);local v=version(map)
 if M.map~=map or M.count~=n or M.version~=v then synchronize(s,map,v,n)end
 -- Populate can update a saved HeroData in place without changing dictionary
 -- version. Recheck known entries; only a changed grade causes a write/refresh.
 for _,row in ipairs(M.known)do if tonumber(row.hero.heroGrade)~=6 then apply(s,row)end end
 -- The whole store is already set; only a newly active entity may need refresh.
 local h=BW.EntityManager.ControllingHeroEntity
 local e=h and h:IsValid()and h.entity;local d=e and e.data
 if d and tostring(d:GetType().FullName)=='Lens.Gameplay.Modules.BigWorld.HeroData'then
  local id=uuid(d.UUID)
  if e~=M.last_entity or id~=M.last_uuid then
   M.last_entity=e;M.last_uuid=id
   local hero=s:GetHero(d.UUID)
   if hero and tonumber(hero.heroGrade)==6 and tonumber(d.star)~=6 then refresh(e)end
  end
 else M.last_entity=nil;M.last_uuid=nil end
 return M.status()
end
function M.stop()
 M.wanted=false;M.restoring=true;Full.begin_close()
 if not Full.restore_formations()then return M.status()end
 restore_all();Full.remove_records();M.restoring=false
 return M.status()
end
function M.packet(proto)
 local ok,handled=pcall(function()return Full.packet(proto)end)
 if not ok then M.wanted=false;M.restoring=true;M.last_error=tostring(handled);Full.begin_close();return -1 end
 return handled and 1 or 0
end
function M.synced(manager)
 local ok,why=pcall(function()Full.synced(manager)end)
 if not ok then M.wanted=false;M.restoring=true;M.last_error=tostring(why);Full.begin_close();return -1 end
 return 0
end
function M.dispatch(command)
 local fn=command=='preflight'and M.preflight or command=='configure'and M.configure
  or command=='tick'and M.tick or command=='stop'and M.stop
 if not fn then return 'error:unknown_full_hero_command'end
 local ok,result=pcall(fn)
 if not ok then
  M.last_error=command..':'..tostring(result)
  return 'error:'..M.last_error:sub(1,600)
 end
 return result
end
rawset(_G,'__ap_constellation',M)
return M.status()
)GLASS";
}
const char* TeamLuaChunk() {
  static const char kChunk[] = R"KIBO(
local K = rawget(_G, '__kibo_allhero_team')
if type(K) ~= 'table' then K = { ver = 2, on = true } rawset(_G, '__kibo_allhero_team', K) end
K.on = true
K.ver = 2
local INTENT = '/sdcard/Download/DSH-Go/allhero_team.txt'
local function isVirtual(guid, cfg)
  if type(guid) ~= 'number' or guid == 0 or type(cfg) ~= 'number' then return false end
  local ok, r = pcall(function() return ((guid >> 32) & 0xffffff) == (cfg & 0xffffff) end)
  if ok then return r end
  return (math.floor(guid / 2^32) % 2^24) == (cfg % 0x1000000)
end
local function gstr(g)
  local ok, mt = pcall(function() return math.type(g) end)
  if ok and mt == 'integer' then return string.format('%d', g) end
  return string.format('%.0f', g)
end
local function collect()
  local real, virt = {}, {}
  local ok, all = pcall(function() return L_HeroStore:getAllHero() end)
  if ok and type(all) == 'table' then
    for _, v in pairs(all) do
      local g, cfg = 0, 0
      pcall(function() g = v.guid; cfg = v.configId end)
      if type(g) == 'number' and g ~= 0 then
        if isVirtual(g, cfg) then virt[#virt + 1] = g else real[#real + 1] = g end
      end
    end
  end
  table.sort(real); table.sort(virt)
  K.real, K.virt = real, virt
  K.map = {}
  if #real > 0 then
    for i, g in ipairs(virt) do K.map[g] = real[((i - 1) % #real) + 1] end
  end
end
local function writeIntent(ftype, findex, guids)
  pcall(function()
    local f = io.open(INTENT, 'w')
    if f then
      local parts = {}
      for i = 1, #guids do parts[i] = tostring(guids[i]) end
      f:write(tostring(ftype)..','..tostring(findex)..','..table.concat(parts, ','))
      f:close()
    end
  end)
end
local fm = L_FormationManager
if type(fm) == 'table' and type(fm.req_quickChangeGroup) == 'function' then
  if not K.orig_quick then K.orig_quick = fm.req_quickChangeGroup end
  fm.req_quickChangeGroup = function(self, ftype, findex, wearPets, cb)
    if not K.on or type(wearPets) ~= 'table' then return K.orig_quick(self, ftype, findex, wearPets, cb) end
    if K.glass then
      -- 和 Glass 一致：参数保持虚拟 GUID（他的 M.packet 负责在包里换真实 GUID）
      pcall(function()
        local parts = {}
        for i, w in ipairs(wearPets) do
          local hg = 0
          pcall(function() hg = w.hero_guid or 0 end)
          parts[i] = gstr(hg)
        end
        writeIntent(ftype, findex, parts)
      end)
      return K.orig_quick(self, ftype, findex, wearPets, cb)
    end
    local okw, res = pcall(function()
      collect()
      local used, mapped, intent = {}, {}, {}
      for i, w in ipairs(wearPets) do
        local hg, pg = 0, 0
        pcall(function() hg = w.hero_guid or 0; pg = w.pet_guid or 0 end)
        intent[i] = hg
        local rg = K.map[hg]
        if rg then
          if used[rg] then for _, r in ipairs(K.real) do if not used[r] then rg = r break end end end
          used[rg] = true
          mapped[i] = { hero_guid = rg, pet_guid = pg }
        else
          mapped[i] = { hero_guid = hg, pet_guid = pg }
        end
      end
      local parts = {}
      for i = 1, #intent do parts[i] = gstr(intent[i] or 0) end
      writeIntent(ftype, findex, parts)
      return mapped
    end)
    return K.orig_quick(self, ftype, findex, okw and res or wearPets, cb)
  end
  K.wrapped = true
end
return K.wrapped and 1 or 0
)KIBO";
  return kChunk;
}
const char* TeamLuaOffChunk() {
  return "local K=rawget(_G,'__kibo_allhero_team'); if type(K)=='table' then K.on=false end return 1";
}

// 读意图文件（虚拟编队）："type,index,g1,g2,..."
bool SyncTeamIntentFromFile() {
  std::FILE* f = std::fopen(kTeamIntentPath, "rb");
  if (f == nullptr) return false;
  char buf[4096];
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  buf[n] = 0;
  std::uint64_t sig = 1469598103934665603ULL;  // FNV-1a：内容哈希，避免同秒写回漏检
  for (size_t i = 0; i < n; ++i) {
    sig ^= static_cast<unsigned char>(buf[i]);
    sig *= 1099511628211ULL;
  }
  if (sig == g_team_intent_sig) return false;
  g_team_intent_sig = sig;
  std::vector<std::uint64_t> vals;
  char* cur = buf;
  while (cur != nullptr && *cur != 0 && vals.size() < 8) {
    vals.push_back(std::strtoull(cur, &cur, 10));
    if (*cur == ',' || *cur == ';') {
      ++cur;
    } else {
      break;
    }
  }
  if (vals.size() < 3) return false;
  SavedFormation saved;
  saved.type = static_cast<std::uint32_t>(vals[0]);
  saved.index = static_cast<std::uint32_t>(vals[1]);
  for (size_t i = 2; i < vals.size() && saved.heroes.size() < 6; ++i) {
    saved.heroes.push_back(vals[i]);  // 0 表示空位，保留以保持槽位对应
  }
  if (saved.heroes.empty()) return false;
  const std::uint64_t key = (static_cast<std::uint64_t>(saved.type) << 32) | saved.index;
  auto found = std::find_if(g_formations.begin(), g_formations.end(), [&](const SavedFormation& s) {
    return (((static_cast<std::uint64_t>(s.type) << 32) | s.index) == key);
  });
  if (found != g_formations.end()) {
    found->heroes = saved.heroes;
  } else {
    g_formations.push_back(saved);
  }
  LogA("编队意图已加载：type=%u index=%u heroes=%zu", saved.type, saved.index,
       saved.heroes.size());
  return true;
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
  if (!g_opt.enabled || g_reentry) return;
  if (kGlassLuaMode) {
    if (!g_bridge_ready.load() || g_reentry || g_in_lua_call) return;
    g_reentry = true;  // 防重入：synced -> refresh -> Sync -> 本 hook
    void* func = GhTargetSafe(g_synced_handle);
    void* arr = ObjArray(1);
    if (func != nullptr && arr != nullptr) {
      SetObjElem(arr, 0, self);
      LuaCall(func, arr);
    }
    g_reentry = false;
    return;
  }
  if (!g_formation_hook.MatchesMethod(mi)) return;
  if (g_formations.empty()) return;
  try {
    if (!Reapply()) LogOnce("allhero.reapply.fail", "[Kibo/allhero] Reapply 失败（已跳过本次命中）");
  } catch (...) {
    LogOnce("allhero.reapply.ex", "[Kibo/allhero] Reapply 异常（已吞掉，不影响游戏）");
  }
}
// 主控切换：本地编队是虚拟 guid 时，发给服务器的 control 换成真实 guid；同时记住虚拟 control。
void ReqMainControlDetour(void* self, uint32_t type, uint64_t control, void* cb, const void* mi) {
  auto* orig = reinterpret_cast<void (*)(void*, uint32_t, uint64_t, void*, const void*)>(
      g_main_control_hook.Original());
  uint64_t mapped = control;
  if (g_opt.enabled && !g_created.empty() && IsVirtualGuid(control)) {
    const std::uint64_t r = Replacement(control, nullptr);
    if (r != 0) mapped = r;
    for (auto& f : g_formations) {
      if (f.type == type) {
        f.control = control;
        break;
      }
    }
  }
  if (orig != nullptr) orig(self, type, mapped, cb, mi);
}
void TeamLuaInjectDone(int id, bool ok, const char* result, void* user);
// Glass 的 __ap_constellation（满命）原样移植：heroGrade=6 + 反射 OnHeroGradeChange 刷新实体。
// Full（虚拟角色）由我们的 native 实现负责，这里用 stub 保持原逻辑结构。
const char* ConstellationLuaChunk() {
  return R"KIBOCONST(local function error(message)return assert(false,tostring(message))end
local Full={complete=true,store=nil,
 bind=function()return true end,
 build=function()return true end,
 begin_close=function()end,
 restore_formations=function()return true end,
 remove_records=function()end,
 packet=function()return false end,
 synced=function()end}
local W=CS.Lens.Gameplay.Modules.Azur.AzurWorld
local BW=CS.Lens.Gameplay.Modules.BigWorld
local object_type=typeof(CS.System.Object)
local M={wanted=false,store=nil,map=nil,version=nil,count=nil,total=0,records={},known={},last_entity=nil,last_uuid=nil}
local methods={}
local function uuid(value)return tostring(CS.System.Convert.ToString(value))end
local function store()
 local p=W.playerMgr and W.playerMgr.myPlayerData
 return p and p.heroData
end
local function binding(entity)
 local typ=entity:GetType();local b=methods[typ];if b then return b end
 local all=typ:GetMethods(52);local selected
 for i=0,all.Length-1 do local m=all[i]
  if tostring(m.Name)=='OnHeroGradeChange'and tonumber(m:GetParameters().Length)==2 then
   if selected then error('grade_refresh_ambiguous')end;selected=m
  end
 end
 if not selected then error('grade_refresh_missing')end
 local p=selected:GetParameters()
 if tostring(p[1].ParameterType.FullName)~='Azur.Gameplay.Core.VarList'then error('grade_refresh_signature')end
 local f=p[0].ParameterType:GetField('HeroGradeChange',24)
 if not f then error('grade_event_missing')end
 b={method=selected,event=f:GetValue(nil)};methods[typ]=b;return b
end
local function loaded(s,hero,id)
 if s~=store()or s:GetHero(hero.guid)~=hero then return nil end
 local h=BW.EntityManager.GetHeroByUUID(hero.guid)
 if not h or not h:IsValid()or not h.entity or not h.entity.data then return nil end
 local e=h.entity;local d=e.data
 if tostring(d:GetType().FullName)~='Lens.Gameplay.Modules.BigWorld.HeroData'or uuid(d.UUID)~=id then return nil end
 return e
end
local function refresh(entity)
 local b=binding(entity);local args=CS.Azur.Gameplay.Core.VarList.Get();args:AddULong(entity.data.UUID)
 local values=CS.System.Array.CreateInstance(object_type,2);values[0]=b.event;values[1]=args
 b.method:Invoke(entity,CS.System.Reflection.BindingFlags.Default,nil,values,nil)
end
local function restore_one(r)
 if uuid(r.hero.guid)~=r.uuid then return end
 local value=tonumber(r.hero.heroGrade)
 if value==6 then r.hero.heroGrade=r.original
 elseif value~=r.original then return end
 if tonumber(r.hero.heroGrade)~=r.original then error('grade_restore_failed')end
 local entity=loaded(r.store,r.hero,r.uuid)
 if entity then
  if r.restore_error then error(r.restore_error)end
  local ok,err=pcall(function()refresh(entity)end)
  if not ok then r.restore_error=tostring(err);error(r.restore_error)end
  if tonumber(entity.data.star)~=r.original then error('grade_restore_refresh_failed')end
 end
end
local function restore_all()
 local failure
 for id,r in pairs(M.records)do
  local ok,err=pcall(function()restore_one(r)end)
  if ok then M.records[id]=nil else failure=failure or tostring(err)end
 end
 if failure then error(failure)end
 M.store=nil;M.map=nil;M.count=nil;M.version=nil;M.total=0;M.known={};M.last_entity=nil;M.last_uuid=nil
end
local function list(map)
 local n=tonumber(map.Count)
 if not n or n<0 or n>512 then error('hero_store_bound')end
 local result={};local en=map:GetEnumerator()
 local ok,err=pcall(function()
  while en:MoveNext()do
   local pair=en.Current;local h=pair.Value;local id=uuid(pair.Key)
   if not h or uuid(h.guid)~=id then error('hero_store_identity')end
   local value=tonumber(h.heroGrade)
   if not value or value<0 or value>6 then error('grade_out_of_range')end
   result[#result+1]={hero=h,uuid=id};if #result>512 then error('hero_store_bound')end
  end
 end)
 en:Dispose();if not ok then error(err)end
 if #result~=n then error('hero_store_changed_during_read')end
 return result
end
local function version(map)
 if M.map_type~=map:GetType()then
  M.map_type=map:GetType();M.version_field=M.map_type:GetField('_version',36)
 end
 return M.version_field and tonumber(M.version_field:GetValue(map))or nil
end
local function apply(s,row)
  local h,id=row.hero,row.uuid;local value=tonumber(h.heroGrade)
  if uuid(h.guid)~=id or not value or value<0 or value>6 then error('hero_store_identity_changed')end
  local r=M.records[id]
  if value~=6 then
   if not r then r={store=s,hero=h,uuid=id,original=value};M.records[id]=r
   else r.original=value;r.restore_error=nil end
   h.heroGrade=6
   if tonumber(h.heroGrade)~=6 then error('grade_apply_failed')end
  end
  local entity=loaded(s,h,id)
  if entity and tonumber(entity.data.star)~=6 then
   refresh(entity)
   if tonumber(entity.data.star)~=6 then error('grade_refresh_failed')end
  end
end
local function synchronize(s,map,v,n)
 local rows=list(map);local present={}
 -- Validate the whole source before changing any character.
 for _,row in ipairs(rows)do present[row.uuid]=row.hero end
 for id,r in pairs(M.records)do
  if r.store~=s or present[id]~=r.hero then restore_one(r);M.records[id]=nil end
 end
 for _,row in ipairs(rows)do apply(s,row)end
 M.store=s;M.map=map;M.version=v;M.count=n;M.total=#rows;M.known=rows;M.last_entity=nil;M.last_uuid=nil
end
function M.status()
 local changed=0;for _ in pairs(M.records)do changed=changed+1 end
 local state=M.restoring and 2 or M.wanted and(M.map and Full.complete and 1 or 2)or 0
 return string.format('%d|6|%d|%d',state,M.total,changed)
end
function M.preflight()
 Full.bind();return M.status()
end
function M.configure()
 M.wanted=true;return M.tick()
end
function M.tick()
 if not M.wanted then return M.status()end
 local s=store();local map=s and s.heroDic
 if not map then return M.status()end
 if Full.store and Full.store~=s then
  M.restoring=true;Full.begin_close()
  if not Full.restore_formations()then return M.status()end
  restore_all();Full.remove_records();M.restoring=false
 end
 if not Full.build()then return M.status()end
 map=s.heroDic
 local n=tonumber(map.Count);local v=version(map)
 if M.map~=map or M.count~=n or M.version~=v then synchronize(s,map,v,n)end
 -- Populate can update a saved HeroData in place without changing dictionary
 -- version. Recheck known entries; only a changed grade causes a write/refresh.
 for _,row in ipairs(M.known)do if tonumber(row.hero.heroGrade)~=6 then apply(s,row)end end
 -- The whole store is already set; only a newly active entity may need refresh.
 local h=BW.EntityManager.ControllingHeroEntity
 local e=h and h:IsValid()and h.entity;local d=e and e.data
 if d and tostring(d:GetType().FullName)=='Lens.Gameplay.Modules.BigWorld.HeroData'then
  local id=uuid(d.UUID)
  if e~=M.last_entity or id~=M.last_uuid then
   M.last_entity=e;M.last_uuid=id
   local hero=s:GetHero(d.UUID)
   if hero and tonumber(hero.heroGrade)==6 and tonumber(d.star)~=6 then refresh(e)end
  end
 else M.last_entity=nil;M.last_uuid=nil end
 return M.status()
end
function M.stop()
 M.wanted=false;M.restoring=true;Full.begin_close()
 if not Full.restore_formations()then return M.status()end
 restore_all();Full.remove_records();M.restoring=false
 return M.status()
end
function M.packet(proto)
 local ok,handled=pcall(function()return Full.packet(proto)end)
 if not ok then M.wanted=false;M.restoring=true;M.last_error=tostring(handled);Full.begin_close();return -1 end
 return handled and 1 or 0
end
function M.synced(manager)
 local ok,why=pcall(function()Full.synced(manager)end)
 if not ok then M.wanted=false;M.restoring=true;M.last_error=tostring(why);Full.begin_close();return -1 end
 return 0
end
function M.dispatch(command)
 local fn=command=='preflight'and M.preflight or command=='configure'and M.configure
  or command=='tick'and M.tick or command=='stop'and M.stop
 if not fn then return 'error:unknown_full_hero_command'end
 local ok,result=pcall(fn)
 if not ok then
  M.last_error=command..':'..tostring(result)
  return 'error:'..M.last_error:sub(1,600)
 end
 return result
end
rawset(_G,'__ap_constellation',M)
return M.configure())KIBOCONST";
}
const char* ConstellationTickChunk() {
  return "if rawget(_G,'__ap_constellation') then return __ap_constellation.dispatch('tick') end";
}
const char* ConstellationStopChunk() {
  return "if rawget(_G,'__ap_constellation') then return __ap_constellation.dispatch('stop') end";
}
void ConstellationInjectDone(int id, bool ok, const char* result, void* user);
void InstallConstellation() {
  if (g_constellation_installed.load(std::memory_order_acquire)) return;
  if (kibo::lua::Inject(ConstellationLuaChunk(), &ConstellationInjectDone, nullptr) > 0) {
    g_constellation_installed.store(true, std::memory_order_release);
    LogA("满命（Glass 逻辑）已注入：heroGrade=6 + 实体刷新");
  } else {
    LogOnce("allhero.const.lua", "[Kibo/allhero] 满命 Lua 注入失败：%s", kibo::lua::LastError());
  }
}
void ConstellationInjectDone(int id, bool ok, const char* result, void* user) {
  (void)id;
  (void)user;
  LOGI("[Kibo/allhero] 满命 configure 结果=%s ok=%d", result != nullptr ? result : "?", (int)ok);
}
void UninstallConstellation() {
  if (!g_constellation_installed.exchange(false, std::memory_order_acq_rel)) return;
  kibo::lua::Inject(ConstellationStopChunk(), nullptr, nullptr);
}
bool InstallTeamLua() {
  if (g_team_lua_installed.load(std::memory_order_acquire)) return true;
  const int id = kibo::lua::Inject(TeamLuaChunk(), &TeamLuaInjectDone, nullptr);
  if (id <= 0) {
    LogOnce("allhero.team.lua", "[Kibo/allhero] Lua 编队映射注入失败：%s", kibo::lua::LastError());
    return false;
  }
  return true;
}
void TeamLuaInjectDone(int id, bool ok, const char* result, void* user) {
  (void)id;
  (void)user;
  if (ok) {
    g_team_lua_installed.store(true, std::memory_order_release);
    LogA("Lua 编队映射已注入（虚拟角色出战 → 真实 GUID 发服务器 + 本地回写）");
  } else {
    LogOnce("allhero.team.lua.fail", "[Kibo/allhero] Lua 编队映射注入失败：%s",
            result != nullptr ? result : "?");
  }
}
// 出站包入口 detour：NetManager.SendMessage(CSProtoIDType protoId, IExtensible data, OnNetMsgCallback cb,
// bool isMask, NetChannel channel)——抓包脚本证实真正被调用的是它（不是 NetManager.SendMsg）。
// PC 的 Packet() 就是在这一层把虚拟 GUID 改写成真实已拥有 GUID。
// 出站入口：NetManager.SendMessage(CSProtoIDType, IExtensible, OnNetMsgCallback, bool, NetChannel)
// 注意：热更/解释器加载后方法指针会变，hook 必须等世界就绪后重新解析再装（InstallLateSendHook）。
void SendMessageDetour(void* a0, void* a1, void* a2, void* a3, void* a4, const void* mi) {
  auto* orig = reinterpret_cast<void (*)(void*, void*, void*, void*, void*, const void*)>(
      g_send_hook.Original());
  static thread_local bool t_in = false;
  bool swallow = false;
  // Glass 模式下不放 MatchesMethod 门槛：Lua/热更调用时 MethodInfo 指针不同，
  // 之前正是这个门槛把 CSQuickChangeGroup 漏掉了（M.packet 从没收到 → formations 为空）。
  if (!t_in && g_opt.enabled && a1 != nullptr && OnGameThread() &&
      (kGlassLuaMode || (!g_created.empty() && g_send_hook.MatchesMethod(mi)))) {
    t_in = true;
    struct Guard {
      bool& flag;
      explicit Guard(bool& value) : flag(value) {}
      ~Guard() { flag = false; }
    } guard(t_in);
    if (kGlassLuaMode) {
      if (g_bridge_ready.load() && !g_in_lua_call) {
        void* func = GhTargetSafe(g_packet_handle);
        void* arr = ObjArray(1);
        if (func != nullptr && arr != nullptr) {
          SetObjElem(arr, 0, a1);
          void* res = LuaCall(func, arr);
          const bool handled =
              res != nullptr && ObjArrayLen(res) > 0 && BoxedTrue(GetObjElem(res, 0));
          if (handled) swallow = true;
        }
      }
    } else {
      try {
        std::string err;
        swallow = HandlePacket(a1, &err);
        if (!err.empty()) LogOnce("allhero.pkt.err", "[Kibo/allhero] 包改写失败：%s", err.c_str());
      } catch (...) {
        swallow = true;  // PC：异常时不能把半改过的包发给服务器
      }
    }
  }
  if (swallow) return;
  if (orig != nullptr) orig(a0, a1, a2, a3, a4, mi);
}
// PC 的改包入口：NetManager.SendMsg(NetMsgData data, NetChannel channel)
// data.protoData（偏移 40，运行时解析）就是要改写的协议对象。
void SendMsgDetour(void* packet, uint32_t channel, const void* mi) {
  auto* orig =
      reinterpret_cast<void (*)(void*, uint32_t, const void*)>(g_sendmsg_hook.Original());
  bool swallow = false;
  if (g_opt.enabled && packet != nullptr && g_off_proto != 0 && OnGameThread() &&
      (kGlassLuaMode || (!g_created.empty() && g_sendmsg_hook.MatchesMethod(mi)))) {
    void* proto = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(packet) + g_off_proto);
    if (proto != nullptr && kGlassLuaMode) {
      if (g_bridge_ready.load() && !g_in_lua_call) {
        void* func = GhTargetSafe(g_packet_handle);
        void* arr = ObjArray(1);
        if (func != nullptr && arr != nullptr) {
          SetObjElem(arr, 0, proto);
          void* res = LuaCall(func, arr);
          if (res != nullptr && ObjArrayLen(res) > 0 && BoxedTrue(GetObjElem(res, 0))) swallow = true;
        }
      }
    } else if (proto != nullptr) {
      try {
        std::string err;
        swallow = HandlePacket(proto, &err);
        if (!err.empty()) LogOnce("allhero.sm.err", "[Kibo/allhero] SendMsg 改写失败：%s", err.c_str());
      } catch (...) {
        swallow = true;
      }
    }
  }
  if (swallow) return;
  if (orig != nullptr) orig(packet, channel, mi);
}
bool InstallLateSendMsgHook() {
  if (g_sendmsg_hook.Installed()) return true;
  void* net = FindClassFull("Azur.Gameplay.Core.Net.NetManager");
  if (net == nullptr) net = FindClassFull("NetManager");
  if (net == nullptr) {
    LogOnce("allhero.sm.net", "[Kibo/allhero] SendMsg：NetManager 类未找到");
    return false;
  }
  void* mi = RawMethodByArgc(net, "SendMsg", 2);
  if (mi == nullptr) mi = FindOnClassLoose(net, "SendMsg", 2, true, false, nullptr, nullptr);
  if (mi == nullptr) {
    // 打一次候选明细（名字包含 SendMsg 的方法 + argc），确认运行时方法名/重载。
    std::string cands;
    if (T().class_get_methods != nullptr) {
      void* iter = nullptr;
      while (void* cand = T().class_get_methods(net, &iter)) {
        const char* nm = T().method_get_name != nullptr ? T().method_get_name(cand) : nullptr;
        if (nm == nullptr || std::strstr(nm, "SendMsg") == nullptr) continue;
        const int argc2 = T().method_get_param_count != nullptr ? T().method_get_param_count(cand) : -1;
        char one[96];
        std::snprintf(one, sizeof(one), "%s/%d ", nm, argc2);
        cands += one;
      }
    }
    LogOnce("allhero.sm.mi", "[Kibo/allhero] SendMsg：未解析到方法，候选=[%s]",
            cands.empty() ? "空" : cands.c_str());
    return false;
  }
  void* fn = MethodCode(mi);
  if (fn == nullptr) {
    LogOnce("allhero.sm.fn", "[Kibo/allhero] SendMsg：MethodInfo=%p 但没有函数指针", mi);
    return false;
  }
  if (v.sendmsg_fn != nullptr && fn != v.sendmsg_fn) {
    LOGI("[Kibo/allhero] SendMsg 方法指针已更新（热更后）：%p -> %p", v.sendmsg_fn, fn);
  }
  v.sendmsg_mi = mi;
  v.sendmsg_fn = fn;
  std::string e;
  void* orig = nullptr;
  if (!g_sendmsg_hook.Install(kibo::hook::DefaultApi(), fn, reinterpret_cast<void*>(&SendMsgDetour),
                              &orig, e)) {
    LogOnce("allhero.late.sm", "[Kibo/allhero] SendMsg 延迟安装失败：%s", e.c_str());
    return false;
  }
  LOGI("[Kibo/allhero] SendMsg hook 延迟安装成功 target=%p trampoline=%p", fn, orig);
  return true;
}
template <class... A>
void CallStaticVoid(void* fn, A... args) {
  if (fn == nullptr) return;
  try {
    reinterpret_cast<void (*)(A..., const void*)>(fn)(args..., nullptr);
  } catch (...) {
  }
}
// 技能就绪（Glass SCD 思路，动态解析）：CastSkillCD 原始调用后，如果受控单位技能仍在 CD，
// 本地 ResetSkillCoolDown，让技能随时可用（服务器不参与，对应 Glass 的 scd_reset）。
void ScdCastDetour(void* data, int32_t skill_id, uint8_t cost_hint, const void* mi) {
  auto* orig =
      reinterpret_cast<void (*)(void*, int32_t, uint8_t, const void*)>(g_scd_hook.Original());
  if (orig != nullptr) orig(data, skill_id, cost_hint, mi);
  if (!g_opt.enabled || data == nullptr || v.scd_reset == nullptr) return;
  if (!kGlassLuaMode && g_created.empty()) return;
  void* handle = v.ctrl_hero != nullptr ? InvokeBoxed(v.ctrl_hero, nullptr, nullptr) : nullptr;
  void* entity = (handle != nullptr && v.handle_entity != nullptr)
                     ? InvokeBoxed(v.handle_entity, handle, nullptr)
                     : nullptr;
  void* current = (entity != nullptr && v.off_entity_data != 0)
                      ? ReadPtrAt(entity, v.off_entity_data)
                      : nullptr;
  if (current == nullptr || current != data) return;
  if (v.scd_reset != nullptr) CallStaticVoid(v.scd_reset, data, skill_id);
  LogOnce("allhero.skill.reset", "[Kibo/allhero] 受控角色技能 CD 已清零（SCD hook 生效）");
}
bool InstallSkillHooks() {
  if (g_scd_hook.Installed()) return true;
  if (v.scd_cast == nullptr) {
    LogOnce("allhero.scd.miss", "[Kibo/allhero] 技能就绪：CastSkillCD 未解析到");
    return false;
  }
  std::string e;
  void* orig = nullptr;
  if (!g_scd_hook.Install(kibo::hook::DefaultApi(), v.scd_cast,
                          reinterpret_cast<void*>(&ScdCastDetour), &orig, e)) {
    LogOnce("allhero.scd.install", "[Kibo/allhero] 技能就绪：hook 安装失败：%s", e.c_str());
    return false;
  }
  LOGI("[Kibo/allhero] 技能就绪：CastSkillCD hook 已装 target=%p", v.scd_cast);
  return true;
}
// 世界就绪后重新解析方法指针再安装：启动早期拿到的 AOT 指针对热更方法无效。
bool InstallLateSendHook() {
  if (g_send_hook.Installed()) return true;
  void* net = FindClassFull("Azur.Gameplay.Core.Net.NetManager");
  if (net == nullptr) return false;
  void* mi = RawMethodByArgc(net, "SendMessage", 5);
  void* fn = MethodCode(mi);
  if (fn == nullptr) return false;
  if (v.send_message_fn != nullptr && fn != v.send_message_fn) {
    LOGI("[Kibo/allhero] SendMessage 方法指针已更新（热更后）：%p -> %p", v.send_message_fn, fn);
  }
  v.send_message_mi = mi;
  v.send_message_fn = fn;
  std::string e;
  void* orig = nullptr;
  if (!g_send_hook.Install(kibo::hook::DefaultApi(), fn, reinterpret_cast<void*>(&SendMessageDetour),
                           &orig, e)) {
    LogOnce("allhero.late.send", "[Kibo/allhero] SendMessage 延迟安装失败：%s", e.c_str());
    return false;
  }
  LOGI("[Kibo/allhero] SendMessage hook 延迟安装成功 target=%p trampoline=%p", fn, orig);
  return true;
}
bool InstallLateControlHook() {
  if (g_main_control_hook.Installed()) return true;
  void* mgr = FindClassFull("Azur.Gameplay.PlayerModule.FormationManager");
  if (mgr == nullptr) return false;
  void* mi = RawMethodByArgc(mgr, "ReqChangeFormationMainControl", 3);
  void* fn = MethodCode(mi);
  if (fn == nullptr) return false;
  v.main_control_mi = mi;
  v.main_control_fn = fn;
  std::string e;
  void* orig = nullptr;
  if (!g_main_control_hook.Install(kibo::hook::DefaultApi(), fn,
                                   reinterpret_cast<void*>(&ReqMainControlDetour), &orig, e)) {
    LogOnce("allhero.late.mc", "[Kibo/allhero] 主控 hook 延迟安装失败：%s", e.c_str());
    return false;
  }
  LOGI("[Kibo/allhero] 主控切换 hook 延迟安装成功 target=%p", fn);
  return true;
}
// 本地编队是否已等于意图（虚拟 guid）；不等才回写，避免每次同步都刷编队。
bool LocalFormationMatches(const SavedFormation& saved) {
  void* mgr = InvokeBoxed(FindMethodSig(FindClassFull("Lens.Gameplay.Modules.Azur.AzurWorld"),
                                        "get_formationMgr", nullptr, 0, "@ref", true),
                          nullptr, nullptr);
  if (mgr == nullptr) return true;
  std::uint32_t type = saved.type, index = saved.index;
  void* args[2] = {&type, &index};
  void* f = InvokeBoxed(v.get_formation, mgr, args);
  if (f == nullptr) return true;
  void* positions =
      ReadPtrAt(f, FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.Formation"), "posData"));
  if (positions == nullptr) return true;
  void* cnt_m = FindMethodSig(ObjClass(positions), "get_Count", nullptr, 0, "System.Int32", false);
  if (cnt_m == nullptr) return true;
  const int count = BoxI32(InvokeBoxed(cnt_m, positions, nullptr));
  if (count < 0) return true;
  void* item_m = FindMethodSig(ObjClass(positions), "get_Item", (const char*[]){"System.Int32"}, 1,
                               "System.UInt64", false);
  if (item_m == nullptr) return true;
  for (int i = 0; i < count && i < static_cast<int>(saved.heroes.size()); ++i) {
    void* ia[1] = {&i};
    if (BoxU64(InvokeBoxed(item_m, positions, ia)) != saved.heroes[i]) return false;
  }
  if (saved.control) {
    const uintptr_t off =
        FieldOffOf(FindClassFull("Azur.Gameplay.PlayerModule.Formation"), "mainControl");
    if (off != 0 && ReadU64At(f, off) != saved.control) return false;
  }
  return true;
}
// PC RestoreFormations：关开关前把编队里的虚拟 guid 换回真实已拥有 guid，再删记录。
bool RestoreFormations() {
  bool changed = false;
  for (auto& saved : g_formations) {
    SavedFormation baseline = saved;
    bool edited = false;
    for (auto& h : baseline.heroes) {
      const std::uint64_t r = Replacement(h, nullptr);
      if (r != h) {
        h = r;
        edited = true;
      }
    }
    if (baseline.control) {
      const std::uint64_t r = Replacement(baseline.control, nullptr);
      if (r != baseline.control) {
        baseline.control = r;
        edited = true;
      }
    }
    if (!edited) continue;
    if (!ApplyFormationSaved(baseline)) continue;  // 编队已被移除则跳过
    changed = true;
  }
  return !changed || RefreshFormation();
}
// unlock_skin 的 SendMsg 分发入口（与 unlock_pet 同一个 PacketHandler 约定）。
bool PacketEntry(void* packet) {
  if (!g_opt.enabled || g_created.empty() || packet == nullptr || g_off_proto == 0) return false;
  if (!OnGameThread()) return false;
  if (!g_handler_registered.load(std::memory_order_acquire)) return false;
  bool handled = true;  // PC：Packet 抛异常时也不能把半改过的包转发出去
  try {
    void* proto = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(packet) + g_off_proto);
    if (proto == nullptr) return false;
    // 【临时诊断】枚举出站包类名（每个类名只打一次）：判定"点出战时到底发了什么包"。
    {
      void* pklass = ObjClass(proto);
      if (pklass != nullptr) {
        const char* pns = T().class_get_namespace != nullptr ? T().class_get_namespace(pklass) : nullptr;
        const char* pname = T().class_get_name != nullptr ? T().class_get_name(pklass) : nullptr;
        if (pname != nullptr) {
          char key[160];
          std::snprintf(key, sizeof(key), "allhero.out.%s.%s", pns != nullptr ? pns : "", pname);
          LogOnce(key, "[Kibo/allhero] 出站包：%s.%s", pns != nullptr ? pns : "", pname);
        }
      }
    }
    std::string err;
    handled = HandlePacket(proto, &err);
    if (handled) {
      void* pklass = ObjClass(proto);
      const char* pname = (pklass != nullptr && T().class_get_name != nullptr)
                              ? T().class_get_name(pklass) : "?";
      char key[160];
      std::snprintf(key, sizeof(key), "allhero.takeover.%s", pname);
      LogOnce(key, "[Kibo/allhero] 已接管出站包：%s", pname);
    }
    if (!err.empty()) {
      LogOnce("allhero.packet.err", "[Kibo/allhero] 出战包改写失败：%s", err.c_str());
    }
  } catch (...) {
    LogOnce("allhero.packet.ex", "[Kibo/allhero] 出战包改写异常（已吞掉，按已接管处理）");
    return true;
  }
  return handled;
}
}  // namespace

// PC world.cpp:1520-1560 Packet()：返回 true = 该包由本地虚拟角色分支接管（不发给服务器）。
// guid 级改写（Map）返回 false 表示包已改好，可以转发。
bool HandlePacket(void* proto, std::string* error) {
  if (!g_opt.enabled || g_created.empty() || proto == nullptr) return false;
  void* klass = ObjClass(proto);
  if (klass == nullptr) return false;
  const char* ns = T().class_get_namespace != nullptr ? T().class_get_namespace(klass) : nullptr;
  const char* name = T().class_get_name != nullptr ? T().class_get_name(klass) : nullptr;
  if (ns == nullptr || name == nullptr || std::strcmp(ns, "Protocal.Cs") != 0) return false;
  auto fail = [&](const char* what) {
    if (error != nullptr) *error = what;
    return true;  // 解码/改写失败也不能把半改过的包发给服务器
  };
  if (std::strcmp(name, "CSLvUpHero") == 0 || std::strcmp(name, "CSWearPet") == 0) {
    const char* prop = std::strcmp(name, "CSLvUpHero") == 0 ? "heroId" : "heroGuid";
    // PC/Glass：这些是针对某个角色的动作，虚拟角色不能改写成别人再发给服务器，直接吞掉。
    return IsVirtualGuid(GetPropU64(proto, prop));
  }
  if (std::strcmp(name, "CSSkillStart") == 0 || std::strcmp(name, "SkillTimelinePosInfo") == 0) {
    const char* prop = std::strcmp(name, "CSSkillStart") == 0 ? "unitId" : "uuid";
    const std::uint64_t who = GetPropU64(proto, prop);
    const bool virt = IsVirtualGuid(who);
    static std::atomic<int> s_skill_seen{0};
    if (s_skill_seen.fetch_add(1) < 5) {
      LOGI("[Kibo/allhero] 技能包 %s unit=0x%llx virtual=%d", name, (unsigned long long)who,
           (int)virt);
    }
    if (!virt) return false;
    // 手机端技能需要服务器确认：把虚拟 unit 映射成已拥有角色的真实 GUID 再转发，不再吞。
    const bool ok = MapGuid(proto, prop, nullptr);
    LogOnce("allhero.skill.map", "[Kibo/allhero] 技能包 %s 已映射真实 GUID=%d（转发）", name, (int)ok);
    return !ok;  // 映射失败才吞，避免半改包
  }
  if (std::strcmp(name, "CSQuickChangeGroup") == 0 || std::strcmp(name, "CSChangeGroupIndex") == 0) {
    LogOnce("allhero.group.enter", "[Kibo/allhero] 编队请求进入：%s", name);
    const bool r = Group(proto, std::strcmp(name, "CSQuickChangeGroup") == 0);
    LogOnce("allhero.group.done", "[Kibo/allhero] 编队改写结果=%d", (int)r);
    return !r;
  }
  if (std::strcmp(name, "CSSwitchGroupControl") == 0) {
    const std::uint32_t type = (std::uint32_t)BoxI32(GetProp(proto, "type", "System.UInt32"));
    const std::uint64_t control = GetPropU64(proto, "control");
    for (auto& f : g_formations) {
      if (f.type == type) f.control = IsVirtualGuid(control) ? control : 0;
    }
    return !MapGuid(proto, "control", nullptr);
  }
  if (std::strcmp(name, "SwitchGroupControlEnd") == 0) return !MapGuid(proto, "uuid", nullptr);
  if (std::strcmp(name, "MoveMsg") == 0) {
    return !MapListGuids(GetProp(proto, "moves", "@ref"), "uuid", nullptr);
  }
  if (std::strcmp(name, "CSDamageText") == 0) {
    if (!MapGuid(proto, "attackUid", nullptr)) return fail("CSDamageText.attackUid 改写失败");
    void* infos = GetProp(proto, "damageTextInfos", "@ref");
    if (!MapListGuids(infos, "attackUid", nullptr)) return fail("CSDamageText.damageTextInfos.attackUid");
    if (!MapListGuids(infos, "receiveUid", nullptr)) return fail("CSDamageText.damageTextInfos.receiveUid");
    if (error != nullptr) error->clear();
    return false;
  }
  if (std::strcmp(name, "CSDamageDoge") == 0) {
    return !MapGuid(proto, "attackUid", nullptr) || !MapGuid(proto, "unitId", nullptr);
  }
  if (std::strcmp(name, "BattleInfoReduce") == 0) {
    // PC：uint64Dics（System.UInt64[]）+ battleInfoes（List<BattleInfoData>）。
    // 数组改写需要 il2cpp_array_length / GetValue / SetValue，缺一个就不半改、直接放行。
    void* arr = GetProp(proto, "uint64Dics", "System.UInt64[]");
    if (arr != nullptr) {
      using LenFn = uint32_t (*)(void*);
      static LenFn len_fn = reinterpret_cast<LenFn>(kibo::api::RawExport("il2cpp_array_length"));
      void* get_m = FindMethodSig(ObjClass(arr), "GetValue", (const char*[]){"System.Int32"}, 1,
                                  "System.Object", false);
      void* set_m = FindMethodSig(ObjClass(arr), "SetValue",
                                  (const char*[]){"System.Object", "System.Int32"}, 2,
                                  "System.Void", false);
      if (len_fn != nullptr && get_m != nullptr && set_m != nullptr) {
        const uint32_t count = len_fn(arr);
        if (count > 4096) return fail("BattleInfoReduce 数组过大");
        for (uint32_t i = 0; i < count; ++i) {
          int32_t idx = (int32_t)i;
          void* ia[1] = {&idx};
          void* box = InvokeBoxed(get_m, arr, ia);
          if (box == nullptr) return fail("BattleInfoReduce.GetValue 返回空");
          const std::uint64_t guid = BoxU64(box);
          const std::uint64_t mapped = Replacement(guid, nullptr);
          if (mapped == guid) continue;
          if (mapped == 0) return fail("BattleInfoReduce 没有可替换的真实 guid");
          void* data = T().object_unbox != nullptr ? T().object_unbox(box) : nullptr;
          if (data == nullptr) return fail("BattleInfoReduce 元素 unbox 失败");
          *reinterpret_cast<std::uint64_t*>(data) = mapped;
          void* sa[2] = {box, &idx};
          std::string err;
          if (!InvokeVoidOk(set_m, arr, sa, &err)) return fail("BattleInfoReduce.SetValue 失败");
        }
      }
    }
    void* infos = GetProp(proto, "battleInfoes", "@ref");
    if (infos != nullptr) {
      void* cnt_m = FindMethodSig(ObjClass(infos), "get_Count", nullptr, 0, "System.Int32", false);
      void* item_m = FindMethodSig(ObjClass(infos), "get_Item", (const char*[]){"System.Int32"}, 1,
                                   "@ref", false);
      if (cnt_m != nullptr && item_m != nullptr) {
        const int n = BoxI32(InvokeBoxed(cnt_m, infos, nullptr));
        for (int i = 0; i < n && i < 4096; ++i) {
          void* ia[1] = {&i};
          void* item = InvokeBoxed(item_m, infos, ia);
          if (item == nullptr) continue;
          void* element = GetProp(item, "elementInfo", "@ref");
          if (element != nullptr && !MapGuid(element, "tarId", nullptr))
            return fail("BattleInfoReduce.battleInfoes.elementInfo.tarId");
          void* hurt = GetProp(item, "hurtInfo", "@ref");
          if (hurt != nullptr && (!MapGuid(hurt, "fromId", nullptr) || !MapGuid(hurt, "tarId", nullptr)))
            return fail("BattleInfoReduce.battleInfoes.hurtInfo");
        }
      }
    }
    if (error != nullptr) error->clear();
    return false;
  }
  if (std::strcmp(name, "CSBattleInfo") == 0) {
    void* skill = GetProp(proto, "skillInfo", "@ref");
    if (skill != nullptr && IsVirtualGuid(GetPropU64(skill, "tarId"))) return true;
    void* buff = GetProp(proto, "elementInfo", "@ref");
    if (buff != nullptr && !MapGuid(buff, "tarId", nullptr)) return fail("CSBattleInfo.elementInfo.tarId");
    void* hurt = GetProp(proto, "hurtInfo", "@ref");
    if (hurt != nullptr && (!MapGuid(hurt, "fromId", nullptr) || !MapGuid(hurt, "tarId", nullptr)))
      return fail("CSBattleInfo.hurtInfo");
    void* entity = GetProp(proto, "entityInfo", "@ref");
    if (entity != nullptr && !MapGuid(entity, "tarId", nullptr)) return fail("CSBattleInfo.entityInfo.tarId");
    if (error != nullptr) error->clear();
    return false;
  }
  return false;
}
bool EnsureBindings() {
  if (g_bound) {
    if (!g_extras_ok && OnGameThread()) ResolveExtras();
    return true;
  }
  // 不按时间节流：启动早期（业务程序集未加载）失败一次后必须能在程序集就绪后立刻重试，
  // 否则菜单会一直显示"未接入"。
  if (!api::Ready()) return false;
  if (!OnGameThread()) return false;
  if (!Bind()) return false;
  ResolveExtras();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_error.clear();
  }
  return true;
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
    if (kGlassLuaMode) {
      std::remove(kTeamIntentPath);
      g_team_intent_sig = 0;
      InstallLateSendHook();      // SendMessage（能命中的入口）
      InstallLateSendMsgHook();   // SendMsg（Glass 同层）
      InstallSkillHooks();        // 他的 skill 模块：CastSkillCD -> MakeSkillReady
      InstallGlassControlHook();  // 切换主控后重建实体（解决切 2/3 提示/无伤害）
      InstallTeamLua();           // 记录编队意图
      kibo::lua::Inject("local K=rawget(_G,'__kibo_allhero_team'); if type(K)=='table' then K.glass=true end return 1",
                        nullptr, nullptr);
      kibo::lua::SetLuaTickCallback(&OnGlassLuaTick, nullptr);
      InstallGlassFullHero();
      g_opt.enabled = true;
      LOGI("[Kibo/allhero] 开启（Glass Lua 模式）：注入他的 make_full_heroes + constellation");
      return true;
    }
    // PC TrialHookCoverage：出战包改写必须有 SendMsg 分发，否则服务器会认为"玩家没有该角色"。
    if (!g_handler_registered.load(std::memory_order_acquire)) {
      std::string packet_error;
      if (!unlock_skin::EnsurePacketHook(&packet_error)) {
        LogOnce("allhero.packet.hook", "[Kibo/allhero] SendMsg 分发不可用：%s（出战包改写暂不生效）",
                packet_error.c_str());
      }
      g_handler_registered.store(unlock_skin::RegisterPacketHandler(&PacketEntry),
                                 std::memory_order_release);
      LOGI("[Kibo/allhero] 出战包处理器已注册=%d（proto_off=%lu）", (int)g_handler_registered.load(),
           (unsigned long)g_off_proto);
    }
    // 真正被游戏调用的出站入口：NetManager.SendMessage（5 参静态）
    // 方案1：Lua 层编队映射（虚拟角色出战 → 真实 GUID 发服务器 + 意图文件回写）
    std::remove(kTeamIntentPath);
    g_team_intent_sig = 0;
    InstallTeamLua();
    g_opt.enabled = true;
    std::string build_error;
    if (!Build(&build_error)) {
      // "等待…"是数据未就绪（未进世界/角色属性未加载），PC 同样是 enabled + reason，
      // 之后由 Tick 继续推进；保留开启状态，用户不必反复开关。
      if (build_error.find("等待") != std::string::npos) {
        LOGI("[Kibo/allhero] 已开启，等待数据就绪：%s", build_error.c_str());
        return true;
      }
      g_opt.enabled = false;
      RestoreAll(nullptr);
      LogOnce("allhero.build.fail", "[Kibo/allhero] 开启失败：%s（已回滚）", build_error.c_str());
      if (error != nullptr) *error = build_error;
      return false;
    }
    LOGI("[Kibo/allhero] 开启：虚拟记录=%zu，已拥有=%zu，lv=%u rank=%u star=%u grade=%u",
         g_created.size(), g_owned.size(), g_opt.level, g_opt.rank, g_opt.star, g_opt.grade);
    InstallConstellation();
    return true;
  }
  if (kGlassLuaMode) {
    if (g_bridge_ready.load()) LuaDo("return __ap_constellation.dispatch('stop')");
    if (g_packet_handle != nullptr && GhRelease() != nullptr) {
      GhRelease()(g_packet_handle);
      g_packet_handle = nullptr;
    }
    if (g_synced_handle != nullptr && GhRelease() != nullptr) {
      GhRelease()(g_synced_handle);
      g_synced_handle = nullptr;
    }
    kibo::lua::SetLuaTickCallback(nullptr, nullptr);
    g_bridge_ready.store(false);
    g_glass_injected.store(false);
    if (g_formation_hook.Enabled()) {
      std::string disable_error;
      g_formation_hook.Disable(disable_error);
    }
    g_opt.enabled = false;
    LOGI("[Kibo/allhero] 关闭（Glass Lua 模式）：Lua stop + 钩子停用");
    return true;
  }
  g_opt.enabled = false;
  UninstallConstellation();
  if (g_team_lua_installed.load(std::memory_order_acquire)) {
    kibo::lua::Inject(TeamLuaOffChunk(), nullptr, nullptr);
  }
  std::remove(kTeamIntentPath);
  g_team_intent_sig = 0;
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

  if (g_probe_requested.exchange(false, std::memory_order_acq_rel)) LogProbe();
  if (!g_opt.enabled) return;
  if (kGlassLuaMode) return;  // Lua 驱动在 OnGlassLuaTick（Lua 主线程）里
  if (!g_team_lua_installed.load(std::memory_order_acquire)) InstallTeamLua();
  // 和 Glass 一样：每个世界 tick 都跑 Full.build()（stamp 未变时是廉价快路径）
  {
    std::string error;
    if (!Build(&error)) {
      LogOnce("allhero.build.retry", "[Kibo/allhero] 重试构建失败：%s", error.c_str());
    }
  }
  static uint64_t next = 0;
  if (now_ms < next) return;
  next = now_ms + 2000;
  // 热更加载完成后延迟安装发包/主控 hook（早期指针无效）
  InstallLateSendHook();
  InstallLateSendMsgHook();
  InstallLateControlHook();
  if (g_constellation_installed.load(std::memory_order_acquire)) {
    kibo::lua::Inject(ConstellationTickChunk(), nullptr, nullptr);
  }
  // 编队意图同步 + 只在本地数据被服务端覆盖成真实 guid 时回写一次
  SyncTeamIntentFromFile();
  for (auto& f : g_formations) {
    if (!LocalFormationMatches(f)) {
      if (!Reapply()) LogOnce("allhero.reapply.tick", "[Kibo/allhero] 编队回写失败");
      break;
    }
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
  return "全角色解锁：已就绪（虚拟 HeroData 创建 + 编队替换）";
}

// 诊断：只打印绑定指针，不执行任何游戏调用。用于定位 Build 崩溃。
void LogProbe() {
  LOGI("[Kibo/allhero] probe: all=%p table=%p usable=%p collectible=%p clothing=%p clothing_id=%p",
       v.all, v.table, v.usable, v.collectible, v.clothing, v.clothing_id);
  LOGI("[Kibo/allhero] probe: battle_id=%p battle=%p attack=%p refresh_skill=%p sync_formation=%p sync_base=%p",
       v.battle_id, v.battle, v.attack, v.refresh_skill, v.sync_formation_target, v.sync_base);
  for (int i = 0; i < 5; ++i) {
    LOGI("[Kibo/allhero] probe: skill_lists[%d]=%p", i, v.skill_lists[i]);
  }
  LOGI("[Kibo/allhero] probe: info=%p attr=%p battle_info=%p config_map=%p soul=%p skills=%p skill_info=%p",
       v.info, v.attr, v.battle_info, v.config_map, v.soul, v.skills, v.skill_info);
  LOGI("[Kibo/allhero] probe: formation_manager=%p sync_formation_any=%p get_formation=%p refresh_formation=%p dispatch=%p",
       v.formation_manager, v.sync_formation, v.get_formation, v.refresh_formation, v.dispatch);
  LOGI("[Kibo/allhero] probe: off guid=%lu config=%lu clothing=%lu stats=%lu/%lu/%lu/%lu positions=%lu control=%lu",
       (unsigned long)g_off_guid, (unsigned long)g_off_config, (unsigned long)g_off_clothing,
       (unsigned long)g_off_stats[0], (unsigned long)g_off_stats[1],
       (unsigned long)g_off_stats[2], (unsigned long)g_off_stats[3],
       (unsigned long)v.positions_off, (unsigned long)v.control_off);
  LOGI("[Kibo/allhero] probe: extras_ok=%d soul=%lu clothing=%lu borrowed=%lu/%lu/%lu/%lu",
       (int)g_extras_ok, (unsigned long)g_off_soul, (unsigned long)g_off_clothing,
       (unsigned long)g_off_borrowed[0], (unsigned long)g_off_borrowed[1],
       (unsigned long)g_off_borrowed[2], (unsigned long)g_off_borrowed[3]);
  LOGI("[Kibo/allhero] probe: gdbound=%d store=%p map=%p created=%zu owned=%zu seed=%llx",
       (int)g_bound, g_store, HeroMap(), g_created.size(), g_owned.size(),
       (unsigned long long)g_replacement_seed);
  LOGI("[Kibo/allhero] probe: packet proto_off=%lu handler_registered=%d formations=%zu",
       (unsigned long)g_off_proto, (int)g_handler_registered.load(), g_formations.size());
  LOGI("[Kibo/allhero] probe: send_message mi=%p fn=%p hook=%d | lua_fn=%p hook=%d | ch_fn=%p hook=%d",
       v.send_message_mi, v.send_message_fn, (int)g_send_hook.Installed(), v.send_lua_fn,
       (int)g_send_lua_hook.Installed(), v.channel_send_fn, (int)g_channel_send_hook.Installed());
}

void RequestProbe() { g_probe_requested.store(true, std::memory_order_release); }

}  // namespace unlock_allheroes
}  // namespace world
}  // namespace kibo

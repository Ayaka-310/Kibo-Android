// Kibo 悬浮窗菜单渲染器（M1 骨架）
//
// 结构完全来自 kibo::MenuModel（spec/menu.json 解析结果），本文件只做 ImGui 绘制：
//   - 左侧 10 页导航 + 页内 tab + 卡片分区；
//   - toggle/slider/int/combo/button 可操作（状态只在本次菜单存活期内保留），
//     但不接入游戏、不写配置；行尾提示「未接入」，页面顶部状态行「可操作但不生效」；
//   - 标题栏拖动、右下角缩放（0.8~1.6）写回 MenuState；不做折叠（关闭即退出）；
//   - MenuUiTouch 把 down/move/up 映射到 ImGui IO，无鼠标后端也能点击。
//
// 这里没有任何游戏逻辑 / 网络 / IPC 调用，也不读写游戏状态。
#include "kibo/menu_ui.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "imgui.h"
#include "log.hpp"

namespace kibo {
namespace {

// ---------------------------------------------------------------- 常量与颜色
constexpr float kMinScale = 0.8f;
constexpr float kMaxScale = 1.5f;
constexpr float kBaseWidth = 860.0f;  // scale=1 时的悬浮窗尺寸
constexpr float kBaseHeight = 580.0f;
constexpr float kTitleHeight = 46.0f;
constexpr float kFooterHeight = 26.0f;
constexpr float kNavWidth = 160.0f;
constexpr float kFontSize = 20.0f;

const ImVec4 kAccent(0.31f, 0.64f, 1.00f, 1.00f);  // Kibo 蓝
const ImVec4 kWarn(0.98f, 0.72f, 0.28f, 1.00f);    // 状态行琥珀色
const ImVec4 kWindowBg(0.070f, 0.078f, 0.094f, 0.985f);
const ImVec4 kTitleBg(0.098f, 0.110f, 0.133f, 1.000f);
const ImVec4 kNavBg(0.086f, 0.096f, 0.115f, 1.000f);
const ImVec4 kContentBg(0.070f, 0.078f, 0.094f, 0.000f);
const ImVec4 kCardBg(0.118f, 0.132f, 0.157f, 1.000f);
const ImVec4 kCardBorder(0.180f, 0.207f, 0.247f, 0.900f);
const ImVec4 kText(0.900f, 0.922f, 0.949f, 1.000f);
const ImVec4 kTextDim(0.560f, 0.600f, 0.660f, 1.000f);
const ImVec4 kAccentBg(0.145f, 0.247f, 0.400f, 0.850f);  // 导航/tab 选中底色
const ImVec4 kHoverBg(0.165f, 0.190f, 0.230f, 0.800f);
const ImVec4 kFooterBg(0.086f, 0.096f, 0.115f, 1.000f);

// 菜单 spec 里出现过的全部 CJK / 全角字符（422 个，从 spec/menu.json 的 label 汇总）。
// 传统字体 atlas 需要显式字形范围；后端支持 ImGuiBackendFlags_RendererHasTextures 时
// 该范围会被忽略（动态 atlas 按需光栅化），因此兼顾新旧两条路径。
const char* const kMenuGlyphs =
    "一上下不与专世业丢个中主义书于互交产亮仅件任传伤位作侧保倍倒停光免入全关具内写农冲决冷出击分切列别到制刷刺前剧功加务动励"
    "化午单卡即却原去发取叠可台右名后向启吸呼命商园困围图地场坏坐型城境备复外多夜大天失头奇奖委子字存学完定宝实害家容宿密对导"
    "局屏展属已币帧常干并序库店度座廓延建开异式引张强当录待必快态性怪总恢悬情戏或战戮所托扩扫扮扰技折抢拖招拾持指按捉捕换据捷"
    "排探接控推描提播操支收攻放敌救教数文斗料新方无日时昏星显晨暂暴更最有朝未本机杀材条板析果枢架查标栏框档检模次止正死殊段每"
    "毕气水沿法波注活浇测浮消清游源满激点热烹片牧物特率玩环现球理生用田由画界的皮目瞬瞳石矿破示禁离种科秒称移空突窗立站等筑筛"
    "算箭箱籍类索级绑结续编缩罩置肤胜能脉脱自舍色节英范获菜蓝蔽藏虚蛋血补表装覆观规视觉角解触计认记设词话询语读象货贴费资距跳"
    "身轮载达过近进连迷送选途速道遮邮部配醒采重野量钓锁锅锚键镜闪闭间队防附限除随隐隔雄集零雷雾靠面韧音页项领题风饪骨高鱼黄默"
    "倒农列呼序总按排热田菜表计配没"  // 队友新增文案（家园/剧情/统计/配置）用到的字
    "（）";
// 标点/符号区段（含 ...、-、・、全角括号等）
const ImWchar kPunctRanges[] = {
    0x0020, 0x00FF,  // Basic Latin + Latin-1 Supplement
    0x2000, 0x206F,  // General Punctuation
    0x3000, 0x30FF,  // CJK Symbols/Punctuation、假名
    0xFF00, 0xFFEF,  // Half-width / Full-width forms
    0,
};

// 渲染器内部状态：窗口矩形用于触摸命中判断；MenuState 里的 pos/scale 是宿主持久化数据
ImVec2 g_win_pos(0.0f, 0.0f);
ImVec2 g_win_size(0.0f, 0.0f);
bool g_win_valid = false;

// ---------------------------------------------------------------- 宿主窗口同步状态
// 宿主（Java OverlayService）把 WindowManager 窗口设成"当前可见内容"大小，这里负责
// 给出菜单/小球的屏幕矩形。窗口内的 ImGui 坐标系从 (0,0) 开始，屏幕尺寸单独记录。
int g_screen_w = 0;
int g_screen_h = 0;
int g_visible_mode = 0;  // 0=隐藏 1=菜单 2=小球
int g_ball_x = 0;
int g_ball_y = 0;
int g_ball_w = 0;
int g_ball_h = 0;
// 最近一次 MenuState 的位姿（由 MenuUiFrame / 宿主 nativeSetState 写入）。
// MenuUiGetRect 在首帧渲染前也要能返回菜单矩形，所以不能只依赖渲染线程的局部 state。
float g_state_x = 40.0f;
float g_state_y = 60.0f;
float g_state_scale = 1.0f;

bool g_touch_capture = false;
bool g_scroll_drag = false;      // 本次触摸是否用于拖动滚动（而不是操作控件）
float g_scroll_last_y = 0.0f;
ImVector<ImWchar> g_font_ranges;
int g_last_page = -1;
int g_last_tab = -1;
bool g_reset_scroll = false;

// 控件本地状态（M1 只做界面：可点可选可拖，但不接入游戏，也不落盘）
std::map<std::string, bool> g_toggle_state;
std::map<std::string, double> g_num_state;
// 文本类控件的当前值 + 待处理的原生输入请求（"id\ncurrent"）
std::map<std::string, std::string> g_text_state;
std::string g_text_req;
MenuModel* g_model_ptr = nullptr;
MenuState* g_state_ptr = nullptr;  // 当前菜单模型（MenuUiFrame 每帧更新），供文本回填用
std::map<std::string, int> g_combo_state;
// 动态下拉选项（来自游戏进程：宿舍换装等）：id -> [(value,label)]
std::map<std::string, std::vector<std::pair<std::string, std::string>>> g_combo_dynamic;
std::map<std::string, bool> g_available;
MenuChangeCallback g_change_cb = nullptr;
double g_unhooked_hint_at = -100.0;

bool ControlAvailable(const Control& c) {
  auto it = g_available.find(c.id);
  return it != g_available.end() && it->second;
}
void EmitChange(const Control& c, int type, double value, const char* text) {
  if (g_change_cb != nullptr) g_change_cb(c.id.c_str(), type, value, text);
}  // 最近一次操作控件的时刻（1.2s 内显示「未接入」提示）

bool& ToggleStateOf(const Control& c) {
  // 默认一律不勾：spec 里的 default=true 只是 Kibo 的初始配置（例如 ESP 的子项、贴地、无上限），
  // 不代表游戏里真的启用了；一进菜单全是勾选容易误导用户。
  auto it = g_toggle_state.find(c.id);
  if (it == g_toggle_state.end()) it = g_toggle_state.emplace(c.id, false).first;
  (void)c.def_bool;
  return it->second;
}
double& NumberStateOf(const Control& c) {
  auto it = g_num_state.find(c.id);
  if (it == g_num_state.end()) it = g_num_state.emplace(c.id, c.def_num).first;
  return it->second;
}
int& ComboStateOf(const Control& c) {
  auto it = g_combo_state.find(c.id);
  if (it == g_combo_state.end()) {
    int sel = 0;
    char num[32];
    std::snprintf(num, sizeof(num), "%lld", static_cast<long long>(std::llround(c.def_num)));
    for (size_t i = 0; i < c.options.size(); ++i) {
      if (c.options[i].first == num) { sel = static_cast<int>(i); break; }
    }
    it = g_combo_state.emplace(c.id, sel).first;
  }
  return it->second;
}

// ---------------------------------------------------------------- 小工具
bool Finite(float v) { return v == v && v > -FLT_MAX && v < FLT_MAX; }

float ClampF(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}

ImU32 U32(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }

// 菜单矩形：尺寸由 scale 决定、被屏幕尺寸夹住；x/y 是窗口左上角的屏幕坐标。
// 顺带把 *px/*py 夹回屏内（宿主拖动/缩放可能把菜单推出屏幕）。
void ComputeMenuRect(float scale, float* px, float* py, int screen_w, int screen_h, int* out_x,
                     int* out_y, int* out_w, int* out_h) {
  const float margin = 12.0f;
  (void)scale;  // 窗口固定 = 最大缩放尺寸，缩放只改内容
  float w = kBaseWidth * kMaxScale;
  float h = kBaseHeight * kMaxScale;
  if (screen_w > 1 && screen_h > 1) {
    w = std::min(w, std::max(200.0f, static_cast<float>(screen_w) - margin * 2.0f));
    h = std::min(h, std::max(120.0f, static_cast<float>(screen_h) - margin * 2.0f));
    const float max_x = std::max(margin, static_cast<float>(screen_w) - w - margin);
    const float max_y = std::max(margin, static_cast<float>(screen_h) - h - margin);
    *px = ClampF(*px, margin, max_x);
    *py = ClampF(*py, margin, max_y);
  }
  if (out_x != nullptr) *out_x = static_cast<int>(std::lround(*px));
  if (out_y != nullptr) *out_y = static_cast<int>(std::lround(*py));
  if (out_w != nullptr) *out_w = static_cast<int>(std::lround(w));
  if (out_h != nullptr) *out_h = static_cast<int>(std::lround(h));
}

bool Inside(float x, float y) {
  return g_win_valid && x >= g_win_pos.x && y >= g_win_pos.y &&
         x < g_win_pos.x + g_win_size.x && y < g_win_pos.y + g_win_size.y;
}

// 归一化 MenuState：页/tab index、scale、坐标都夹到合法范围。
void NormalizeState(const MenuModel& model, MenuState& st) {
  const int pages = static_cast<int>(model.pages.size());
  if (pages <= 0) {
    st.page = 0;
    st.tab.clear();
  } else {
    st.page = std::clamp(st.page, 0, pages - 1);
    if (static_cast<int>(st.tab.size()) < pages) {
      st.tab.resize(static_cast<size_t>(pages), 0);
    } else if (static_cast<int>(st.tab.size()) > pages) {
      st.tab.resize(static_cast<size_t>(pages));
    }
    const int tabs = static_cast<int>(model.pages[st.page].tabs.size());
    int& cur = st.tab[static_cast<size_t>(st.page)];
    cur = (tabs <= 0) ? 0 : std::clamp(cur, 0, tabs - 1);
  }
  if (!Finite(st.scale) || st.scale <= 0.0f) st.scale = 1.0f;
  st.scale = ClampF(st.scale, kMinScale, kMaxScale);
  if (!Finite(st.x)) st.x = 40.0f;
  if (!Finite(st.y)) st.y = 60.0f;
}

// ---------------------------------------------------------------- 主题 / 字体
void ApplyTheme() {
  ImGuiStyle& s = ImGui::GetStyle();
  s.WindowRounding = 10.0f;
  s.ChildRounding = 8.0f;
  s.FrameRounding = 6.0f;
  s.PopupRounding = 6.0f;
  s.ScrollbarRounding = 6.0f;
  s.GrabRounding = 6.0f;
  s.WindowBorderSize = 1.0f;
  s.ChildBorderSize = 1.0f;
  s.FrameBorderSize = 0.0f;
  s.WindowPadding = ImVec2(0.0f, 0.0f);
  s.FramePadding = ImVec2(10.0f, 6.0f);
  s.ItemSpacing = ImVec2(8.0f, 7.0f);
  s.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
  s.ScrollbarSize = 10.0f;
  s.GrabMinSize = 10.0f;
  s.DisabledAlpha = 0.55f;

  ImVec4* c = s.Colors;
  c[ImGuiCol_WindowBg] = kWindowBg;
  c[ImGuiCol_ChildBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
  c[ImGuiCol_PopupBg] = ImVec4(0.10f, 0.11f, 0.13f, 0.98f);
  c[ImGuiCol_Border] = kCardBorder;
  c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
  c[ImGuiCol_Text] = kText;
  c[ImGuiCol_TextDisabled] = kTextDim;
  c[ImGuiCol_FrameBg] = ImVec4(0.145f, 0.165f, 0.196f, 1.0f);
  c[ImGuiCol_FrameBgHovered] = ImVec4(0.180f, 0.205f, 0.243f, 1.0f);
  c[ImGuiCol_FrameBgActive] = ImVec4(0.200f, 0.228f, 0.270f, 1.0f);
  c[ImGuiCol_TitleBg] = kTitleBg;
  c[ImGuiCol_TitleBgActive] = kTitleBg;
  c[ImGuiCol_MenuBarBg] = kTitleBg;
  c[ImGuiCol_ScrollbarBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
  c[ImGuiCol_ScrollbarGrab] = ImVec4(0.260f, 0.290f, 0.340f, 0.90f);
  c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.330f, 0.370f, 0.430f, 0.90f);
  c[ImGuiCol_ScrollbarGrabActive] = kAccent;
  c[ImGuiCol_CheckMark] = kAccent;
  c[ImGuiCol_SliderGrab] = ImVec4(0.310f, 0.520f, 0.790f, 0.90f);
  c[ImGuiCol_SliderGrabActive] = kAccent;
  c[ImGuiCol_Button] = ImVec4(0.165f, 0.190f, 0.228f, 1.0f);
  c[ImGuiCol_ButtonHovered] = ImVec4(0.205f, 0.238f, 0.288f, 1.0f);
  c[ImGuiCol_ButtonActive] = ImVec4(0.235f, 0.275f, 0.335f, 1.0f);
  c[ImGuiCol_Header] = kAccentBg;
  c[ImGuiCol_HeaderHovered] = kHoverBg;
  c[ImGuiCol_HeaderActive] = kAccentBg;
  c[ImGuiCol_Separator] = ImVec4(0.220f, 0.250f, 0.300f, 0.80f);
  c[ImGuiCol_SeparatorHovered] = kAccent;
  c[ImGuiCol_SeparatorActive] = kAccent;
  c[ImGuiCol_ResizeGrip] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
  c[ImGuiCol_ResizeGripHovered] = kAccent;
  c[ImGuiCol_ResizeGripActive] = kAccent;
}

// 后端是 ImGui 自带 stb_truetype：不认 CFF2（Android 14 的
// /system/fonts/NotoSansCJK-Regular.ttc 就是 CFF2），强行加载会 assert/返回 NULL。
// 这里先读 sfnt 表目录做预检，再按候选清单回退，避免中文变豆腐块。
// ---------------------------------------------------------------- 字体
// 背景：Android 14/15 的 /system/fonts/NotoSansCJK-Regular.ttc 是 CFF2 轮廓（无 glyf），
// ImGui 内置 stb_truetype 不支持 CFF/CFF2 -> 这类字体必须跳过，改用带 glyf 的 TTF。
// 首选：APK 内打包的 assets/font/DroidSansFallback.ttf（Java 首帧前解压到 filesDir 传真实路径）。
std::string g_font_path_used;
std::string g_font_error;  // ASCII，非空时菜单顶部显示 FONT FAIL
int g_font_glyph_found = 0;
int g_font_glyph_needed = 0;
const MenuModel* g_font_model = nullptr;

bool FontLikelyLoadable(const char* path) {
  std::FILE* f = std::fopen(path, "rb");
  if (f == nullptr) return false;
  unsigned char hdr[16] = {0};
  const size_t n = std::fread(hdr, 1, sizeof(hdr), f);
  if (n < 12) {
    std::fclose(f);
    return false;
  }
  unsigned long table_dir = 0;
  unsigned int num_tables = 0;
  if (std::memcmp(hdr, "ttcf", 4) == 0) {
    // TTC：取第 0 个 face 的表目录
    table_dir = (static_cast<unsigned long>(hdr[12]) << 24) |
                (static_cast<unsigned long>(hdr[13]) << 16) |
                (static_cast<unsigned long>(hdr[14]) << 8) |
                static_cast<unsigned long>(hdr[15]);
    if (std::fseek(f, static_cast<long>(table_dir), SEEK_SET) != 0) {
      std::fclose(f);
      return false;
    }
    unsigned char sfnt[12] = {0};
    if (std::fread(sfnt, 1, sizeof(sfnt), f) != sizeof(sfnt)) {
      std::fclose(f);
      return false;
    }
    num_tables = (static_cast<unsigned int>(sfnt[4]) << 8) | sfnt[5];
  } else if (std::memcmp(hdr, "OTTO", 4) == 0 || std::memcmp(hdr, "true", 4) == 0 ||
             std::memcmp(hdr, "\x00\x01\x00\x00", 4) == 0) {
    num_tables = (static_cast<unsigned int>(hdr[4]) << 8) | hdr[5];
  } else {
    std::fclose(f);
    return true;  // 不认识的容器，交给 ImGui 自己判断
  }

  bool has_cff2 = false;
  bool has_outline = false;
  for (unsigned int i = 0; i < num_tables; ++i) {
    unsigned char rec[4] = {0};
    if (std::fseek(f, static_cast<long>(table_dir + 12 + 16 * i), SEEK_SET) != 0) break;
    if (std::fread(rec, 1, sizeof(rec), f) != sizeof(rec)) break;
    if (std::memcmp(rec, "CFF2", 4) == 0) has_cff2 = true;
    if (std::memcmp(rec, "CFF ", 4) == 0 || std::memcmp(rec, "glyf", 4) == 0) has_outline = true;
  }
  std::fclose(f);
  return !(has_cff2 && !has_outline);
}

// 从 MenuModel 收集所有会显示的文案（185 个控件 label + unit + 页面/tab/分区标题）
void CollectMenuText(const MenuModel& model, std::string* out) {
  for (const Page& p : model.pages) {
    *out += p.label;
    for (const Tab& t : p.tabs) {
      *out += t.label;
      for (const Section& s : t.sections) {
        *out += s.label;
        for (const Control& ctl : s.controls) {
          *out += ctl.label;
          *out += ctl.unit;
        }
      }
    }
  }
}

// 统计 text 里需要的字符数 / 字体里能找到的数量（UTF-8 解码，只看非 ASCII）
void CountGlyphs(ImFont* font, const std::string& text, int* needed, int* found) {
  int n = 0, f = 0;
  size_t i = 0;
  while (i < text.size()) {
    unsigned char b = static_cast<unsigned char>(text[i]);
    unsigned cp = 0;
    size_t len = 1;
    if (b < 0x80) {
      cp = b;
      len = 1;
    } else if ((b & 0xE0) == 0xC0 && i + 1 < text.size()) {
      cp = ((b & 0x1Fu) << 6) | (static_cast<unsigned char>(text[i + 1]) & 0x3Fu);
      len = 2;
    } else if ((b & 0xF0) == 0xE0 && i + 2 < text.size()) {
      cp = ((b & 0x0Fu) << 12) | ((static_cast<unsigned char>(text[i + 1]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(text[i + 2]) & 0x3Fu);
      len = 3;
    } else {
      cp = b;
      len = 1;
    }
    i += len;
    if (cp < 0xA0) continue;  // 只统计非 ASCII（ASCII 一定在内置字体里）
    n++;
    if (font != nullptr && font->IsGlyphInFont(static_cast<ImWchar>(cp))) f++;
  }
  *needed = n;
  *found = f;
}

// 中文字体：宿主路径（APK 内解压的 TTF）优先 -> 常见系统 TTF -> CFF2 的 ttc 会被跳过。
void AddChineseFont(const char* font_path) {
  ImGuiIO& io = ImGui::GetIO();

  // 宿主可传 "cjk|ascii"：DroidSansFallback 这类 CJK fallback 字体的 cmap 里没有 0-9/A-Z，
  // 直接用会导致菜单里所有数字（帧率/坐标/计数/滑条数值）显示不出来，所以再合并一个 ASCII 字体。
  std::string cjk_path = font_path ? font_path : "";
  std::string ascii_path;
  const size_t bar = cjk_path.find('|');
  if (bar != std::string::npos) {
    ascii_path = cjk_path.substr(bar + 1);
    cjk_path.resize(bar);
  }

  // 除 MenuModel 里的 label/unit 外，UI 骨架文案（标题/底栏/提示/占位）也要进 atlas，
  // 否则这些字会变问号；tools/check_font_ranges.py 会校验这一段覆盖了全部 UI 字符串。
  std::string text =
      "悬浮窗骨架 ・ 可操作但不生效未接入字体路径未加载失败页面卡片控件拖动标题栏移动右下角缩放"
      "只实层改暂现禁"
      "折叠展开关闭隐藏小球退出设置关于界面性能当前版本页内标签基础进阶"
      "丁为令入占回在块型容寸就尺张态悬成找拉持据接支效是析染浮渲滑状相瞄窗端绑绪缺落蓝行要认输造释钮需项飞首默"
      "倒农列呼序总按排热田菜表计配没续值";
  if (g_font_model != nullptr) CollectMenuText(*g_font_model, &text);

  ImFontGlyphRangesBuilder builder;
  builder.AddRanges(kPunctRanges);
  builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
  builder.AddText(text.c_str());
  static ImVector<ImWchar> ranges;
  ranges.clear();
  builder.BuildRanges(&ranges);

  const char* candidates[] = {
      cjk_path.c_str(),  // 宿主传入：filesDir/kibo/font.ttf（APK assets/font/DroidSansFallback.ttf）
      "/system/fonts/DroidSansFallback.ttf",
      "/system/fonts/NotoSansCJK-Regular.ttf",
      "/system/fonts/NotoSansSC-Regular.ttf",
      "/system/fonts/NotoSansSC-Regular.otf",
      "/system/fonts/NotoSansCJK-Regular.ttc",  // CFF2：会被 FontLikelyLoadable 跳过
  };

  std::string tried;
  ImFont* first_loaded = nullptr;
  for (const char* path : candidates) {
    if (path == nullptr || path[0] == '\0') continue;
    if (!FontLikelyLoadable(path)) {
      tried += std::string(path) + "(cff2/no-glyf) ";
      continue;
    }
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = false;
    ImFont* font = io.Fonts->AddFontFromFileTTF(path, kFontSize, &cfg, ranges.Data);
    if (font == nullptr) {
      tried += std::string(path) + "(load-fail) ";
      continue;
    }
    if (first_loaded == nullptr) first_loaded = font;
    // 合并 ASCII 字体（数字/拉丁），保证数值文本可见
    if (!ascii_path.empty()) {
      static ImVector<ImWchar> ascii_ranges;
      ImFontGlyphRangesBuilder ab;
      ab.AddRanges(io.Fonts->GetGlyphRangesDefault());
      ab.BuildRanges(&ascii_ranges);
      ImFontConfig merge_cfg;
      merge_cfg.MergeMode = true;
      merge_cfg.OversampleH = 2;
      merge_cfg.OversampleV = 1;
      merge_cfg.PixelSnapH = false;
      ImFont* ascii =
          io.Fonts->AddFontFromFileTTF(ascii_path.c_str(), kFontSize, &merge_cfg, ascii_ranges.Data);
      LOGI("font ascii merge: %s (%s)", ascii_path.c_str(), ascii ? "ok" : "fail");
    }
    // 立刻建 atlas：后端建字体纹理前字体必须已确定
#if !defined(IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
    io.Fonts->Build();
#endif
    int needed = 0, found = 0;
    CountGlyphs(font, text, &needed, &found);
    g_font_glyph_needed = needed;
    g_font_glyph_found = found;
    if (found == 0) {
      tried += std::string(path) + "(no-cjk) ";
      continue;
    }
    g_font_path_used = path;
    g_font_error.clear();
    io.FontDefault = font;
    LOGI("font ok: %s (glyphs %d/%d)", path, found, needed);
    return;
  }

  // 全部失败：默认字体 + 顶部 ASCII 横幅，绝不静默
  ImFont* fallback = nullptr;
  if (io.Fonts->Fonts.Size > 0 && first_loaded != nullptr) {
    fallback = first_loaded;
  } else {
    fallback = io.Fonts->AddFontDefault();
  }
#if !defined(IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
  io.Fonts->Build();
#endif
  io.FontDefault = fallback;
  g_font_error = "FONT FAIL: no usable CJK font | tried: " + tried;
  LOGE("%s", g_font_error.c_str());
}

// ---------------------------------------------------------------- 自检统计
// 只在 -DKIBO_MENU_UI_STATS 时编译；桌面桩（tools/menuspec）用它输出每页/每控件渲染次数。
#ifdef KIBO_MENU_UI_STATS
struct DrawRecord {
  std::string id;
  std::string page;
  std::string tab;
  std::string section;
};
std::vector<DrawRecord> g_records;
int g_stat_frames = 0;
int g_stat_nav = 0;
int g_stat_tabs = 0;
int g_stat_page_draws[32] = {0};
std::string g_cur_page;
std::string g_cur_tab;
std::string g_cur_section;

struct StatRect {
  float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};
StatRect g_nav_rects[32];
int g_nav_rect_count = 0;
StatRect g_tab_rects[16];
int g_tab_rect_count = 0;
int g_tab_rect_page = -1;
#define STAT_NAV() (++g_stat_nav)
#define STAT_TAB() (++g_stat_tabs)
void StatControl(const Control& c) {
  g_records.push_back(DrawRecord{c.id, g_cur_page, g_cur_tab, g_cur_section});
}
void StatFrame(const MenuModel& model, const MenuState& st) {
  (void)model;
  ++g_stat_frames;
  if (st.page >= 0 && st.page < 32) ++g_stat_page_draws[st.page];
}
#else
#define STAT_NAV() ((void)0)
#define STAT_TAB() ((void)0)
void StatControl(const Control&) {}
void StatFrame(const MenuModel&, const MenuState&) {}
#endif

// ---------------------------------------------------------------- 标题栏
void DrawTitleBar(MenuState& state, float w, float scale) {
  const float th = kTitleHeight * scale;
  ImDrawList* dl = ImGui::GetWindowDrawList();
  const ImVec2 wp = ImGui::GetWindowPos();

  dl->AddRectFilled(wp, ImVec2(wp.x + w, wp.y + th), ImGui::GetColorU32(kTitleBg),
                    10.0f * scale, ImDrawFlags_RoundTop);
  dl->AddRectFilled(ImVec2(wp.x, wp.y + th - 1.5f * scale),
                    ImVec2(wp.x + w, wp.y + th), ImGui::GetColorU32(kCardBorder));

  // 左侧品牌块
  const float ly = wp.y + (th - ImGui::GetTextLineHeight()) * 0.5f;
  dl->AddRectFilled(ImVec2(wp.x + 16.0f * scale, ly + 2.0f * scale),
                    ImVec2(wp.x + 27.0f * scale, ly + ImGui::GetTextLineHeight() - 2.0f * scale),
                    ImGui::GetColorU32(kAccent), 2.0f * scale);
  dl->AddText(ImVec2(wp.x + 36.0f * scale, ly), ImGui::GetColorU32(kAccent), "KIBO");
  const float brand_w = ImGui::CalcTextSize("KIBO").x;
  dl->AddText(ImVec2(wp.x + 36.0f * scale + brand_w + 10.0f * scale, ly),
              ImGui::GetColorU32(kTextDim), "蓝原 ・ Kibo");
  if (!g_font_error.empty()) {
    // 字体失败：顶部用 ASCII 明示，方便截图诊断（绝不再静默变问号）
    char banner[320];
    std::snprintf(banner, sizeof(banner), "%s", g_font_error.c_str());
    dl->AddText(ImVec2(wp.x + 36.0f * scale + brand_w + 16.0f * scale, ly),
                ImGui::GetColorU32(ImVec4(1.0f, 0.32f, 0.30f, 1.0f)), banner);
  }

  // 拖动区域（先提交；按钮后提交所以按钮命中优先）
  ImGui::SetCursorScreenPos(wp);
  ImGui::InvisibleButton("##kibo_title_drag", ImVec2(w - 104.0f * scale, th));
  if (ImGui::IsItemActive()) {
    const ImVec2 d = ImGui::GetIO().MouseDelta;
    if (d.x != 0.0f || d.y != 0.0f) {
      state.x += d.x;
      state.y += d.y;
      state.dirty = true;
    }
  } else if (ImGui::IsItemHovered()) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
  }

  // 关闭按钮（不做折叠：要关就关）
  const float bh = std::max(ImGui::GetFrameHeight(), th - 12.0f * scale);
  const float by = wp.y + (th - bh) * 0.5f;
  const float close_w = ImGui::CalcTextSize("x").x + 22.0f * scale;

  ImGui::SetCursorScreenPos(ImVec2(wp.x + w - 12.0f * scale - close_w, by));
  if (ImGui::Button("x", ImVec2(close_w, bh))) state.request_close = true;
  if (ImGui::IsItemHovered()) ImGui::SetTooltip("关闭悬浮窗");
}

// ---------------------------------------------------------------- 左侧导航
void DrawNav(const MenuModel& model, MenuState& state, float scale, float nav_w, float h) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 10.0f * scale));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 4.0f * scale));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_ChildBg, kNavBg);
  ImGui::BeginChild("##kibo_nav", ImVec2(nav_w, h), ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoScrollbar);
  {
    ImGui::TextDisabled("页面 ・ %d", static_cast<int>(model.pages.size()));
    ImGui::Dummy(ImVec2(1.0f, 5.0f * scale));

    const int pages = static_cast<int>(model.pages.size());
#ifdef KIBO_MENU_UI_STATS
    g_nav_rect_count = 0;
#endif
    const float item_h = 34.0f * scale;
    const float inner_w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();

    for (int i = 0; i < pages; ++i) {
      const Page& page = model.pages[static_cast<size_t>(i)];
      ImGui::PushID(i);
      const ImVec2 pos = ImGui::GetCursorScreenPos();
      ImGui::InvisibleButton("##nav_item", ImVec2(inner_w, item_h));
      const bool hovered = ImGui::IsItemHovered();
      if (ImGui::IsItemClicked() && state.page != i) {
        state.page = i;
        state.dirty = true;
      }
#ifdef KIBO_MENU_UI_STATS
      if (g_nav_rect_count < 32) {
        StatRect& r = g_nav_rects[g_nav_rect_count++];
        r = StatRect{pos.x, pos.y, inner_w, item_h};
      }
#endif
      const bool selected = (state.page == i);
      if (selected) {
        dl->AddRectFilled(pos, ImVec2(pos.x + inner_w, pos.y + item_h),
                          ImGui::GetColorU32(kAccentBg), 6.0f * scale);
        dl->AddRectFilled(ImVec2(pos.x, pos.y + 6.0f * scale),
                          ImVec2(pos.x + 3.0f * scale, pos.y + item_h - 6.0f * scale),
                          ImGui::GetColorU32(kAccent), 1.5f * scale);
      } else if (hovered) {
        dl->AddRectFilled(pos, ImVec2(pos.x + inner_w, pos.y + item_h),
                          ImGui::GetColorU32(kHoverBg), 6.0f * scale);
      }
      const float ty = pos.y + (item_h - ImGui::GetTextLineHeight()) * 0.5f;
      char idx[16];
      std::snprintf(idx, sizeof(idx), "%02d", i + 1);
      dl->AddText(ImVec2(pos.x + 12.0f * scale, ty),
                  ImGui::GetColorU32(selected ? kAccent : kTextDim), idx);
      dl->AddText(ImVec2(pos.x + 38.0f * scale, ty),
                  ImGui::GetColorU32(selected ? kText : kTextDim), page.label.c_str());
      STAT_NAV();
      ImGui::PopID();
    }

    // 底部小徽标
    const float remain = ImGui::GetContentRegionAvail().y;
    if (remain > ImGui::GetTextLineHeight() + 10.0f * scale) {
      ImGui::SetCursorPosY(ImGui::GetCursorPosY() + remain - ImGui::GetTextLineHeight() -
                           6.0f * scale);
      ImGui::TextDisabled(" ");
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(3);
}

// ---------------------------------------------------------------- 状态行 / tab 条
void DrawStatusLine(const Page& page, int total_controls, float scale) {
  const float width = ImGui::GetContentRegionAvail().x;
  const float hgt = ImGui::GetTextLineHeight() + 12.0f * scale;
  const ImVec2 p = ImGui::GetCursorScreenPos();
  ImDrawList* dl = ImGui::GetWindowDrawList();

  dl->AddRectFilled(p, ImVec2(p.x + width, p.y + hgt), U32(80, 58, 24, 110), 6.0f * scale);
  dl->AddRect(p, ImVec2(p.x + width, p.y + hgt), U32(150, 110, 45, 150), 6.0f * scale);
  const float ty = p.y + (hgt - ImGui::GetTextLineHeight()) * 0.5f;
  dl->AddCircleFilled(ImVec2(p.x + 13.0f * scale, p.y + hgt * 0.5f), 3.5f * scale,
                      ImGui::GetColorU32(kWarn));

  int cards = 0;
  for (const Tab& t : page.tabs) cards += static_cast<int>(t.sections.size());
  int ready = 0;
  for (const Tab& t : page.tabs) {
    for (const Section& s : t.sections) {
      for (const Control& c : s.controls) {
        if (ControlAvailable(c)) ++ready;
      }
    }
  }
  {
    char head[96];
    std::snprintf(head, sizeof(head), "已接入 %d/%d 项", ready, total_controls);
    dl->AddText(ImVec2(p.x + 24.0f * scale, ty), ImGui::GetColorU32(kWarn), head);
  }
  char tail[128];
  std::snprintf(tail, sizeof(tail), "%d 张卡片 ・ %d 个控件 ・ 已接入 %d", cards, total_controls,
                ready);
  const float tw = ImGui::CalcTextSize(tail).x;
  if (width > tw + 240.0f * scale) {
    dl->AddText(ImVec2(p.x + width - tw - 14.0f * scale, ty),
                ImGui::GetColorU32(kTextDim), tail);
  }
  ImGui::Dummy(ImVec2(width, hgt));
}

void DrawTabBar(const Page& page, int page_index, MenuState& state, float scale) {
  if (page.tabs.empty()) return;
  if (page.tabs.size() == 1 && page.tabs[0].label.empty()) return;

  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * scale, 4.0f * scale));
#ifdef KIBO_MENU_UI_STATS
  g_tab_rect_count = 0;
  g_tab_rect_page = page_index;
#endif
  for (size_t i = 0; i < page.tabs.size(); ++i) {
    const Tab& tab = page.tabs[i];
    const std::string label = tab.label.empty() ? std::string("默认") : tab.label;
    if (i > 0) ImGui::SameLine();
    ImGui::PushID(static_cast<int>(i));
    const ImVec2 ts = ImGui::CalcTextSize(label.c_str());
    const float bw = ts.x + 28.0f * scale;
    const float bh = ts.y + 12.0f * scale;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##tab", ImVec2(bw, bh));
#ifdef KIBO_MENU_UI_STATS
    if (g_tab_rect_count < 16) {
      StatRect& r = g_tab_rects[g_tab_rect_count++];
      r = StatRect{pos.x, pos.y, bw, bh};
    }
#endif
    bool selected = (state.tab[static_cast<size_t>(page_index)] == static_cast<int>(i));
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked() && !selected) {
      state.tab[static_cast<size_t>(page_index)] = static_cast<int>(i);
      state.dirty = true;
      selected = true;
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (selected) {
      dl->AddRectFilled(pos, ImVec2(pos.x + bw, pos.y + bh), ImGui::GetColorU32(kAccentBg),
                        6.0f * scale);
      dl->AddRectFilled(ImVec2(pos.x, pos.y + bh - 2.0f * scale),
                        ImVec2(pos.x + bw, pos.y + bh), ImGui::GetColorU32(kAccent),
                        2.0f * scale);
    } else if (hovered) {
      dl->AddRectFilled(pos, ImVec2(pos.x + bw, pos.y + bh), ImGui::GetColorU32(kHoverBg),
                        6.0f * scale);
    }
    dl->AddText(ImVec2(pos.x + 14.0f * scale, pos.y + (bh - ts.y) * 0.5f),
                ImGui::GetColorU32(selected ? kText : kTextDim), label.c_str());
    STAT_TAB();
    ImGui::PopID();
  }
  ImGui::PopStyleVar();
  ImGui::Dummy(ImVec2(1.0f, 4.0f * scale));
}

// ---------------------------------------------------------------- 控件渲染
void BuildNumberFormat(char* out, size_t n, const Control& c, bool integer) {
  if (integer) {
    if (c.unit.empty()) {
      std::snprintf(out, n, "%%d");
    } else {
      std::snprintf(out, n, "%%d %s", c.unit.c_str());
    }
    return;
  }
  const double step = (c.step > 0.0) ? c.step : 1.0;
  int dec = 0;
  if (step < 1.0) dec = (step >= 0.1) ? 1 : (step >= 0.01 ? 2 : 3);
  if (c.unit.empty()) {
    std::snprintf(out, n, "%%.%df", dec);
  } else {
    std::snprintf(out, n, "%%.%df %s", dec, c.unit.c_str());
  }
}


// 每个功能的加减步长（用户要求各不相同；等具体数值确定后只改这张表）
double StepForControl(const Control& c) {
  static const std::map<std::string, double> kSteps = {
      {"movement.teleportX", 10.0}, {"movement.teleportY", 10.0}, {"movement.teleportZ", 10.0},
      {"movement.moveMultiplier", 0.1}, {"movement.gameMultiplier", 0.1},
      {"movement.fovValue", 5.0}, {"movement.targetFps", 5.0},
      {"movement.flightSpeed", 1.0}, {"battle.multiHitCount", 1.0},
      {"story.storySpeedMultiplier", 0.1}, {"pickup.range", 1.0},
      {"world.heroLevel", 10.0}, {"exploration.stepDelay", 0.5},
      {"world.puzzleId", 1.0}, {"world.puzzleWorldmapId", 1.0},
  };
  auto it = kSteps.find(c.id);
  if (it != kSteps.end()) return it->second;
  if (c.step > 0.0) return c.step;
  if (c.type == "int") return 1.0;
  if (c.has_range) {
    const double span = c.max_v - c.min_v;
    if (span >= 1000.0) return 10.0;
    if (span >= 100.0) return 1.0;
    if (span >= 10.0) return 0.5;
    if (span >= 1.0) return 0.1;
    return 0.01;
  }
  return 1.0;
}

// 数值控件：左 [-] + 可拖滑条 + 右 [+]。app.uiScale 直接改菜单缩放。
void DrawStepper(const Control& c, float scale) {
  const bool is_ui_scale = (c.id == "app.uiScale");
  double d = is_ui_scale ? (g_state_ptr != nullptr ? static_cast<double>(g_state_ptr->scale) : 1.0)
                         : NumberStateOf(c);
  const double step = StepForControl(c);
  const double mn = c.has_range ? c.min_v : 0.0;
  const double mx = c.has_range ? c.max_v : (c.type == "int" ? 100.0 : 1.0);
  const double hi = mx > mn ? mx : mn + 1.0;
  const float btn = 36.0f * scale;
  char fmt[48];
  BuildNumberFormat(fmt, sizeof(fmt), c, c.type == "int");
  bool changed = false;
  if (ImGui::Button("-", ImVec2(btn, 0.0f))) {
    d = d - step;
    if (d < mn) d = mn;
    changed = true;
  }
  ImGui::SameLine();
  if (c.type == "int") {
    int v = static_cast<int>(std::lround(d));
    const int imn = static_cast<int>(std::lround(mn));
    const int imx = static_cast<int>(std::lround(hi));
    if (ImGui::SliderInt("##value", &v, imn, imx, fmt)) { d = v; changed = true; }
  } else {
    float v = static_cast<float>(d);
    if (ImGui::SliderFloat("##value", &v, static_cast<float>(mn), static_cast<float>(hi), fmt)) {
      d = v;
      changed = true;
    }
  }
  ImGui::SameLine();
  if (ImGui::Button("+", ImVec2(btn, 0.0f))) {
    d = d + step;
    if (d > hi) d = hi;
    changed = true;
  }
  if (changed) {
    if (is_ui_scale) {
      const float sc = ClampF(static_cast<float>(d), kMinScale, kMaxScale);
      if (g_state_ptr != nullptr) { g_state_ptr->scale = sc; g_state_ptr->dirty = true; }
      g_state_scale = sc;
    } else {
      NumberStateOf(c) = d;
      EmitChange(c, 1, d, nullptr);
    }
  }
}

void DrawControlWidget(const Control& c, float scale) {
  if (c.type == "toggle") {
    bool& v = ToggleStateOf(c);
    if (ImGui::Checkbox("##value", &v)) EmitChange(c, 0, v ? 1.0 : 0.0, nullptr);
    return;
  }
  // ID 类控件：范围太大（0..2^31），必须用输入框直接输入数字
  if (c.id == "world.puzzleId" || c.id == "world.puzzleWorldmapId") {
    static std::map<std::string, std::string> s_buf;
    std::string& buf = s_buf[c.id];
    if (buf.empty()) {
      char init[32];
      std::snprintf(init, sizeof(init), "%.0f", NumberStateOf(c));
      buf = init;
    }
    const std::string shown = buf.empty() ? std::string("（点按输入）") : buf;
    if (ImGui::Button((shown + "##id").c_str(), ImVec2(220.0f * scale, 0.0f))) {
      g_text_req = c.id + "\n" + buf;
    }
    return;
  }
  if (c.type == "slider" || c.type == "float" || c.type == "double") {
    DrawStepper(c, scale);
    return;
  }
  if (c.type == "int") {
    DrawStepper(c, scale);
    return;
  }
  if (c.type == "combo") {
    auto dyn = g_combo_dynamic.find(c.id);
    if (dyn != g_combo_dynamic.end() && !dyn->second.empty()) {
      int& sel = ComboStateOf(c);
      if (sel < 0 || sel >= static_cast<int>(dyn->second.size())) sel = 0;
      const std::string preview = dyn->second[static_cast<size_t>(sel)].second;
      if (ImGui::BeginCombo("##value", preview.c_str(), ImGuiComboFlags_None)) {
        for (size_t i = 0; i < dyn->second.size(); ++i) {
          const bool selected = (static_cast<int>(i) == sel);
          if (ImGui::Selectable(dyn->second[i].second.c_str(), selected)) {
            sel = static_cast<int>(i);
            // 把 value（itemId）作为 text 发给游戏进程
            EmitChange(c, 2, sel, dyn->second[i].first.c_str());
          }
        }
        ImGui::EndCombo();
      }
      return;
    }
    int& sel = ComboStateOf(c);
    if (sel < 0 || sel >= static_cast<int>(c.options.size())) sel = 0;
    const std::string preview = c.options.empty() ? std::string("（空）") : c.options[static_cast<size_t>(sel)].second;
    if (ImGui::BeginCombo("##value", preview.c_str(), ImGuiComboFlags_None)) {
      for (size_t i = 0; i < c.options.size(); ++i) {
        const bool selected = (static_cast<int>(i) == sel);
        if (ImGui::Selectable(c.options[i].second.c_str(), selected)) {
          sel = static_cast<int>(i);
          EmitChange(c, 1, sel, nullptr);
        }
      }
      ImGui::EndCombo();
    }
    return;
  }
  if (c.type == "input" || c.type == "text") {
    // 手机上没法按 PC 快捷键：把"触发快捷键"这类绑定项直接变成按钮执行。
    if (c.id == "world.mapTeleport") {
      if (ImGui::Button("立即传送（大地图）", ImVec2(200.0f * scale, 0.0f))) {
        g_unhooked_hint_at = ImGui::GetTime();
        EmitChange(c, 3, 0.0, nullptr);  // 动作命令：world.mapTeleport
      }
      return;
    }
    if (c.id.compare(0, 7, "hotkey.") == 0) {
      ImGui::TextDisabled("（仅 PC 快捷键）");
      return;
    }
    const std::string cur = g_text_state.count(c.id) ? g_text_state[c.id] : std::string();
    const std::string shown = cur.empty() ? std::string("（点按输入）") : cur;
    if (ImGui::Button((shown + "##text").c_str(), ImVec2(220.0f * scale, 0.0f))) {
      g_text_req = c.id + "\n" + cur;
    }
    return;
  }
  (void)scale;
  ImGui::TextDisabled("（未支持的控件类型）");
}

void DrawControlRow(const Control& c, float scale) {
  const float avail = ImGui::GetContentRegionAvail().x;
  const bool ready = ControlAvailable(c);
  const char* state_text = ready ? "已接入" : "未接入";
  const float hint_w = ImGui::CalcTextSize(state_text).x + 4.0f * scale;
  const float gap = 8.0f * scale;
  const bool is_button = (c.type == "button");

  if (is_button) {
    if (ImGui::Button(c.label.c_str(), ImVec2(std::max(80.0f, avail - hint_w - gap), 0.0f))) {
      g_unhooked_hint_at = ImGui::GetTime();
      EmitChange(c, 3, 0.0, nullptr);  // 按钮 = 动作命令
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("%s：%s", c.label.c_str(), ready ? "已接入游戏" : "界面已就绪，功能未接入");
    }
    ImGui::SameLine(avail - hint_w);
    if (ready) {
      ImGui::TextColored(kAccent, "%s", state_text);
    } else {
      ImGui::TextDisabled("%s", state_text);
    }
    StatControl(c);
    return;
  }

  float label_w = avail * 0.42f;
  if (label_w < 80.0f * scale) label_w = 80.0f * scale;
  float max_label = avail - hint_w - gap - 90.0f * scale;
  if (max_label < 60.0f * scale) max_label = 60.0f * scale;
  if (label_w > max_label) label_w = max_label;
  float widget_w = avail - label_w - hint_w - gap;
  if (widget_w < 40.0f * scale) widget_w = 40.0f * scale;

  ImGui::AlignTextToFramePadding();
  ImGui::TextColored(kText, "%s", c.label.c_str());
  ImGui::SameLine(label_w);
  ImGui::PushItemWidth(widget_w);
  DrawControlWidget(c, scale);
  const bool edited = ImGui::IsItemEdited();
  ImGui::PopItemWidth();
  if (edited) {
    g_unhooked_hint_at = ImGui::GetTime();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("%s：%s", c.label.c_str(), ready ? "已接入游戏" : "界面已就绪，功能未接入");
  }
  ImGui::SameLine(avail - hint_w);
  if (ready) {
    ImGui::TextColored(kAccent, "%s", state_text);
  } else {
    ImGui::TextDisabled("%s", state_text);
  }
  StatControl(c);
}

void DrawSectionCard(const Section& section, float scale) {
#ifdef KIBO_MENU_UI_STATS
  g_cur_section = section.id;
#endif
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * scale, 12.0f * scale));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * scale);
  ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
  ImGui::PushStyleColor(ImGuiCol_ChildBg, kCardBg);
  ImGui::PushStyleColor(ImGuiCol_Border, kCardBorder);
  const std::string child_id = "##card_" + section.id;
  ImGui::BeginChild(child_id.c_str(), ImVec2(0.0f, 0.0f),
                    ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
  {
    ImGui::TextColored(kAccent, "%s", section.label.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("・ %d 项", static_cast<int>(section.controls.size()));
    ImGui::Separator();
    if (section.controls.empty()) {
      ImGui::TextDisabled("动态列表 ・ 数据接入后显示（暂未实现）");
    } else {
      for (size_t i = 0; i < section.controls.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        DrawControlRow(section.controls[i], scale);
        ImGui::PopID();
      }
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(3);
  ImGui::Dummy(ImVec2(1.0f, 8.0f * scale));
}

// ---------------------------------------------------------------- 内容区
void DrawContent(const MenuModel& model, MenuState& state, float scale, float h) {
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * scale, 14.0f * scale));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_ChildBg, kContentBg);
  ImGui::BeginChild("##kibo_content", ImVec2(0.0f, h), ImGuiChildFlags_None,
                    ImGuiWindowFlags_None);
  {
    if (g_reset_scroll) {
      ImGui::SetScrollY(0.0f);
      g_reset_scroll = false;
    }
    if (model.pages.empty()) {
      ImGui::TextColored(kWarn, "悬浮窗骨架 ・ 可操作但不生效");
      if (ImGui::GetTime() - g_unhooked_hint_at < 1.2) {
        ImGui::SameLine();
        ImGui::TextColored(kTextDim, "改动只在界面层，未接入游戏");
      }
      ImGui::TextDisabled("等待 spec/menu.json 解析结果...");
      ImGui::EndChild();
      ImGui::PopStyleColor();
      ImGui::PopStyleVar(2);
      return;
    }

    const Page& page = model.pages[static_cast<size_t>(state.page)];
    const int tab_index = state.tab[static_cast<size_t>(state.page)];
    int total_controls = 0;
    for (const Tab& t : page.tabs) {
      for (const Section& s : t.sections) total_controls += static_cast<int>(s.controls.size());
    }

    // 页标题
    const float base = std::max(1.0f, ImGui::GetStyle().FontSizeBase);
    ImGui::PushFont(nullptr, base * scale * 1.30f);
    ImGui::TextColored(kAccent, "%s", page.label.c_str());
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(1.0f, 3.0f * scale));

    DrawStatusLine(page, total_controls, scale);
    ImGui::Dummy(ImVec2(1.0f, 6.0f * scale));
    DrawTabBar(page, state.page, state, scale);

#ifdef KIBO_MENU_UI_STATS
    g_cur_page = page.id;
#endif
    const Tab* tab = page.tabs.empty() ? nullptr : &page.tabs[static_cast<size_t>(tab_index)];
    if (tab == nullptr || tab->sections.empty()) {
      ImGui::TextDisabled("本页暂无内容");
    } else {
#ifdef KIBO_MENU_UI_STATS
      g_cur_tab = tab->id;
#endif
      for (size_t i = 0; i < tab->sections.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        DrawSectionCard(tab->sections[i], scale);
        ImGui::PopID();
      }
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(2);
}

// ---------------------------------------------------------------- 底栏 / 缩放手柄
void DrawFooter(MenuState& state, float scale, float w, float h) {
  const float fh = kFooterHeight * scale;
  const ImVec2 wp = ImGui::GetWindowPos();
  const ImVec2 p(wp.x, wp.y + h - fh);
  ImDrawList* dl = ImGui::GetWindowDrawList();
  dl->AddRectFilled(p, ImVec2(p.x + w, p.y + fh), ImGui::GetColorU32(kFooterBg));
  dl->AddLine(ImVec2(p.x, p.y), ImVec2(p.x + w, p.y), ImGui::GetColorU32(kCardBorder));
  const float ty = p.y + (fh - ImGui::GetTextLineHeight()) * 0.5f;
  // 正常情况下不显示字体信息；只有字体加载失败时才提示（便于排障）
  if (!g_font_error.empty()) {
    char font_line[512];
    std::snprintf(font_line, sizeof(font_line), "FONT FAIL | %s", g_font_error.c_str());
    dl->AddText(ImVec2(p.x + 14.0f * scale, ty), ImGui::GetColorU32(kTextDim), font_line);
  }

  const char* right = "拖动标题栏移动";
  const float rw = ImGui::CalcTextSize(right).x;
  if (w > rw + 300.0f * scale) {
    dl->AddText(ImVec2(p.x + w - rw - 26.0f * scale, ty), ImGui::GetColorU32(kTextDim), right);
  }

  const float g = 16.0f * scale;
  if (fh > g && w > g) {
    const ImVec2 g0(wp.x + w - g, wp.y + h - g);
    for (int i = 1; i <= 3; ++i) {
      const float o = i * (g / 4.0f);
      dl->AddLine(ImVec2(g0.x + o, g0.y + g - 2.0f * scale),
                  ImVec2(g0.x + g - 2.0f * scale, g0.y + o), ImGui::GetColorU32(kTextDim), 1.0f);
    }
    ImGui::SetCursorScreenPos(g0);
    ImGui::InvisibleButton("##kibo_resize", ImVec2(g, g));
    if (ImGui::IsItemActive()) {
      const ImVec2 d = ImGui::GetIO().MouseDelta;
      const float next = ClampF(state.scale + (d.x + d.y) * 0.0028f, kMinScale, kMaxScale);
      if (next != state.scale) {
        state.scale = next;
        state.dirty = true;
      }
    } else if (ImGui::IsItemHovered()) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNWSE);
    }
  }
}

}  // namespace

// ---------------------------------------------------------------- 公共接口
// 游戏进程上报的"已接入控件 id"（逗号分隔）。空/为 null 表示全部未接入。
const char* MenuUiPollTextRequest() {
  static thread_local std::string out;
  if (g_text_req.empty()) return nullptr;
  out = g_text_req;
  g_text_req.clear();
  return out.c_str();
}

void MenuUiApplyText(const char* id, const char* text) {
  if (id == nullptr || *id == 0) return;
  g_text_state[id] = text != nullptr ? text : "";
  if (g_model_ptr == nullptr) return;
  // 找到控件：文本类按 text 下发；ID 类同时更新数值并按文本下发
  for (const Page& page : g_model_ptr->pages) {
    for (const Tab& tab : page.tabs) {
      for (const Section& sec : tab.sections) {
        for (const Control& c : sec.controls) {
          if (c.id != id) continue;
          if (c.id == "world.puzzleId" || c.id == "world.puzzleWorldmapId") {
            char* end = nullptr;
            const unsigned long long v = std::strtoull(text, &end, 10);
            if (end != text) NumberStateOf(const_cast<Control&>(c)) = static_cast<double>(v);
          }
          EmitChange(c, 2, 0.0, text);
          return;
        }
      }
    }
  }
}


// ---------------------------------------------------------------- 配置保存/读取
// 格式（文本行，UTF-8）：
//   T<TAB>id<TAB>0|1        开关
//   N<TAB>id<TAB>数值        数值
//   S<TAB>id<TAB>文本        文本（\t/\n 转义）
//   C<TAB>id<TAB>索引       下拉
bool MenuUiSaveConfig(const char* path) {
  if (path == nullptr) return false;
  FILE* f = std::fopen(path, "w");
  if (f == nullptr) return false;
  for (const auto& kv : g_toggle_state) {
    std::fprintf(f, "T\t%s\t%d\n", kv.first.c_str(), kv.second ? 1 : 0);
  }
  for (const auto& kv : g_num_state) {
    std::fprintf(f, "N\t%s\t%.17g\n", kv.first.c_str(), kv.second);
  }
  for (const auto& kv : g_text_state) {
    std::string v = kv.second;
    std::string esc;
    for (char ch : v) {
      if (ch == '\n') esc += "\\n";
      else if (ch == '\t') esc += "\\t";
      else esc += ch;
    }
    std::fprintf(f, "S\t%s\t%s\n", kv.first.c_str(), esc.c_str());
  }
  for (const auto& kv : g_combo_state) {
    std::fprintf(f, "C\t%s\t%d\n", kv.first.c_str(), kv.second);
  }
  std::fclose(f);
  LOGI("[Kibo/menu] 配置已保存：%s", path);
  return true;
}

namespace {
std::string Unescape(const std::string& in) {
  std::string out;
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '\\' && i + 1 < in.size()) {
      const char n = in[++i];
      out += (n == 'n') ? '\n' : (n == 't' ? '\t' : n);
    } else {
      out += in[i];
    }
  }
  return out;
}
}  // namespace

bool MenuUiLoadConfig(const char* path) {
  if (path == nullptr) return false;
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) {
    LOGW("[Kibo/menu] 没有配置文件：%s", path);
    return false;
  }
  char line[1024];
  int n = 0;
  while (std::fgets(line, sizeof(line), f) != nullptr) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    const size_t t1 = s.find('\t');
    if (t1 == std::string::npos) continue;
    const size_t t2 = s.find('\t', t1 + 1);
    if (t2 == std::string::npos) continue;
    const std::string kind = s.substr(0, t1);
    const std::string id = s.substr(t1 + 1, t2 - t1 - 1);
    const std::string val = s.substr(t2 + 1);
    if (id.empty()) continue;
    if (kind == "T") {
      g_toggle_state[id] = (val == "1");
    } else if (kind == "N") {
      g_num_state[id] = std::strtod(val.c_str(), nullptr);
    } else if (kind == "S") {
      g_text_state[id] = Unescape(val);
    } else if (kind == "C") {
      g_combo_state[id] = std::atoi(val.c_str());
    }
    ++n;
  }
  std::fclose(f);
  LOGI("[Kibo/menu] 配置已读取：%s（%d 项）", path, n);
  MenuUiReapplyAll();
  return true;
}

void MenuUiReapplyAll() {
  if (g_model_ptr == nullptr) return;
  int sent = 0;
  for (const Page& page : g_model_ptr->pages) {
    for (const Tab& tab : page.tabs) {
      for (const Section& sec : tab.sections) {
        for (const Control& c : sec.controls) {
          if (c.type == "toggle") {
            auto it = g_toggle_state.find(c.id);
            if (it != g_toggle_state.end()) { EmitChange(c, 0, it->second ? 1.0 : 0.0, nullptr); ++sent; }
          } else if (c.type == "int" || c.type == "slider" || c.type == "float" ||
                     c.type == "double") {
            auto it = g_num_state.find(c.id);
            if (it != g_num_state.end()) { EmitChange(c, 1, it->second, nullptr); ++sent; }
          } else if (c.type == "text" || c.type == "input") {
            auto it = g_text_state.find(c.id);
            if (it != g_text_state.end()) { EmitChange(c, 2, 0.0, it->second.c_str()); ++sent; }
          }
        }
      }
    }
  }
  LOGI("[Kibo/menu] 已重放 %d 项开关/数值到游戏", sent);
}

void MenuUiSetComboOptions(const char* id, const char* csv) {
  if (id == nullptr || *id == 0) return;
  std::vector<std::pair<std::string, std::string>> items;
  if (csv != nullptr) {
    std::string all(csv);
    size_t start = 0;
    while (start <= all.size()) {
      const size_t semi = all.find(';', start);
      const std::string one = all.substr(start, semi == std::string::npos ? std::string::npos : semi - start);
      if (!one.empty()) {
        const size_t bar = one.find('|');
        if (bar == std::string::npos) {
          items.emplace_back(one, one);
        } else {
          items.emplace_back(one.substr(0, bar), one.substr(bar + 1));
        }
      }
      if (semi == std::string::npos) break;
      start = semi + 1;
    }
  }
  g_combo_dynamic[id] = std::move(items);
}

void MenuUiSetNumber(const char* id, double value) {
  if (id == nullptr || *id == 0) return;
  g_num_state[id] = value;
}

void MenuUiSetAvailableCsv(const char* csv) {
  g_available.clear();
  if (csv == nullptr) return;
  std::string cur;
  auto flush = [&]() {
    if (cur.empty()) return;
    size_t b = 0, e = cur.size();
    while (b < e && (cur[b] == ' ' || cur[b] == '\t')) ++b;
    while (e > b && (cur[e - 1] == ' ' || cur[e - 1] == '\t')) --e;
    if (e > b) g_available[cur.substr(b, e - b)] = true;
    cur.clear();
  };
  for (const char* s = csv; *s != '\0'; ++s) {
    if (*s == ',' || *s == ';') {
      flush();
    } else {
      cur.push_back(*s);
    }
  }
  flush();
}

void MenuUiSetChangeCallback(MenuChangeCallback cb) { g_change_cb = cb; }

void MenuUiInit(const char* font_path) {
  if (ImGui::GetCurrentContext() == nullptr) return;
  ApplyTheme();
  AddChineseFont(font_path);
  ImGui::GetIO().IniFilename = nullptr;  // 位姿由 MenuState 持久化，不写 imgui.ini
}

// 带菜单模型的初始化：字体字形范围从 MenuModel 动态收集（185 个控件文案一个不漏）。
void MenuUiInitWithModel(const MenuModel& model, const char* font_path) {
  g_font_model = &model;
  MenuUiInit(font_path);
}

const char* MenuUiFontPath() { return g_font_path_used.c_str(); }
int MenuUiFontGlyphsFound() { return g_font_glyph_found; }
int MenuUiFontGlyphsNeeded() { return g_font_glyph_needed; }
const char* MenuUiFontError() { return g_font_error.c_str(); }

// ---------------------------------------------------------------- 宿主窗口同步
// 悬浮窗窗口 = 当前可见内容矩形：Java 每帧调用 MenuUiGetRect() 拿矩形再
// updateViewLayout，窗口缩到菜单/小球大小后，窗口外的触摸会直接落到游戏上。
void MenuUiSetScreenSize(int width, int height) {
  if (width <= 0 || height <= 0) return;
  if (width == g_screen_w && height == g_screen_h) return;
  g_screen_w = width;
  g_screen_h = height;
  LOGI("[overlay] screen size %dx%d", width, height);
}

void MenuUiSetVisibleMode(int mode) {
  if (mode < 0 || mode > 2) mode = 0;
  if (mode == g_visible_mode) return;
  g_visible_mode = mode;
  LOGI("[overlay] visible mode %d", mode);
}

// 宿主 nativeSetState 解析完立即同步位姿，保证"打开悬浮窗"首帧前就能拿到正确矩形。
void MenuUiSetStateHint(float x, float y, float scale) {
  if (Finite(x)) g_state_x = x;
  if (Finite(y)) g_state_y = y;
  if (Finite(scale) && scale > 0.0f) g_state_scale = ClampF(scale, kMinScale, kMaxScale);
}

void MenuUiSetBallRect(int x, int y, int width, int height) {
  g_ball_x = x;
  g_ball_y = y;
  g_ball_w = width > 0 ? width : 0;
  g_ball_h = height > 0 ? height : 0;
}

bool MenuUiGetRect(int* x, int* y, int* w, int* h, int* mode) {
  const int m = g_visible_mode;
  int rx = 0, ry = 0, rw = 0, rh = 0;
  if (m == 1) {
    float px = g_state_x;
    float py = g_state_y;
    float scale = g_state_scale;
    if (!Finite(scale) || scale <= 0.0f) scale = 1.0f;
    scale = ClampF(scale, kMinScale, kMaxScale);
    ComputeMenuRect(scale, &px, &py, g_screen_w, g_screen_h, &rx, &ry, &rw, &rh);
  } else if (m == 2) {
    rx = g_ball_x;
    ry = g_ball_y;
    rw = g_ball_w;
    rh = g_ball_h;
  }
  if (x != nullptr) *x = rx;
  if (y != nullptr) *y = ry;
  if (w != nullptr) *w = rw;
  if (h != nullptr) *h = rh;
  if (mode != nullptr) *mode = m;
  return true;
}

void MenuUiFrame(MenuModel& model, MenuState& state) {
  g_model_ptr = &model;
  g_state_ptr = &state;
  if (ImGui::GetCurrentContext() == nullptr) return;
  NormalizeState(model, state);
  const int current_tab = state.tab.empty() ? 0 : state.tab[static_cast<size_t>(state.page)];
  g_reset_scroll = (state.page != g_last_page) || (current_tab != g_last_tab);
  g_last_page = state.page;
  g_last_tab = current_tab;

  ImGuiIO& io = ImGui::GetIO();
  const float scale = state.scale;
  const float base = (ImGui::GetStyle().FontSizeBase > 0.0f) ? ImGui::GetStyle().FontSizeBase
                                                             : kFontSize;

  // 设备上宿主传入全屏尺寸（windowed 模式）：WindowManager 窗口本身就只有菜单那么大，
  // ImGui 坐标系从窗口 (0,0) 开始。没传屏幕尺寸时（桌面预览器等旧宿主）退回全屏画布，
  // 菜单仍画在 state.x/state.y，行为与改造前一致。
  int screen_w = g_screen_w;
  int screen_h = g_screen_h;
  const bool windowed = (screen_w > 1 && screen_h > 1);
  if (!windowed) {
    screen_w = static_cast<int>(io.DisplaySize.x);
    screen_h = static_cast<int>(io.DisplaySize.y);
  }
  int win_x = 0, win_y = 0, win_w = 0, win_h = 0;
  ComputeMenuRect(scale, &state.x, &state.y, screen_w, screen_h, &win_x, &win_y, &win_w, &win_h);
  g_state_x = state.x;
  g_state_y = state.y;
  g_state_scale = state.scale;
  const float w = static_cast<float>(win_w > 0 ? win_w : screen_w);
  const float h = static_cast<float>(win_h > 0 ? win_h : screen_h);
  const ImVec2 draw_pos = windowed ? ImVec2(0.0f, 0.0f) : ImVec2(state.x, state.y);

  ImGui::SetNextWindowPos(draw_pos, ImGuiCond_Always);
  ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f * scale);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 7.0f));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, kWindowBg);

  const ImGuiWindowFlags flags =
      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

  const bool open = ImGui::Begin("##kibo_menu_ui", nullptr, flags);
  if (open) {
    ImGui::PushFont(nullptr, base * scale);

    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    g_win_pos = wp;
    g_win_size = ws;
    g_win_valid = true;
    const float real_w = ws.x;
    const float real_h = ws.y;

    DrawTitleBar(state, real_w, scale);
    {
      const float title_h = kTitleHeight * scale;
      const float footer_h = kFooterHeight * scale;
      const float body_h = std::max(1.0f, real_h - title_h - footer_h);
      const float nav_w = std::min(kNavWidth * scale, real_w * 0.40f);

      ImGui::SetCursorPos(ImVec2(0.0f, title_h));
      DrawNav(model, state, scale, nav_w, body_h);
      ImGui::SetCursorPos(ImVec2(nav_w, title_h));
      DrawContent(model, state, scale, body_h);
      DrawFooter(state, scale, real_w, real_h);
    }

    ImGui::PopFont();
    StatFrame(model, state);
  } else {
    g_win_valid = false;
  }
  ImGui::End();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(3);
}

bool MenuUiTouch(int action, float x, float y) {
  if (ImGui::GetCurrentContext() == nullptr) return false;
  if (action < 0 || action > 2) return false;
  ImGuiIO& io = ImGui::GetIO();
  const bool inside = Inside(x, y);

  if (action == 0) {  // down
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    io.AddMousePosEvent(x, y);
    io.AddMouseButtonEvent(0, true);
    g_touch_capture = inside;
    // 落点不在任何控件上 = 拖动滚动内容（触摸屏没有滚轮，只能这样滑）
    g_scroll_drag = inside && !ImGui::IsAnyItemHovered();
    g_scroll_last_y = y;
    return inside;
  }
  if (action == 1) {  // move
    // 只有"按在空白处"且当前没有任何控件处于激活态时才滚动；
    // 否则滑条拖动会同时触发内容滚动（用户反馈的 bug）。
    if (g_scroll_drag) {
      if (ImGui::IsAnyItemActive() || ImGui::GetIO().WantTextInput) {
        g_scroll_drag = false;
      } else {
        const float dy = y - g_scroll_last_y;
        if (dy > 1.0f || dy < -1.0f) {
          io.AddMouseWheelEvent(0.0f, -dy * 0.10f);  // 上滑内容上移
          g_scroll_last_y = y;
        }
      }
    }
    io.AddMousePosEvent(x, y);
    return g_touch_capture;
  }
  // up
  io.AddMousePosEvent(x, y);
  io.AddMouseButtonEvent(0, false);
  io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
  const bool was = g_touch_capture;
  g_touch_capture = false;
  g_scroll_drag = false;
  return was || inside;
}

// ---------------------------------------------------------------- 自检用导出（仅 stub 构建）
#ifdef KIBO_MENU_UI_STATS
extern "C" {

void kibo_menu_ui_stats_reset() {
  g_records.clear();
  g_stat_frames = 0;
  g_stat_nav = 0;
  g_stat_tabs = 0;
  std::memset(g_stat_page_draws, 0, sizeof(g_stat_page_draws));
  g_cur_page.clear();
  g_cur_tab.clear();
  g_cur_section.clear();
  g_nav_rect_count = 0;
  g_tab_rect_count = 0;
  g_tab_rect_page = -1;
}

int kibo_menu_ui_stats_frames() { return g_stat_frames; }
int kibo_menu_ui_stats_records() { return static_cast<int>(g_records.size()); }
int kibo_menu_ui_stats_nav_draws() { return g_stat_nav; }
int kibo_menu_ui_stats_tab_draws() { return g_stat_tabs; }

int kibo_menu_ui_stats_page_draws(int page_index) {
  if (page_index < 0 || page_index >= 32) return 0;
  return g_stat_page_draws[page_index];
}

const char* kibo_menu_ui_stats_record_id(int i) {
  if (i < 0 || i >= static_cast<int>(g_records.size())) return "";
  return g_records[static_cast<size_t>(i)].id.c_str();
}

const char* kibo_menu_ui_stats_record_page(int i) {
  if (i < 0 || i >= static_cast<int>(g_records.size())) return "";
  return g_records[static_cast<size_t>(i)].page.c_str();
}

const char* kibo_menu_ui_stats_record_tab(int i) {
  if (i < 0 || i >= static_cast<int>(g_records.size())) return "";
  return g_records[static_cast<size_t>(i)].tab.c_str();
}

const char* kibo_menu_ui_stats_record_section(int i) {
  if (i < 0 || i >= static_cast<int>(g_records.size())) return "";
  return g_records[static_cast<size_t>(i)].section.c_str();
}

int kibo_menu_ui_stats_nav_count() { return g_nav_rect_count; }

int kibo_menu_ui_stats_nav_rect(int i, float* x, float* y, float* w, float* h) {
  if (i < 0 || i >= g_nav_rect_count) return 0;
  const StatRect& r = g_nav_rects[i];
  if (x != nullptr) *x = r.x;
  if (y != nullptr) *y = r.y;
  if (w != nullptr) *w = r.w;
  if (h != nullptr) *h = r.h;
  return 1;
}

int kibo_menu_ui_stats_tab_page() { return g_tab_rect_page; }
int kibo_menu_ui_stats_tab_count() { return g_tab_rect_count; }

int kibo_menu_ui_stats_tab_rect(int i, float* x, float* y, float* w, float* h) {
  if (i < 0 || i >= g_tab_rect_count) return 0;
  const StatRect& r = g_tab_rects[i];
  if (x != nullptr) *x = r.x;
  if (y != nullptr) *y = r.y;
  if (w != nullptr) *w = r.w;
  if (h != nullptr) *h = r.h;
  return 1;
}

}  // extern "C"
#endif

}  // namespace kibo
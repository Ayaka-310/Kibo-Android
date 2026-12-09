#include "menu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "json.hpp"
#include "log.hpp"

namespace kibo {
namespace {

constexpr const char* kStatusLine = "菜单骨架 ・ 功能未启用";
std::string g_font_path;
constexpr const char* kDisabledTip = "暂未实现";

const ImVec4 kAccent(0.36f, 0.76f, 1.00f, 1.00f);
const ImVec4 kAccentDim(0.36f, 0.76f, 1.00f, 0.18f);
const ImVec4 kWarn(1.00f, 0.72f, 0.30f, 1.00f);
const ImVec4 kMuted(0.62f, 0.66f, 0.72f, 1.00f);
const ImVec4 kCardBg(1.00f, 1.00f, 1.00f, 0.045f);

int CountControls(const MenuModel& m) {
  int n = 0;
  for (const auto& p : m.pages)
    for (const auto& t : p.tabs)
      for (const auto& s : t.sections) n += static_cast<int>(s.controls.size());
  return n;
}

Control MakeControl(const char* id, const char* type, const char* label) {
  Control c;
  c.id = id;
  c.type = type;
  c.label = label;
  return c;
}

Section MakeSection(const char* id, const char* label, std::vector<Control> controls) {
  Section s;
  s.id = id;
  s.label = label;
  s.controls = std::move(controls);
  return s;
}

Tab MakeTab(const char* id, const char* label, std::vector<Section> sections) {
  Tab t;
  t.id = id;
  t.label = label;
  t.sections = std::move(sections);
  return t;
}

// 占位控件：名称直说「占位」，避免和真实功能混淆
std::vector<Section> PlaceholderSections(const std::string& page_id, const std::string& tab_id) {
  std::vector<Section> out;
  out.push_back(MakeSection((page_id + "." + tab_id + ".basic").c_str(), "基础",
                            {
                                MakeControl((page_id + "." + tab_id + ".demo_toggle").c_str(), "toggle", "占位开关"),
                                MakeControl((page_id + "." + tab_id + ".demo_slider").c_str(), "slider", "占位滑条"),
                                MakeControl((page_id + "." + tab_id + ".demo_combo").c_str(), "combo", "占位下拉"),
                            }));
  out.push_back(MakeSection((page_id + "." + tab_id + ".adv").c_str(), "进阶",
                            {
                                MakeControl((page_id + "." + tab_id + ".demo_button").c_str(), "button", "占位按钮"),
                                MakeControl((page_id + "." + tab_id + ".demo_input").c_str(), "input", "占位输入框"),
                            }));
  return out;
}

}  // namespace

// ---------------------------------------------------------------- MenuModel
void MenuModel::BuildPlaceholder() {
  pages.clear();
  from_spec = false;
  version = 0;
  source = "内置 10 页占位（等待 spec/menu.json）";

  struct PageDef {
    const char* id;
    const char* label;
    std::vector<std::pair<const char*, const char*>> tabs;
  };
  const PageDef defs[] = {
      {"battle", "战斗", {{"main", "常规"}, {"aim", "自瞄"}}},
      {"movement", "自由移动", {{"main", "常规"}, {"fly", "飞行"}}},
      {"visual", "视觉", {{"main", "画面"}, {"world", "世界"}}},
      {"skin", "皮肤", {{"main", "皮肤"}, {"model", "模型"}}},
      {"hero", "角色", {{"main", "属性"}, {"skill", "技能"}}},
      {"story", "剧情", {{"main", "剧情"}, {"auto", "自动化"}}},
      {"teleport", "传送", {{"map", "常规与地图"}, {"collect", "大世界收集"}}},
      {"world", "世界", {{"main", "时间"}, {"weather", "天气"}}},
      {"home", "家园", {{"main", "家园"}, {"build", "建造"}}},
      {"settings", "设置", {{"main", "界面"}, {"about", "关于"}}},
  };
  for (const auto& d : defs) {
    Page p;
    p.id = d.id;
    p.label = d.label;
    for (const auto& t : d.tabs) {
      p.tabs.push_back(MakeTab(t.first, t.second, PlaceholderSections(p.id, t.first)));
    }
    pages.push_back(std::move(p));
  }
  LOGI("menu: 内置占位菜单 %zu 页", pages.size());
}

bool MenuModel::Parse(const std::string& text, std::string* err) {
  json::Value root;
  if (!json::Parse(text, &root, err)) return false;
  if (!root.isObject()) {
    if (err) *err = "root is not object";
    return false;
  }
  const json::Value* pages_v = root.Get("pages");
  if (!pages_v || !pages_v->isArray() || pages_v->arr.empty()) {
    if (err) *err = "pages missing";
    return false;
  }

  std::vector<Page> parsed;
  for (const auto& pv : pages_v->arr) {
    if (!pv.isObject()) continue;
    Page p;
    p.id = pv.GetStr("id");
    p.label = pv.GetStr("label");
    if (p.label.empty()) p.label = p.id;
    const json::Value* tabs_v = pv.Get("tabs");
    if (tabs_v && tabs_v->isArray()) {
      for (const auto& tv : tabs_v->arr) {
        if (!tv.isObject()) continue;
        Tab t;
        t.id = tv.GetStr("id", "main");
        t.label = tv.GetStr("label");
        const json::Value* secs_v = tv.Get("sections");
        if (secs_v && secs_v->isArray()) {
          for (const auto& sv : secs_v->arr) {
            if (!sv.isObject()) continue;
            Section s;
            s.id = sv.GetStr("id");
            s.label = sv.GetStr("label");
            if (s.label.empty()) s.label = s.id;
            const json::Value* ctrls_v = sv.Get("controls");
            if (ctrls_v && ctrls_v->isArray()) {
              for (const auto& cv : ctrls_v->arr) {
                if (!cv.isObject()) continue;
                Control c;
                c.id = cv.GetStr("id");
                c.type = cv.GetStr("type", "toggle");
                c.label = cv.GetStr("label");
                if (c.label.empty()) c.label = c.id;
                c.unit = cv.GetStr("unit");
                c.source_ref = cv.GetStr("sourceRef");
                const json::Value* def = cv.Get("default");
                if (def) {
                  if (def->isBool()) {
                    c.def_bool = def->b;
                    c.def_num = def->b ? 1 : 0;
                  } else if (def->isNumber()) {
                    c.def_num = def->num;
                    c.def_bool = def->num != 0;
                  } else if (def->isString()) {
                    c.def_num = atof(def->str.c_str());
                  }
                }
                const json::Value* mn = cv.Get("min");
                const json::Value* mx = cv.Get("max");
                if (mn && mn->isNumber()) {
                  c.min_v = mn->num;
                  c.has_range = true;
                }
                if (mx && mx->isNumber()) {
                  c.max_v = mx->num;
                  c.has_range = true;
                }
                c.step = cv.GetNum("step", 0);
                const json::Value* opts = cv.Get("options");
                if (opts && opts->isArray()) {
                  for (const auto& ov : opts->arr) {
                    if (!ov.isObject()) continue;
                    std::string vlabel = ov.GetStr("label");
                    std::string vval = ov.GetStr("value");
                    if (vval.empty()) {
                      const json::Value* ov2 = ov.Get("value");
                      if (ov2) vval = ov2->AsString();
                    }
                    c.options.emplace_back(vval, vlabel.empty() ? vval : vlabel);
                  }
                }
                s.controls.push_back(std::move(c));
              }
            }
            t.sections.push_back(std::move(s));
          }
        }
        p.tabs.push_back(std::move(t));
      }
    }
    if (p.tabs.empty()) p.tabs.push_back(MakeTab("main", "", {}));
    parsed.push_back(std::move(p));
  }
  if (parsed.empty()) {
    if (err) *err = "no valid pages";
    return false;
  }
  pages = std::move(parsed);
  from_spec = true;
  version = static_cast<int>(root.GetNum("version", 1));
  source = root.GetStr("source", "spec/menu.json");
  LOGI("menu: spec 载入 %zu 页 v%d", pages.size(), version);
  return true;
}

// ---------------------------------------------------------------- Menu
bool Menu::LoadFonts(ImGuiIO& io) {
  static const char* kCandidates[] = {
      "/system/fonts/NotoSansCJK-Regular.ttc",
      "/system/fonts/NotoSansCJKsc-Regular.otf",
      "/system/fonts/NotoSansCJKsc-Regular.ttf",
      "/system/fonts/NotoSansSC-Regular.otf",
      "/system/fonts/DroidSansFallbackFull.ttf",
      "/system/fonts/DroidSansFallback.ttf",
  };
  ImFontGlyphRangesBuilder builder;
  builder.AddRanges(io.Fonts->GetGlyphRangesDefault());
  builder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
  for (const auto& p : model_.pages) {
    builder.AddText(p.label.c_str());
    for (const auto& t : p.tabs) {
      builder.AddText(t.label.c_str());
      for (const auto& s : t.sections) {
        builder.AddText(s.label.c_str());
        for (const auto& ctl : s.controls) {
          builder.AddText(ctl.label.c_str());
          builder.AddText(ctl.unit.c_str());
        }
      }
    }
  }
  builder.AddText(kStatusLine);
  builder.AddText(kDisabledTip);
  builder.AddText("折叠 隐藏 关闭 展开 重置界面 缩放 占位 菜单 页面 列表占位 暂未实现");
  static ImVector<ImWchar> ranges;
  builder.BuildRanges(&ranges);

  const float font_px = 15.0f * density_;
  for (const char* path : kCandidates) {
    FILE* f = fopen(path, "rb");
    if (!f) continue;
    fclose(f);
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.OversampleV = 1;
    cfg.PixelSnapH = false;
    cfg.FontNo = 0;  // .ttc 取第 0 个字重
    ImFont* font = io.Fonts->AddFontFromFileTTF(path, font_px, &cfg, ranges.Data);
    if (font) {
      LOGI("menu: 字体 %s (%.1fpx, %zu glyph ranges)", path, font_px, ranges.size());
      g_font_path = path;
      return true;
    }
    LOGW("menu: 字体加载失败 %s", path);
  }
  LOGW("menu: 未找到中文字体，回退默认字体（中文可能显示为方块）");
  io.Fonts->AddFontDefault();
  return false;
}

bool Menu::Init(const std::string& files_dir) {
  files_dir_ = files_dir;
  state_path_ = files_dir.empty() ? std::string() : (files_dir + "/kibo_ui.json");
  model_.BuildPlaceholder();
  LoadState();
  return true;
}

void Menu::Shutdown() {
  SaveState();
  pending_mu_.lock();
  pending_touches_.clear();
  pending_mu_.unlock();
}

bool Menu::SetSpec(const std::string& text, std::string* err) {
  MenuModel m;
  if (!m.Parse(text, err)) {
    LOGE("menu: spec 解析失败: %s", err ? err->c_str() : "?");
    return false;
  }
  model_ = std::move(m);
  state_.page = std::min(state_.page, static_cast<int>(model_.pages.size()) - 1);
  if (state_.page < 0) state_.page = 0;
  state_.tab = 0;
  return true;
}

void Menu::QueueTouch(int action, float x, float y) {
  std::lock_guard<std::mutex> lk(pending_mu_);
  pending_touches_.push_back({action, x, y});
  if (pending_touches_.size() > 64) pending_touches_.erase(pending_touches_.begin());
}

void Menu::FlushTouches(ImGuiIO& io) {
  std::vector<TouchEvent> events;
  {
    std::lock_guard<std::mutex> lk(pending_mu_);
    events.swap(pending_touches_);
  }
  for (const auto& e : events) {
    switch (e.action) {
      case 0:  // DOWN
        io.AddMousePosEvent(e.x, e.y);
        io.AddMouseButtonEvent(0, true);
        break;
      case 1:  // UP
        io.AddMousePosEvent(e.x, e.y);
        io.AddMouseButtonEvent(0, false);
        break;
      case 2:  // MOVE
        io.AddMousePosEvent(e.x, e.y);
        break;
      case 3:  // CANCEL
        io.AddMouseButtonEvent(0, false);
        break;
      case 8:  // SCROLL (y = dy)
        io.AddMouseWheelEvent(0.0f, -e.y * 0.08f);
        break;
      default:
        break;
    }
  }
}

void Menu::ClampState() {
  if (state_.scale < 0.8f) state_.scale = 0.8f;
  if (state_.scale > 1.6f) state_.scale = 1.6f;
  if (model_.pages.empty()) return;
  if (state_.page < 0) state_.page = 0;
  if (state_.page >= static_cast<int>(model_.pages.size())) {
    state_.page = static_cast<int>(model_.pages.size()) - 1;
  }
  int tabs = static_cast<int>(model_.pages[state_.page].tabs.size());
  if (state_.tab < 0) state_.tab = 0;
  if (tabs > 0 && state_.tab >= tabs) state_.tab = tabs - 1;
}

void Menu::DrawTopBar() {
  ImGui::TextColored(kAccent, "%s", kStatusLine);
  ImGui::SameLine();
  if (model_.from_spec) {
    ImGui::TextDisabled("| spec v%d ・ %zu 页", model_.version, model_.pages.size());
  } else {
    ImGui::TextDisabled("| 占位菜单 ・ 等待 spec/menu.json");
  }

  const float btn_area = 210.0f * density_;
  const float gap = ImGui::GetContentRegionAvail().x - btn_area;
  if (gap > 0.0f) {
    ImGui::SameLine();
    ImGui::Dummy(ImVec2(gap, 0.0f));
    ImGui::SameLine();
  } else {
    ImGui::SameLine();
  }
  if (ImGui::SmallButton(state_.collapsed ? "展开" : "折叠")) {
    state_.collapsed = !state_.collapsed;
  }
  ImGui::SameLine();
  if (ImGui::SmallButton("隐藏")) RequestHide();
  ImGui::SameLine();
  if (ImGui::SmallButton("关闭")) RequestQuit();
}

void Menu::DrawNav() {
  const float nav_w = 128.0f * density_;
  const float body_h = ImGui::GetContentRegionAvail().y;
  ImGui::BeginChild("kibo_nav", ImVec2(nav_w, body_h), ImGuiChildFlags_Borders);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 2));
  for (int i = 0; i < static_cast<int>(model_.pages.size()); ++i) {
    const auto& p = model_.pages[i];
    bool sel = (i == state_.page);
    if (sel) ImGui::PushStyleColor(ImGuiCol_Header, kAccentDim);
    if (ImGui::Selectable(p.label.c_str(), sel, 0, ImVec2(0, 32.0f * density_))) {
      state_.page = i;
      state_.tab = 0;
    }
    if (sel) ImGui::PopStyleColor();
  }
  ImGui::PopStyleVar();
  ImGui::EndChild();
  ImGui::SameLine();
}

void Menu::DrawSection(const Section& section) {
  ImGui::PushStyleColor(ImGuiCol_ChildBg, kCardBg);
  ImGui::BeginChild((std::string("sec_") + section.id).c_str(), ImVec2(0, 0), ImGuiChildFlags_Borders);
  ImGui::TextColored(kAccent, "%s", section.label.c_str());
  if (section.controls.empty()) {
    ImGui::TextDisabled("列表占位（M1 不渲染数据）");
  } else {
    for (const auto& c : section.controls) DrawControlDisabled(c);
  }
  ImGui::EndChild();
  ImGui::PopStyleColor();
  ImGui::Spacing();
}

void Menu::DrawControlDisabled(const Control& c) {
  ImGui::PushID(c.id.c_str());
  bool hovered = false;
  ImGui::BeginDisabled(true);
  const std::string& t = c.type;
  if (t == "toggle") {
    bool v = c.def_bool;
    ImGui::Checkbox(c.label.c_str(), &v);
  } else if (t == "slider" || t == "int") {
    float v = static_cast<float>(c.def_num);
    float mn = c.has_range ? static_cast<float>(c.min_v) : 0.0f;
    float mx = c.has_range ? static_cast<float>(c.max_v) : 1.0f;
    if (mx <= mn) mx = mn + 1.0f;
    char fmt[64];
    if (c.unit.empty()) {
      snprintf(fmt, sizeof(fmt), t == "int" ? "%%d" : "%%.2f");
    } else {
      snprintf(fmt, sizeof(fmt), t == "int" ? "%%d %s" : "%%.2f %s", c.unit.c_str());
    }
    if (t == "int") {
      int iv = static_cast<int>(v);
      ImGui::SliderInt(c.label.c_str(), &iv, static_cast<int>(mn), static_cast<int>(mx), fmt);
    } else {
      ImGui::SliderFloat(c.label.c_str(), &v, mn, mx, fmt);
    }
  } else if (t == "combo") {
    const char* preview = c.options.empty() ? "（空）" : c.options.front().second.c_str();
    if (ImGui::BeginCombo(c.label.c_str(), preview)) ImGui::EndCombo();
  } else if (t == "button") {
    ImGui::Button(c.label.c_str(), ImVec2(120, 0));
  } else if (t == "input") {
    char buf[64] = {0};
    ImGui::InputText(c.label.c_str(), buf, sizeof(buf));
  } else {
    ImGui::Text("%s", c.label.c_str());
  }
  hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
  ImGui::EndDisabled();

  // 副标题：按钮/输入/文本这类看起来能点的，直接标「暂未实现」；其余悬停提示
  if (t == "button" || t == "input" || t == "text") {
    ImGui::SameLine();
    ImGui::TextDisabled("%s", kDisabledTip);
  }
  if (hovered) ImGui::SetTooltip("%s", kDisabledTip);
  ImGui::PopID();
}

void Menu::DrawContent() {
  const Page& page = model_.pages[state_.page];
  ImGui::TextColored(kAccent, "%s", page.label.c_str());
  ImGui::SameLine();
  ImGui::TextDisabled("(%d/%d)", state_.page + 1, static_cast<int>(model_.pages.size()));

  // 页内 tab
  if (page.tabs.size() > 1) {
    for (int i = 0; i < static_cast<int>(page.tabs.size()); ++i) {
      if (i > 0) ImGui::SameLine();
      bool sel = (i == state_.tab);
      if (sel) ImGui::PushStyleColor(ImGuiCol_Button, kAccentDim);
      if (ImGui::Button(page.tabs[i].label.c_str())) state_.tab = i;
      if (sel) ImGui::PopStyleColor();
    }
  } else if (page.tabs.size() == 1 && !page.tabs[0].label.empty()) {
    ImGui::TextDisabled("%s", page.tabs[0].label.c_str());
  }
  ImGui::Separator();

  const Tab& tab = page.tabs[std::min(state_.tab, static_cast<int>(page.tabs.size()) - 1)];
  ImGui::BeginChild("kibo_content", ImVec2(0, ImGui::GetContentRegionAvail().y));
  for (const auto& s : tab.sections) DrawSection(s);
  ImGui::EndChild();
}

void Menu::DrawBottomBar() {
  ImGui::SetNextItemWidth(150.0f * density_);
  float scale = state_.scale;
  if (ImGui::SliderFloat("缩放", &scale, 0.8f, 1.6f, "%.2fx")) {
    state_.scale = scale;
  }
  ImGui::SameLine();
  if (ImGui::SmallButton("重置界面")) {
    state_.scale = 1.0f;
    state_.collapsed = false;
    state_.has_pos = false;
    state_.page = 0;
    state_.tab = 0;
  }
  ImGui::SameLine();
  ImGui::TextDisabled("%s", model_.from_spec ? "spec/menu.json" : "占位");
}

void Menu::Draw() {
  want_capture_ = false;
  if (!state_.visible) return;
  if (model_.pages.empty()) return;

  ClampState();
  ImGuiIO& io = ImGui::GetIO();
  ImGui::GetStyle().FontScaleMain = state_.scale;

  const ImVec2 display = io.DisplaySize;
  if (!state_.has_pos) {
    state_.size = ImVec2(std::min(display.x * 0.94f, 760.0f * density_), std::min(display.y * 0.90f, 620.0f * density_));
    state_.pos = ImVec2(display.x * 0.03f, display.y * 0.03f);
    ImGui::SetNextWindowPos(state_.pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(state_.size, ImGuiCond_Always);
    state_.has_pos = true;
  } else {
    ImGui::SetNextWindowPos(state_.pos, ImGuiCond_Once);
    ImGui::SetNextWindowSize(state_.size, ImGuiCond_Once);
  }
  ImGui::SetNextWindowCollapsed(state_.collapsed, ImGuiCond_Always);
  ImGui::SetNextWindowBgAlpha(0.97f);

  const ImGuiWindowFlags flags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav;
  const bool expanded = ImGui::Begin("Kibo (M1)", nullptr, flags);
  const ImVec2 wpos = ImGui::GetWindowPos();
  const ImVec2 wsize = ImGui::GetWindowSize();
  const bool collapsed_now = ImGui::IsWindowCollapsed();

  if (expanded) {
    DrawTopBar();
    ImGui::Separator();
    const float bottom_h = ImGui::GetFrameHeightWithSpacing() + 4.0f;
    ImGui::BeginChild("kibo_body", ImVec2(0, ImGui::GetContentRegionAvail().y - bottom_h));
    DrawNav();
    ImGui::BeginChild("kibo_content_col", ImVec2(0, 0));
    DrawContent();
    ImGui::EndChild();
    ImGui::EndChild();
    ImGui::Separator();
    DrawBottomBar();
  }
  ImGui::End();

  state_.pos = wpos;
  state_.collapsed = collapsed_now;
  if (!collapsed_now) state_.size = wsize;
  want_capture_ = io.WantCaptureMouse;
  SaveWithThrottle(static_cast<float>(ImGui::GetTime()), false);
}

void Menu::SaveWithThrottle(float now, bool force) {
  if (!force && now - last_save_time_ < 1.0f) return;
  last_save_time_ = now;
  SaveState();
}

bool Menu::SaveState() {
  if (state_path_.empty()) return false;
  char buf[512];
  snprintf(buf, sizeof(buf),
           "{\"visible\":%s,\"collapsed\":%s,\"page\":%d,\"tab\":%d,\"scale\":%.3f,"
           "\"pos\":[%.1f,%.1f],\"size\":[%.1f,%.1f]}\n",
           state_.visible ? "true" : "false", state_.collapsed ? "true" : "false", state_.page,
           state_.tab, state_.scale, state_.pos.x, state_.pos.y, state_.size.x, state_.size.y);
  FILE* f = fopen(state_path_.c_str(), "wb");
  if (!f) return false;
  fwrite(buf, 1, strlen(buf), f);
  fclose(f);
  return true;
}

bool Menu::LoadState() {
  if (state_path_.empty()) return false;
  FILE* f = fopen(state_path_.c_str(), "rb");
  if (!f) return false;
  std::string text;
  char buf[512];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
  fclose(f);

  json::Value v;
  std::string err;
  if (!json::Parse(text, &v, &err)) {
    LOGW("menu: 状态文件解析失败: %s", err.c_str());
    return false;
  }
  state_.visible = v.GetBool("visible", true);
  state_.collapsed = v.GetBool("collapsed", false);
  state_.page = static_cast<int>(v.GetNum("page", 0));
  state_.tab = static_cast<int>(v.GetNum("tab", 0));
  state_.scale = static_cast<float>(v.GetNum("scale", 1.0));
  const json::Value* pos = v.Get("pos");
  const json::Value* size = v.Get("size");
  if (pos && pos->isArray() && pos->arr.size() == 2) {
    state_.pos = ImVec2(static_cast<float>(pos->arr[0].num), static_cast<float>(pos->arr[1].num));
    state_.has_pos = true;
  }
  if (size && size->isArray() && size->arr.size() == 2) {
    state_.size = ImVec2(static_cast<float>(size->arr[0].num), static_cast<float>(size->arr[1].num));
  }
  LOGI("menu: 恢复界面状态 page=%d scale=%.2f", state_.page, state_.scale);
  return true;
}

std::string Menu::FontPath() const { return g_font_path; }

std::string Menu::StatusJson() const {
  char buf[512];
  const char* page_label = "";
  if (!model_.pages.empty()) page_label = model_.pages[std::max(0, state_.page)].label.c_str();
  snprintf(buf, sizeof(buf),
           "{\"visible\":%s,\"collapsed\":%s,\"page\":%d,\"tab\":%d,\"scale\":%.2f,"
           "\"pages\":%d,\"controls\":%d,\"fromSpec\":%s,\"pageLabel\":\"%s\"}",
           state_.visible ? "true" : "false", state_.collapsed ? "true" : "false", state_.page,
           state_.tab, state_.scale, static_cast<int>(model_.pages.size()), CountControls(model_),
           model_.from_spec ? "true" : "false", page_label);
  return buf;
}

std::string Menu::ApplyCommand(const std::string& line) {
  json::Value v;
  std::string err;
  if (!json::Parse(line, &v, &err) || !v.isObject()) {
    return "{\"ok\":false,\"error\":\"bad json\"}";
  }
  const std::string cmd = v.GetStr("cmd");
  auto ok = [](const std::string& extra) {
    return "{\"ok\":true" + extra + "}";
  };
  if (cmd == "show") {
    state_.visible = true;
    return ok("");
  }
  if (cmd == "hide") {
    state_.visible = false;
    return ok("");
  }
  if (cmd == "toggle") {
    state_.visible = !state_.visible;
    return ok("");
  }
  if (cmd == "page") {
    int idx = static_cast<int>(v.GetNum("index", -1));
    const std::string name = v.GetStr("name");
    if (idx < 0 && !name.empty()) {
      for (size_t i = 0; i < model_.pages.size(); ++i) {
        if (model_.pages[i].id == name || model_.pages[i].label == name) {
          idx = static_cast<int>(i);
          break;
        }
      }
    }
    if (idx < 0 || idx >= static_cast<int>(model_.pages.size())) {
      return "{\"ok\":false,\"error\":\"page out of range\"}";
    }
    state_.page = idx;
    state_.tab = 0;
    return ok(",\"page\":" + std::to_string(idx));
  }
  if (cmd == "tab") {
    int idx = static_cast<int>(v.GetNum("index", 0));
    if (model_.pages.empty()) return "{\"ok\":false,\"error\":\"no pages\"}";
    int total = static_cast<int>(model_.pages[state_.page].tabs.size());
    if (idx < 0 || idx >= total) return "{\"ok\":false,\"error\":\"tab out of range\"}";
    state_.tab = idx;
    return ok(",\"tab\":" + std::to_string(idx));
  }
  if (cmd == "scale") {
    state_.scale = static_cast<float>(v.GetNum("value", state_.scale));
    ClampState();
    return ok(",\"scale\":" + std::to_string(state_.scale));
  }
  if (cmd == "collapse") {
    state_.collapsed = v.GetBool("value", true);
    return ok("");
  }
  if (cmd == "reset") {
    state_.scale = 1.0f;
    state_.page = 0;
    state_.tab = 0;
    state_.collapsed = false;
    state_.has_pos = false;
    return ok("");
  }
  if (cmd == "status") return ok(",\"state\":" + StatusJson());
  if (cmd == "save") {
    SaveState();
    return ok("");
  }
  return "{\"ok\":false,\"error\":\"unknown cmd\"}";
}

}  // namespace kibo
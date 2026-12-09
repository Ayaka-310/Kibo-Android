// 桌面桩：不依赖 GL / 安卓，验证 native/src/menu_ui.cpp 的渲染覆盖。
//
// 做三件事：
//   1. 用项目自带的 kibo::json 解析 spec/menu.json，填成 kibo::MenuModel；
//   2. 建一个无后端的 ImGui context，逐页/逐 tab 调 MenuUiFrame（NewFrame/Render 照常）；
//   3. 读 menu_ui.cpp 在 -DKIBO_MENU_UI_STATS 下导出的计数，打印每页/每控件渲染次数并校验。
//
// 构建/运行：tools/menuspec/build_menu_stub.sh [spec/menu.json]
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "imgui.h"
#include "kibo/menu_ui.hpp"
#include "menu_spec_loader.hpp"

extern "C" {
void kibo_menu_ui_stats_reset();
int kibo_menu_ui_stats_frames();
int kibo_menu_ui_stats_records();
int kibo_menu_ui_stats_nav_draws();
int kibo_menu_ui_stats_tab_draws();
int kibo_menu_ui_stats_page_draws(int page_index);
const char* kibo_menu_ui_stats_record_id(int i);
const char* kibo_menu_ui_stats_record_page(int i);
const char* kibo_menu_ui_stats_record_tab(int i);
const char* kibo_menu_ui_stats_record_section(int i);
int kibo_menu_ui_stats_nav_count();
int kibo_menu_ui_stats_nav_rect(int i, float* x, float* y, float* w, float* h);
int kibo_menu_ui_stats_tab_page();
int kibo_menu_ui_stats_tab_count();
int kibo_menu_ui_stats_tab_rect(int i, float* x, float* y, float* w, float* h);
}

namespace {

const char* kExpectedPages[] = {"战斗", "自由移动", "视觉", "皮肤", "角色",
                                "剧情", "传送", "世界", "家园", "设置"};

}  // namespace

int main(int argc, char** argv) {
  const char* spec_path = (argc > 1) ? argv[1] : "spec/menu.json";
  std::ifstream in(spec_path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "无法打开 %s\n", spec_path);
    return 2;
  }
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  kibo::MenuModel model;
  std::string err;
  if (!menuspec::LoadModel(text, model, &err)) {
    std::fprintf(stderr, "解析 menu.json 失败: %s\n", err.c_str());
    return 2;
  }

  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  io.DisplaySize = ImVec2(1080.0f, 1920.0f);
  io.DeltaTime = 1.0f / 60.0f;
  // 没有真实渲染后端：声明支持动态字体纹理，避免 ImGui 走 legacy atlas 构建路径
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  io.BackendRendererName = "menu-stub";
  kibo::MenuUiInit(nullptr);

  kibo::MenuState state;
  state.tab.assign(model.pages.size(), 0);

  // 预热两帧，确保字体 atlas / style.FontSizeBase 就绪
  for (int i = 0; i < 2; ++i) {
    ImGui::NewFrame();
    kibo::MenuUiFrame(model, state);
    ImGui::Render();
  }

  kibo_menu_ui_stats_reset();
  int frames = 0;
  for (size_t p = 0; p < model.pages.size(); ++p) {
    const kibo::Page& page = model.pages[p];
    const int tabs = static_cast<int>(page.tabs.size());
    for (int t = 0; t < (tabs > 0 ? tabs : 1); ++t) {
      state.page = static_cast<int>(p);
      state.tab[p] = t;
      ImGui::NewFrame();
      kibo::MenuUiFrame(model, state);
      ImGui::Render();
      ++frames;
    }
  }

  // ---- 统计 ----
  // 按渲染顺序逐个比对（spec 允许同一 id 重复出现，例如 app.storyFocus，因此不能按 id 聚合）
  std::vector<std::string> expected_ids;
  std::vector<std::string> expected_pages_of_id;
  for (const kibo::Page& p : model.pages) {
    for (const kibo::Tab& t : p.tabs) {
      for (const kibo::Section& s : t.sections) {
        for (const kibo::Control& c : s.controls) {
          expected_ids.push_back(c.id);
          expected_pages_of_id.push_back(p.id);
        }
      }
    }
  }
  const int expected_controls = static_cast<int>(expected_ids.size());
  const int expected_pages = static_cast<int>(model.pages.size());

  std::map<std::string, int> by_page;
  const int records = kibo_menu_ui_stats_records();
  for (int i = 0; i < records; ++i) by_page[kibo_menu_ui_stats_record_page(i)]++;

  bool ok = true;
  if (static_cast<int>(model.pages.size()) != 10) {
    std::fprintf(stderr, "页数 %zu != 10\n", model.pages.size());
    ok = false;
  }
  for (int i = 0; i < expected_pages && i < static_cast<int>(model.pages.size()); ++i) {
    if (model.pages[static_cast<size_t>(i)].label != kExpectedPages[i]) {
      std::fprintf(stderr, "第 %d 页 label=%s != %s\n", i,
                   model.pages[static_cast<size_t>(i)].label.c_str(), kExpectedPages[i]);
      ok = false;
    }
  }
  if (records != expected_controls) {
    std::fprintf(stderr, "控件渲染总数 %d != %d\n", records, expected_controls);
    ok = false;
  }

  std::printf("=== 每页渲染次数（frames=%d, records=%d）===\n", kibo_menu_ui_stats_frames(),
              records);
  for (size_t p = 0; p < model.pages.size(); ++p) {
    const kibo::Page& page = model.pages[p];
    int controls = 0;
    int sections = 0;
    for (const kibo::Tab& t : page.tabs) {
      sections += static_cast<int>(t.sections.size());
      for (const kibo::Section& s : t.sections) controls += static_cast<int>(s.controls.size());
    }
    const int drawn = by_page[page.id];
    std::printf("[%zu] %-9s %-5s tabs=%d sections=%-2d controls=%-3d 渲染=%d\n", p,
                page.id.c_str(), page.label.c_str(), static_cast<int>(page.tabs.size()), sections,
                controls, drawn);
  }

  std::printf("=== 每个控件渲染次数 ===\n");
  int index = 0;
  for (const kibo::Page& page : model.pages) {
    for (const kibo::Tab& tab : page.tabs) {
      for (const kibo::Section& section : tab.sections) {
        for (const kibo::Control& c : section.controls) {
          const bool drawn = index < records && expected_ids[static_cast<size_t>(index)] == c.id &&
                             std::strcmp(kibo_menu_ui_stats_record_id(index), c.id.c_str()) == 0;
          const int count = drawn ? 1 : 0;
          std::printf("[%3d] %-38s %-7s %s/%s/%s 次数=%d\n", index, c.id.c_str(),
                      c.type.c_str(), page.id.c_str(), tab.id.c_str(), section.id.c_str(), count);
          if (!drawn) {
            std::fprintf(stderr, "控件 %s 未按顺序渲染（记录 id=%s）\n", c.id.c_str(),
                         kibo_menu_ui_stats_record_id(index));
            ok = false;
          }
          ++index;
        }
      }
    }
  }

  const int nav = kibo_menu_ui_stats_nav_draws();
  const int tab_draws = kibo_menu_ui_stats_tab_draws();
  std::printf("=== 汇总 ===\n");
  std::printf("frames=%d pages=%d controls=%d/%d nav=%d tabs=%d\n", kibo_menu_ui_stats_frames(),
              expected_pages, records, expected_controls, nav, tab_draws);

  if (frames != expected_pages + 1) {  // 传送页有 2 个 tab，额外 1 帧
    std::fprintf(stderr, "帧数 %d != %d\n", frames, expected_pages + 1);
    ok = false;
  }
  if (nav != expected_pages * frames) {
    std::fprintf(stderr, "导航项绘制 %d != %d\n", nav, expected_pages * frames);
    ok = false;
  }
  if (tab_draws < 4) {
    std::fprintf(stderr, "tab 绘制次数异常: %d\n", tab_draws);
    ok = false;
  }

  // ---- 触摸映射验证：无鼠标后端时 down/move/up 也能点中导航与 tab ----
  auto render_one = [&]() {
    ImGui::NewFrame();
    kibo::MenuUiFrame(model, state);
    ImGui::Render();
  };

  bool touch_nav = false;
  float nx = 0.0f, ny = 0.0f, nw = 0.0f, nh = 0.0f;
  state.page = 0;
  render_one();
  if (kibo_menu_ui_stats_nav_count() == expected_pages &&
      kibo_menu_ui_stats_nav_rect(2, &nx, &ny, &nw, &nh) != 0) {
    const float cx = nx + nw * 0.5f;
    const float cy = ny + nh * 0.5f;
    touch_nav = kibo::MenuUiTouch(0, cx, cy);
    render_one();
    touch_nav = kibo::MenuUiTouch(2, cx, cy) && touch_nav;
    render_one();
    touch_nav = touch_nav && (state.page == 2);
  }
  if (!touch_nav) {
    std::fprintf(stderr, "触摸点导航第 3 页失败（page=%d）\n", state.page);
    ok = false;
  }

  bool touch_tab = false;
  state.page = 6;
  state.tab[6] = 0;
  render_one();
  if (kibo_menu_ui_stats_tab_page() == 6 && kibo_menu_ui_stats_tab_count() == 2) {
    float tx = 0.0f, ty = 0.0f, tw = 0.0f, th = 0.0f;
    if (kibo_menu_ui_stats_tab_rect(1, &tx, &ty, &tw, &th) != 0) {
      const float cx = tx + tw * 0.5f;
      const float cy = ty + th * 0.5f;
      touch_tab = kibo::MenuUiTouch(0, cx, cy);
      render_one();
      touch_tab = kibo::MenuUiTouch(2, cx, cy) && touch_tab;
      render_one();
      touch_tab = touch_tab && (state.tab[6] == 1);
    }
  }
  if (!touch_tab) {
    std::fprintf(stderr, "触摸切换传送页 tab 失败（tab=%d）\n", state.tab[6]);
    ok = false;
  }

  const bool outside_down = kibo::MenuUiTouch(0, 1.0f, 1.0f);
  const bool outside_up = kibo::MenuUiTouch(2, 1.0f, 1.0f);
  const bool touch_outside = !outside_down && !outside_up;
  if (!touch_outside) std::fprintf(stderr, "窗口外触摸不应被消费\n");
  std::printf("TOUCH: nav=%s tab=%s outside=%s\n", touch_nav ? "OK" : "FAIL",
              touch_tab ? "OK" : "FAIL", touch_outside ? "OK" : "FAIL");
  ok = ok && touch_nav && touch_tab && touch_outside;

  std::printf("%s\n", ok ? "RESULT: OK（10 页 / 185 控件全部渲染且各 1 次；触摸可用）"
                         : "RESULT: FAIL");
  ImGui::DestroyContext();
  return ok ? 0 : 1;
}
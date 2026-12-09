// Kibo 悬浮窗菜单：10 页导航 / 页内 tab / 卡片分区 / 全部控件 disabled。
// 菜单结构来自 spec/menu.json（由 menuspec 产出），未读到时用内置 10 页占位。
#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"

namespace kibo {

struct Control {
  std::string id;
  std::string type;  // toggle|slider|int|combo|button|input|text
  std::string label;
  std::string unit;
  std::string source_ref;
  bool def_bool = false;
  double def_num = 0;
  double min_v = 0, max_v = 1, step = 0;
  bool has_range = false;
  std::vector<std::pair<std::string, std::string>> options;  // value,label
};

struct Section {
  std::string id;
  std::string label;
  std::vector<Control> controls;
};

struct Tab {
  std::string id;
  std::string label;  // 空表示不显示 tab 条
  std::vector<Section> sections;
};

struct Page {
  std::string id;
  std::string label;
  std::vector<Tab> tabs;
};

struct MenuModel {
  bool from_spec = false;
  int version = 0;
  std::string source;
  std::vector<Page> pages;
  void BuildPlaceholder();
  bool Parse(const std::string& text, std::string* err);
};

struct UiState {
  bool visible = true;
  bool collapsed = false;
  int page = 0;
  int tab = 0;
  float scale = 1.0f;
  ImVec2 pos{0, 0};
  ImVec2 size{0, 0};
  bool has_pos = false;
};

class Menu {
 public:
  bool Init(const std::string& files_dir);
  void Shutdown();

  bool SetSpec(const std::string& text, std::string* err);
  bool HasSpec() const { return model_.from_spec; }
  int PageCount() const { return static_cast<int>(model_.pages.size()); }

  // 中文字体（/system/fonts/NotoSansCJK*.ttc），在建 ImGui context 后调用
  bool LoadFonts(ImGuiIO& io);

  // 触摸/鼠标事件在 NewFrame 之前刷入 ImGui IO（避免丢帧）
  void FlushTouches(ImGuiIO& io);
  void QueueTouch(int action, float x, float y);

  // 一帧：NewFrame 之后调用
  void Draw();

  bool visible() const { return state_.visible; }
  void set_visible(bool v) { state_.visible = v; }
  void SetDensity(float d) { density_ = d > 0.1f ? d : 1.0f; }

  std::string StatusJson() const;
  std::string FontPath() const;
  std::string ApplyCommand(const std::string& line);
  bool SaveState();
  bool LoadState();
  void RequestHide() { want_hide_ = true; }
  void RequestQuit() { want_quit_ = true; }
  bool take_hide_request() { bool v = want_hide_; want_hide_ = false; return v; }
  bool take_quit_request() { bool v = want_quit_; want_quit_ = false; return v; }

  bool WantCapture() const { return want_capture_; }

 private:
  void DrawTopBar();
  void DrawBody();
  void DrawNav();
  void DrawContent();
  void DrawSection(const Section& section);
  void DrawControlDisabled(const Control& c);
  void DrawBottomBar();
  void ClampState();
  void SaveWithThrottle(float now, bool force);

  MenuModel model_;
  UiState state_;
  std::string files_dir_;
  std::string state_path_;
  float density_ = 2.0f;
  bool want_capture_ = false;
  bool want_hide_ = false;
  bool want_quit_ = false;
  float last_save_time_ = 0;
  int pending_rows_ = 0;

  struct TouchEvent {
    int action;
    float x, y;
  };
  std::mutex pending_mu_;
  std::vector<TouchEvent> pending_touches_;
};

}  // namespace kibo
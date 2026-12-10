// JNI 桥（Java com.kibo.overlay.NativeBridge -> libkibo.so）。
// M1：只做悬浮窗菜单渲染 + 目标进程只读探测，不注册任何游戏 hook。
#include <jni.h>

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"
#include "jni_common.hpp"
#include "kibo/menu.hpp"
#include "kibo/menu_ui.hpp"
#include "log.hpp"

namespace kibo {
namespace overlay {
namespace {

const char* kMenuAsset = "menu.json";

// 菜单控件变更队列：native 渲染线程写、JNI 轮询取走、Java 转成 IPC set 命令发给游戏进程。
std::mutex g_change_mu;
std::deque<std::string> g_change_queue;
constexpr size_t kMaxQueuedChanges = 256;

void OnMenuControlChanged(const char* id, int type, double value, const char* text) {
  if (id == nullptr || *id == '\0') return;
  char buf[512];
  if (type == 2 && text != nullptr) {
    std::snprintf(buf, sizeof(buf), "%s\t%d\t%.6f\t%s", id, type, value, text);
  } else {
    std::snprintf(buf, sizeof(buf), "%s\t%d\t%.6f", id, type, value);
  }
  std::lock_guard<std::mutex> lk(g_change_mu);
  if (g_change_queue.size() < kMaxQueuedChanges) g_change_queue.emplace_back(buf);
}

const char* kProbeNames[] = {
    "il2cpp_domain_get",
    "il2cpp_domain_assembly_open",
    "il2cpp_class_from_name",
    "il2cpp_class_get_method_from_name",
    "il2cpp_method_from_name",
    "il2cpp_field_get_offset",
    "il2cpp_thread_attach",
    "il2cpp_thread_current",
    "il2cpp_runtime_invoke",
    "il2cpp_string_new",
    "il2cpp_object_new",
    "il2cpp_gc_disable",
    "il2cpp_assembly_get_image",
};

std::string JStr(JNIEnv* env, jstring s) {
  if (!s) return std::string();
  const char* c = env->GetStringUTFChars(s, nullptr);
  std::string out = c ? c : "";
  if (c) env->ReleaseStringUTFChars(s, c);
  return out;
}

jstring NewJStr(JNIEnv* env, const std::string& s) {
  return env->NewStringUTF(s.c_str());
}

std::string ReadAsset(AAssetManager* mgr, const char* name, bool* ok) {
  *ok = false;
  AAsset* asset = AAssetManager_open(mgr, name, AASSET_MODE_BUFFER);
  if (!asset) return std::string();
  const off_t len = AAsset_getLength(asset);
  std::string out;
  out.resize(static_cast<size_t>(len));
  int n = AAsset_read(asset, &out[0], static_cast<size_t>(len));
  AAsset_close(asset);
  if (n <= 0) return std::string();
  out.resize(static_cast<size_t>(n));
  *ok = true;
  return out;
}

// ---- /proc/self/maps：找 libil2cpp.so 基址与路径 ----
bool FindLib(const char* soname, unsigned long* base, unsigned long* size, std::string* path) {
  FILE* f = fopen("/proc/self/maps", "r");
  if (!f) return false;
  char line[1024];
  bool found = false;
  unsigned long lo_all = 0, hi_all = 0;
  while (fgets(line, sizeof(line), f)) {
    if (!strstr(line, soname)) continue;
    unsigned long lo = 0, hi = 0;
    if (sscanf(line, "%lx-%lx", &lo, &hi) != 2) continue;
    if (!found) {
      found = true;
      lo_all = lo;
      char* p = strchr(line, '/');
      if (p) {
        std::string s(p);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        const char* kDeleted = " (deleted)";
        const size_t dl = strlen(kDeleted);
        if (s.size() > dl && s.compare(s.size() - dl, dl, kDeleted) == 0) s.resize(s.size() - dl);
        *path = s;
      }
    }
    hi_all = hi;
  }
  fclose(f);
  if (!found) return false;
  *base = lo_all;
  *size = hi_all - lo_all;
  return true;
}

}  // namespace

int InitMenuFromJson(const std::string& text) {
  std::string err;
  g_model = MenuModel();
  if (!text.empty() && g_model.Parse(text, &err)) {
    LOGI("menu.json 解析成功：%d 页（%s）", static_cast<int>(g_model.pages.size()),
         g_model.source.c_str());
  } else {
    if (!text.empty()) LOGW("menu.json 解析失败（%s），回落 BuildPlaceholder()", err.c_str());
    else LOGW("assets/menu.json 缺失，回落 BuildPlaceholder()");
    g_model.BuildPlaceholder();
  }
  const int pages = static_cast<int>(g_model.pages.size());
  g_state.tab.assign(pages > 0 ? pages : 1, 0);
  if (g_state.page < 0 || g_state.page >= pages) g_state.page = 0;
  return pages;
}

std::string StateToString() {
  char head[256];
  snprintf(head, sizeof(head), "v1|page=%d|scale=%.3f|x=%.1f|y=%.1f|collapsed=%d|tabs=",
           g_state.page, g_state.scale, g_state.x, g_state.y, g_state.collapsed ? 1 : 0);
  std::string out(head);
  for (size_t i = 0; i < g_state.tab.size(); i++) {
    if (i) out += ",";
    out += std::to_string(g_state.tab[i]);
  }
  return out;
}

void StateFromString(const std::string& s) {
  if (s.empty()) return;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t end = s.find('|', pos);
    std::string item = s.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    size_t eq = item.find('=');
    if (eq != std::string::npos) {
      std::string k = item.substr(0, eq);
      std::string v = item.substr(eq + 1);
      if (k == "page") {
        g_state.page = atoi(v.c_str());
      } else if (k == "scale") {
        g_state.scale = static_cast<float>(atof(v.c_str()));
      } else if (k == "x") {
        g_state.x = static_cast<float>(atof(v.c_str()));
      } else if (k == "y") {
        g_state.y = static_cast<float>(atof(v.c_str()));
      } else if (k == "collapsed") {
        g_state.collapsed = atoi(v.c_str()) != 0;
      } else if (k == "tabs") {
        g_state.tab.clear();
        size_t p2 = 0;
        while (p2 <= v.size() && !v.empty()) {
          size_t e2 = v.find(',', p2);
          std::string tok = v.substr(p2, e2 == std::string::npos ? std::string::npos : e2 - p2);
          if (!tok.empty()) g_state.tab.push_back(atoi(tok.c_str()));
          if (e2 == std::string::npos) break;
          p2 = e2 + 1;
        }
      }
    }
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  const int pages = static_cast<int>(g_model.pages.size());
  if (g_state.tab.size() < static_cast<size_t>(pages)) g_state.tab.resize(pages > 0 ? pages : 1, 0);
  if (g_state.page < 0 || g_state.page >= pages) g_state.page = 0;
  if (g_state.scale < 0.8f) g_state.scale = 0.8f;
  if (g_state.scale > 1.6f) g_state.scale = 1.6f;
  // 宿主解析完状态马上同步位姿：打开悬浮窗首帧（addView）前就要能拿到菜单矩形。
  MenuUiSetStateHint(g_state.x, g_state.y, g_state.scale);
}

std::string ProbeReport() {
  std::string out;
  unsigned long base = 0, size = 0;
  std::string path;
  if (!FindLib("libil2cpp.so", &base, &size, &path)) {
    out += "[dlsym] libil2cpp.so not loaded (not in /proc/self/maps)\n";
    return out;
  }
  char buf[512];
  snprintf(buf, sizeof(buf), "[maps] libil2cpp.so base=0x%lx size=0x%lx path=%s\n", base, size,
           path.c_str());
  out += buf;

  // 只取已加载句柄（RTLD_NOLOAD），不主动 dlopen 新库，避免副作用
  void* handle = nullptr;
  if (!path.empty()) {
    handle = dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (!handle) {
      dlerror();
      handle = dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
    }
  }
  if (!handle) handle = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
  if (!handle) {
    out += "[dlopen] RTLD_NOLOAD miss (libil2cpp.so 不在已加载表)\n";
    return out;
  }
  snprintf(buf, sizeof(buf), "[dlopen] handle=0x%lx (RTLD_NOLOAD)\n",
           reinterpret_cast<unsigned long>(handle));
  out += buf;
  int hit = 0;
  for (const char* name : kProbeNames) {
    void* addr = dlsym(handle, name);
    if (addr) {
      hit++;
      snprintf(buf, sizeof(buf), "[dlsym] %s=0x%lx\n", name,
               reinterpret_cast<unsigned long>(addr));
    } else {
      snprintf(buf, sizeof(buf), "[dlsym] %s=miss\n", name);
    }
    out += buf;
  }
  snprintf(buf, sizeof(buf), "[dlsym] %d/%d hit (libil2cpp.so 导出表)", hit,
           static_cast<int>(sizeof(kProbeNames) / sizeof(kProbeNames[0])));
  out += buf;
  dlclose(handle);
  return out;
}

}  // namespace overlay
}  // namespace kibo

using namespace kibo::overlay;

extern "C" {

// 游戏进程入口由 gameproc 提供（native/src/game/game_entry.cpp）；弱符号，缺失时不影响悬浮窗。
namespace kibo {
namespace game {
__attribute__((weak)) void OnJniLoad(JavaVM* vm);
}
}  // namespace kibo

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
  LOGI("libkibo.so 0.1.1 loaded (JNI_OnLoad)");
  if (kibo::game::OnJniLoad != nullptr) {
    kibo::game::OnJniLoad(vm);  // 游戏进程才会真正初始化（内部自查包名/进程）
  }
  return JNI_VERSION_1_6;
}

// 游戏进程上报的"已接入控件 id 列表"（逗号分隔），菜单据此显示已接入/未接入。
JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetAvailableCsv(JNIEnv* env, jclass,
                                                                               jstring csv) {
  const std::string s = JStr(env, csv);
  kibo::MenuUiSetAvailableCsv(s.c_str());
}

// 配置保存/读取（宿主传 filesDir 路径）
JNIEXPORT jboolean JNICALL Java_com_kibo_overlay_NativeBridge_nativeSaveConfig(JNIEnv* env, jclass,
                                                                              jstring path) {
  const std::string p = JStr(env, path);
  return kibo::MenuUiSaveConfig(p.c_str()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeReapplyAll(JNIEnv*, jclass) {
  kibo::MenuUiReapplyAll();
}

JNIEXPORT jboolean JNICALL Java_com_kibo_overlay_NativeBridge_nativeLoadConfig(JNIEnv* env, jclass,
                                                                              jstring path) {
  const std::string p = JStr(env, path);
  return kibo::MenuUiLoadConfig(p.c_str()) ? JNI_TRUE : JNI_FALSE;
}

// 文本输入请求：菜单点中文本框时由宿主弹系统输入框
JNIEXPORT jstring JNICALL Java_com_kibo_overlay_NativeBridge_nativePollTextRequest(JNIEnv* env, jclass) {
  const char* req = kibo::MenuUiPollTextRequest();
  if (req == nullptr) return nullptr;
  return env->NewStringUTF(req);
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeApplyText(JNIEnv* env, jclass,
                                                                         jstring id, jstring text) {
  const std::string sid = JStr(env, id);
  const std::string stext = JStr(env, text);
  kibo::MenuUiApplyText(sid.c_str(), stext.c_str());
}

// 后端动态下拉选项回传（宿舍换装等）
JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetComboOptions(JNIEnv* env, jclass,
                                                                               jstring id, jstring csv) {
  const std::string sid = JStr(env, id);
  const std::string scsv = JStr(env, csv);
  kibo::MenuUiSetComboOptions(sid.c_str(), scsv.c_str());
}

// 后端数值回传（读坐标 → 菜单 X/Y/Z 滑块）
JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetNumber(JNIEnv* env, jclass,
                                                                          jstring id, jdouble value) {
  const std::string s = JStr(env, id);
  kibo::MenuUiSetNumber(s.c_str(), static_cast<double>(value));
}

// 取走一条控件变更（"id\ttype\tvalue[\ttext]"）；没有则返回 null。
JNIEXPORT jstring JNICALL Java_com_kibo_overlay_NativeBridge_nativePollChange(JNIEnv* env, jclass) {
  std::string out;
  {
    std::lock_guard<std::mutex> lk(g_change_mu);
    if (!g_change_queue.empty()) {
      out = std::move(g_change_queue.front());
      g_change_queue.pop_front();
    }
  }
  if (out.empty()) return nullptr;
  return env->NewStringUTF(out.c_str());
}

JNIEXPORT jint JNICALL
Java_com_kibo_overlay_NativeBridge_nativeInit(JNIEnv* env, jclass, jobject asset_manager,
                                              jstring font_path) {
  AAssetManager* mgr = asset_manager ? AAssetManager_fromJava(env, asset_manager) : nullptr;
  std::string json;
  if (mgr) {
    bool ok = false;
    json = ReadAsset(mgr, kMenuAsset, &ok);
    if (!ok) LOGW("读取 assets/%s 失败", "menu.json");
  }
  const int pages = InitMenuFromJson(json);
  kibo::MenuUiSetChangeCallback(&OnMenuControlChanged);
  const std::string font = JStr(env, font_path);
  if (!font.empty()) {
    g_font_path = font;
    LOGI("中文字体: %s", font.c_str());
  } else {
    LOGW("未传中文字体，菜单中文可能显示为方块");
  }
  return pages;
}

JNIEXPORT jboolean JNICALL
Java_com_kibo_overlay_NativeBridge_nativeSetSurface(JNIEnv* env, jclass, jobject surface, jint w,
                                                    jint h) {
  if (!surface) return JNI_FALSE;
  ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
  if (!window) {
    LOGE("nativeSetSurface: ANativeWindow_fromSurface 为空");
    return JNI_FALSE;
  }
  const bool ok = InitGl(window, w, h, nullptr);
  if (!ok) ANativeWindow_release(window);
  return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeResize(JNIEnv*, jclass, jint w,
                                                                       jint h) {
  ResizeGl(w, h);
}

JNIEXPORT jint JNICALL Java_com_kibo_overlay_NativeBridge_nativeRender(JNIEnv*, jclass) {
  return RenderFrame();
}

JNIEXPORT jboolean JNICALL Java_com_kibo_overlay_NativeBridge_nativeTouch(JNIEnv*, jclass,
                                                                        jint action, jfloat x,
                                                                        jfloat y) {
  QueueTouch(action, x, y);
  return JNI_TRUE;
}

JNIEXPORT jstring JNICALL Java_com_kibo_overlay_NativeBridge_nativeGetState(JNIEnv* env, jclass) {
  return NewJStr(env, StateToString());
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetState(JNIEnv* env, jclass,
                                                                       jstring state) {
  StateFromString(JStr(env, state));
}

// ---- 宿主窗口同步（悬浮窗不再是全屏窗口，窗口 = 当前可见内容矩形）----
JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetScreenSize(JNIEnv*, jclass,
                                                                             jint w, jint h) {
  kibo::MenuUiSetScreenSize(w, h);
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetVisibleMode(JNIEnv*, jclass,
                                                                              jint mode) {
  kibo::MenuUiSetVisibleMode(mode);
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeSetBallRect(JNIEnv*, jclass,
                                                                           jint x, jint y,
                                                                           jint w, jint h) {
  kibo::MenuUiSetBallRect(x, y, w, h);
}

// 读当前可见矩形：out[0..3]=x,y,w,h（屏幕像素），out[4]=mode(0隐藏/1菜单/2小球)。
JNIEXPORT jboolean JNICALL Java_com_kibo_overlay_NativeBridge_nativeGetVisibleRect(JNIEnv* env,
                                                                                  jclass,
                                                                                  jintArray out) {
  if (out == nullptr || env->GetArrayLength(out) < 5) return JNI_FALSE;
  int x = 0, y = 0, w = 0, h = 0, mode = 0;
  kibo::MenuUiGetRect(&x, &y, &w, &h, &mode);
  const jint v[5] = {x, y, w, h, mode};
  env->SetIntArrayRegion(out, 0, 5, v);
  return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeReleaseSurface(JNIEnv*, jclass) {
  kibo::overlay::ReleaseGl();
}

JNIEXPORT void JNICALL Java_com_kibo_overlay_NativeBridge_nativeShutdown(JNIEnv*, jclass) {
  kibo::overlay::ShutdownGl();
}

JNIEXPORT jstring JNICALL Java_com_kibo_overlay_NativeBridge_nativeProbe(JNIEnv* env, jclass) {
  return NewJStr(env, ProbeReport());
}

// 字体诊断（设置页/Activity 显示；error 非空时菜单顶部也会画 FONT FAIL）
JNIEXPORT jstring JNICALL Java_com_kibo_overlay_NativeBridge_nativeFontInfo(JNIEnv* env, jclass) {
  const char* path = kibo::MenuUiFontPath();
  const char* err = kibo::MenuUiFontError();
  char buf[2048];
  snprintf(buf, sizeof(buf), "{\"path\":\"%s\",\"found\":%d,\"needed\":%d,\"error\":\"%s\"}",
           path ? path : "", kibo::MenuUiFontGlyphsFound(), kibo::MenuUiFontGlyphsNeeded(),
           err ? err : "");
  return NewJStr(env, buf);
}

}  // extern "C"
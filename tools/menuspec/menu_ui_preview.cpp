// 桌面预览：用 ImGui 的 draw data 做一个纯 CPU 光栅器，把菜单渲染成 PNG。
// 目的：在手机/桌面都没有 GL 的情况下，人工检查排版、颜色、中文字体是否正常。
// 不是产品代码，只放在 tools/menuspec 下；不参与 APK 构建。
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "imgui.h"
#include "kibo/menu_ui.hpp"
#include "menu_spec_loader.hpp"

namespace {

// ---------------------------------------------------------------- 图像
struct Image {
  int w = 0;
  int h = 0;
  std::vector<unsigned char> rgba;

  Image(int width, int height) : w(width), h(height), rgba(size_t(width) * height * 4) {
    for (int y = 0; y < h; ++y) {
      for (int x = 0; x < w; ++x) {
        unsigned char* p = &rgba[(size_t(y) * w + x) * 4];
        // 模拟游戏画面底：深蓝灰渐变
        p[0] = static_cast<unsigned char>(22 + y * 18 / (h > 1 ? h : 1));
        p[1] = static_cast<unsigned char>(28 + y * 20 / (h > 1 ? h : 1));
        p[2] = static_cast<unsigned char>(38 + y * 26 / (h > 1 ? h : 1));
        p[3] = 255;
      }
    }
  }

  void Blend(int x, int y, float r, float g, float b, float a) {
    if (a <= 0.0f || x < 0 || y < 0 || x >= w || y >= h) return;
    unsigned char* p = &rgba[(size_t(y) * w + x) * 4];
    const float inv = 1.0f - a;
    p[0] = static_cast<unsigned char>(std::min(255.0f, r * 255.0f * a + p[0] * inv));
    p[1] = static_cast<unsigned char>(std::min(255.0f, g * 255.0f * a + p[1] * inv));
    p[2] = static_cast<unsigned char>(std::min(255.0f, b * 255.0f * a + p[2] * inv));
    p[3] = 255;
  }
};

inline float Edge(float ax, float ay, float bx, float by, float px, float py) {
  return (px - ax) * (by - ay) - (py - ay) * (bx - ax);
}

void Unpack(ImU32 col, float* r, float* g, float* b, float* a) {
  *r = static_cast<float>(col & 0xFF) / 255.0f;
  *g = static_cast<float>((col >> 8) & 0xFF) / 255.0f;
  *b = static_cast<float>((col >> 16) & 0xFF) / 255.0f;
  *a = static_cast<float>((col >> 24) & 0xFF) / 255.0f;
}

struct TexView {
  const unsigned char* px = nullptr;
  int w = 1;
  int h = 1;
  int bpp = 4;
};

void RasterTriangle(Image& img, const TexView& tex, const ImDrawVert& a, const ImDrawVert& b,
                    const ImDrawVert& c, const ImVec4& clip) {
  float area = Edge(a.pos.x, a.pos.y, b.pos.x, b.pos.y, c.pos.x, c.pos.y);
  if (std::fabs(area) < 1e-6f) return;
  const ImDrawVert* v0 = &a;
  const ImDrawVert* v1 = &b;
  const ImDrawVert* v2 = &c;
  if (area < 0.0f) {
    std::swap(v1, v2);
    area = -area;
  }
  const float inv = 1.0f / area;

  const float minx = std::max(clip.x, std::min({v0->pos.x, v1->pos.x, v2->pos.x}));
  const float maxx = std::min(clip.z, std::max({v0->pos.x, v1->pos.x, v2->pos.x}));
  const float miny = std::max(clip.y, std::min({v0->pos.y, v1->pos.y, v2->pos.y}));
  const float maxy = std::min(clip.w, std::max({v0->pos.y, v1->pos.y, v2->pos.y}));
  const int x0 = std::max(0, static_cast<int>(std::floor(minx)));
  const int x1 = std::min(img.w - 1, static_cast<int>(std::ceil(maxx)));
  const int y0 = std::max(0, static_cast<int>(std::floor(miny)));
  const int y1 = std::min(img.h - 1, static_cast<int>(std::ceil(maxy)));
  if (x0 > x1 || y0 > y1) return;

  float cr0, cg0, cb0, ca0, cr1, cg1, cb1, ca1, cr2, cg2, cb2, ca2;
  Unpack(v0->col, &cr0, &cg0, &cb0, &ca0);
  Unpack(v1->col, &cr1, &cg1, &cb1, &ca1);
  Unpack(v2->col, &cr2, &cg2, &cb2, &ca2);

  for (int y = y0; y <= y1; ++y) {
    const float py = static_cast<float>(y) + 0.5f;
    for (int x = x0; x <= x1; ++x) {
      const float px = static_cast<float>(x) + 0.5f;
      const float w0 = Edge(v1->pos.x, v1->pos.y, v2->pos.x, v2->pos.y, px, py) * inv;
      const float w1 = Edge(v2->pos.x, v2->pos.y, v0->pos.x, v0->pos.y, px, py) * inv;
      const float w2 = 1.0f - w0 - w1;
      if (w0 < -0.0005f || w1 < -0.0005f || w2 < -0.0005f) continue;

      const float u = w0 * v0->uv.x + w1 * v1->uv.x + w2 * v2->uv.x;
      const float v = w0 * v0->uv.y + w1 * v1->uv.y + w2 * v2->uv.y;
      int tx = static_cast<int>(u * tex.w);
      int ty = static_cast<int>(v * tex.h);
      tx = std::clamp(tx, 0, tex.w - 1);
      ty = std::clamp(ty, 0, tex.h - 1);
      const unsigned char* tp = tex.px + (size_t(ty) * tex.w + tx) * tex.bpp;
      float tr = 1.0f, tg = 1.0f, tb = 1.0f, ta = 1.0f;
      if (tex.bpp == 4) {
        tr = tp[0] / 255.0f;
        tg = tp[1] / 255.0f;
        tb = tp[2] / 255.0f;
        ta = tp[3] / 255.0f;
      } else {
        ta = tp[0] / 255.0f;
      }
      const float alpha = (w0 * ca0 + w1 * ca1 + w2 * ca2) * ta;
      if (alpha <= 0.002f) continue;
      const float r = (w0 * cr0 + w1 * cr1 + w2 * cr2) * tr;
      const float g = (w0 * cg0 + w1 * cg1 + w2 * cg2) * tg;
      const float bl = (w0 * cb0 + w1 * cb1 + w2 * cb2) * tb;
      img.Blend(x, y, r, g, bl, alpha);
    }
  }
}

void Rasterize(Image& img, ImDrawData* dd) {
  if (dd == nullptr) return;
  const unsigned char white_px[4] = {255, 255, 255, 255};
  for (int li = 0; li < dd->CmdLists.Size; ++li) {
    const ImDrawList* list = dd->CmdLists[li];
    for (int ci = 0; ci < list->CmdBuffer.Size; ++ci) {
      const ImDrawCmd& cmd = list->CmdBuffer[ci];
      if (cmd.UserCallback != nullptr || cmd.ElemCount == 0) continue;
      TexView tex;
      if (cmd.TexRef._TexData != nullptr && cmd.TexRef._TexData->Pixels != nullptr) {
        tex.px = cmd.TexRef._TexData->Pixels;
        tex.w = cmd.TexRef._TexData->Width;
        tex.h = cmd.TexRef._TexData->Height;
        tex.bpp = cmd.TexRef._TexData->BytesPerPixel;
      } else {
        tex.px = white_px;
        tex.w = 1;
        tex.h = 1;
        tex.bpp = 4;
      }
      const ImVec4 clip = cmd.ClipRect;
      const ImDrawIdx* idx = &list->IdxBuffer[cmd.IdxOffset];
      for (unsigned int e = 0; e + 2 < cmd.ElemCount; e += 3) {
        const ImDrawVert& a = list->VtxBuffer[cmd.VtxOffset + idx[e + 0]];
        const ImDrawVert& b = list->VtxBuffer[cmd.VtxOffset + idx[e + 1]];
        const ImDrawVert& c = list->VtxBuffer[cmd.VtxOffset + idx[e + 2]];
        RasterTriangle(img, tex, a, b, c, clip);
      }
    }
  }
}

// ---------------------------------------------------------------- 极简 PNG 写出（无压缩 deflate）
unsigned long Crc32(const unsigned char* data, size_t len) {
  static unsigned long table[256];
  static bool init = false;
  if (!init) {
    for (unsigned long n = 0; n < 256; ++n) {
      unsigned long c = n;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320UL ^ (c >> 1)) : (c >> 1);
      table[n] = c;
    }
    init = true;
  }
  unsigned long crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < len; ++i) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFUL;
}

void PutU32(std::vector<unsigned char>& out, unsigned long v) {
  out.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
  out.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
  out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
  out.push_back(static_cast<unsigned char>(v & 0xFF));
}

void PutChunk(std::vector<unsigned char>& out, const char* type,
              const std::vector<unsigned char>& data) {
  PutU32(out, static_cast<unsigned long>(data.size()));
  const size_t start = out.size();
  out.insert(out.end(), type, type + 4);
  out.insert(out.end(), data.begin(), data.end());
  PutU32(out, Crc32(out.data() + start, out.size() - start));
}

bool WritePng(const char* path, const Image& img) {
  std::vector<unsigned char> raw;
  raw.reserve(size_t(img.h) * (size_t(img.w) * 3 + 1));
  for (int y = 0; y < img.h; ++y) {
    raw.push_back(0);  // filter: none
    for (int x = 0; x < img.w; ++x) {
      const unsigned char* p = &img.rgba[(size_t(y) * img.w + x) * 4];
      raw.push_back(p[0]);
      raw.push_back(p[1]);
      raw.push_back(p[2]);
    }
  }
  // zlib: stored deflate blocks + adler32
  std::vector<unsigned char> z;
  z.push_back(0x78);
  z.push_back(0x01);
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t n = std::min<size_t>(65535, raw.size() - pos);
    const bool last = (pos + n == raw.size());
    z.push_back(last ? 1 : 0);
    z.push_back(static_cast<unsigned char>(n & 0xFF));
    z.push_back(static_cast<unsigned char>((n >> 8) & 0xFF));
    z.push_back(static_cast<unsigned char>((~n) & 0xFF));
    z.push_back(static_cast<unsigned char>(((~n) >> 8) & 0xFF));
    z.insert(z.end(), raw.begin() + static_cast<long>(pos), raw.begin() + static_cast<long>(pos + n));
    pos += n;
  }
  unsigned long a = 1, b = 0;
  for (unsigned char v : raw) {
    a = (a + v) % 65521;
    b = (b + a) % 65521;
  }
  PutU32(z, (b << 16) | a);

  std::vector<unsigned char> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  std::vector<unsigned char> ihdr;
  PutU32(ihdr, static_cast<unsigned long>(img.w));
  PutU32(ihdr, static_cast<unsigned long>(img.h));
  ihdr.push_back(8);  // bit depth
  ihdr.push_back(2);  // RGB
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);
  PutChunk(png, "IHDR", ihdr);
  PutChunk(png, "IDAT", z);
  PutChunk(png, "IEND", {});

  std::ofstream f(path, std::ios::binary);
  if (!f) return false;
  f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
  return f.good();
}

// ---------------------------------------------------------------- 模拟后台：处理动态字体纹理请求
void SyncTextures() {
  ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
  for (int i = 0; i < pio.Textures.Size; ++i) {
    ImTextureData* tex = pio.Textures[i];
    if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates) {
      tex->SetTexID(static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(tex)));
      tex->SetStatus(ImTextureStatus_OK);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  const char* spec_path = "spec/menu.json";
  const char* font_path = nullptr;
  const char* out_path = "build/menu_preview.png";
  int page = 0;
  int tab = 0;
  float scale = 1.0f;
  bool collapsed = false;
  bool no_font = false;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&](const char* def) -> const char* {
      return (i + 1 < argc) ? argv[++i] : def;
    };
    if (a == "--spec") spec_path = next(spec_path);
    else if (a == "--font") font_path = next(font_path);
    else if (a == "--out") out_path = next(out_path);
    else if (a == "--page") page = std::atoi(next("0"));
    else if (a == "--tab") tab = std::atoi(next("0"));
    else if (a == "--scale") scale = static_cast<float>(std::atof(next("1")));
    else if (a == "--collapsed") collapsed = true;
    else if (a == "--no-font") no_font = true;
    else {
      std::fprintf(stderr, "未知参数 %s\n", a.c_str());
      return 2;
    }
  }
  if (!no_font && font_path == nullptr) {
    const char* candidates[] = {"/system/fonts/NotoSansCJK-Regular.ttc",
                                "/system/fonts/NotoSansCJK-Regular.ttf",
                                "/system/fonts/DroidSansFallback.ttf"};
    for (const char* c : candidates) {
      std::ifstream f(c, std::ios::binary);
      if (f.good()) {
        font_path = c;
        break;
      }
    }
  }

  std::ifstream in(spec_path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "无法打开 %s\n", spec_path);
    return 2;
  }
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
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
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
  io.BackendRendererName = "menu-preview";
  kibo::MenuUiInit(font_path);

  kibo::MenuState state;
  state.tab.assign(model.pages.size(), 0);
  state.page = std::clamp(page, 0, static_cast<int>(model.pages.size()) - 1);
  state.tab[state.page] = std::max(0, tab);
  state.scale = std::clamp(scale, 0.8f, 1.6f);
  state.collapsed = collapsed;

  // 预热几帧：让字体烘焙、动态纹理、窗口尺寸稳定
  for (int i = 0; i < 4; ++i) {
    ImGui::NewFrame();
    kibo::MenuUiFrame(model, state);
    ImGui::Render();
    SyncTextures();
  }
  ImGui::NewFrame();
  kibo::MenuUiFrame(model, state);
  ImGui::Render();
  SyncTextures();

  Image img(static_cast<int>(io.DisplaySize.x), static_cast<int>(io.DisplaySize.y));
  Rasterize(img, ImGui::GetDrawData());
  if (!WritePng(out_path, img)) {
    std::fprintf(stderr, "写出 %s 失败\n", out_path);
    ImGui::DestroyContext();
    return 1;
  }

  std::printf("preview: page=%d(%s) tab=%d scale=%.2f font=%s -> %s\n", state.page,
              model.pages[state.page].label.c_str(), tab, state.scale,
              font_path != nullptr ? font_path : "(builtin)", out_path);
  ImGui::DestroyContext();
  return 0;
}

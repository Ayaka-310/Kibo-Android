#include "kibo/vulkan_esp.hpp"

#include <dlfcn.h>
#include <cstring>
#include <cstdint>
#include <atomic>
#include <vector>
#include <mutex>

#include "imgui.h"
#include "backends/imgui_impl_vulkan.h"

#include "features/movement/common.hpp"
#include "log.hpp"

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

using kibo::features::movement::Method;
using kibo::features::movement::CallR;
using kibo::features::movement::CallVoid;
using kibo::features::movement::Vec3;

namespace kibo {
namespace vesp {
namespace {

// ---- Vulkan 状态 ----
struct State {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint32_t image_count = 0;
};
State g;

// ---- Vulkan 函数指针（经 loader 解析） ----
PFN_vkVoidFunction LoadVk(const char* name, void* user);
PFN_vkCreateRenderPass vkCreateRenderPass = nullptr;
PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
PFN_vkQueueSubmit vkQueueSubmit = nullptr;
PFN_vkGetSwapchainImagesKHR vkGetSwapchainImagesKHR = nullptr;
PFN_vkCreateImageView vkCreateImageView = nullptr;
PFN_vkCreateFramebuffer vkCreateFramebuffer = nullptr;
PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass = nullptr;
PFN_vkCmdEndRenderPass vkCmdEndRenderPass = nullptr;
PFN_vkCreateFence vkCreateFence = nullptr;
PFN_vkWaitForFences vkWaitForFences = nullptr;
PFN_vkResetFences vkResetFences = nullptr;

PFN_vkVoidFunction LoadVk(const char* name, void* user) {
  (void)user;
  static void* gdpa = nullptr;
  static void* gipa = nullptr;
  if (!gdpa) {
    void* h = dlopen("libvulkan.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = dlopen("libvulkan.so", RTLD_NOW);
    if (h) { gdpa = dlsym(h, "vkGetDeviceProcAddr"); gipa = dlsym(h, "vkGetInstanceProcAddr"); }
  }
  if (gdpa && g.device) {
    auto fn = reinterpret_cast<PFN_vkVoidFunction(*)(VkDevice, const char*)>(gdpa);
    if (PFN_vkVoidFunction p = fn(g.device, name)) return p;
  }
  if (gipa && g.instance) {
    auto fn = reinterpret_cast<PFN_vkVoidFunction(*)(VkInstance, const char*)>(gipa);
    if (PFN_vkVoidFunction p = fn(g.instance, name)) return p;
  }
  static void* h = dlopen("libvulkan.so", RTLD_NOW | RTLD_NOLOAD);
  if (!h) h = dlopen("libvulkan.so", RTLD_NOW);
  return h ? reinterpret_cast<PFN_vkVoidFunction>(dlsym(h, name)) : nullptr;
}

void ResolveVk() {
  static std::atomic<bool> done{false};
  if (done.exchange(true)) return;
  vkCreateRenderPass = (PFN_vkCreateRenderPass)LoadVk("vkCreateRenderPass", nullptr);
  vkCreateCommandPool = (PFN_vkCreateCommandPool)LoadVk("vkCreateCommandPool", nullptr);
  vkAllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)LoadVk("vkAllocateCommandBuffers", nullptr);
  vkBeginCommandBuffer = (PFN_vkBeginCommandBuffer)LoadVk("vkBeginCommandBuffer", nullptr);
  vkEndCommandBuffer = (PFN_vkEndCommandBuffer)LoadVk("vkEndCommandBuffer", nullptr);
  vkQueueSubmit = (PFN_vkQueueSubmit)LoadVk("vkQueueSubmit", nullptr);
  vkGetSwapchainImagesKHR = (PFN_vkGetSwapchainImagesKHR)LoadVk("vkGetSwapchainImagesKHR", nullptr);
  vkCreateImageView = (PFN_vkCreateImageView)LoadVk("vkCreateImageView", nullptr);
  vkCreateFramebuffer = (PFN_vkCreateFramebuffer)LoadVk("vkCreateFramebuffer", nullptr);
  vkCmdBeginRenderPass = (PFN_vkCmdBeginRenderPass)LoadVk("vkCmdBeginRenderPass", nullptr);
  vkCmdEndRenderPass = (PFN_vkCmdEndRenderPass)LoadVk("vkCmdEndRenderPass", nullptr);
  vkCreateFence = (PFN_vkCreateFence)LoadVk("vkCreateFence", nullptr);
  vkWaitForFences = (PFN_vkWaitForFences)LoadVk("vkWaitForFences", nullptr);
  vkResetFences = (PFN_vkResetFences)LoadVk("vkResetFences", nullptr);
}

// ---- ImGui Vulkan 渲染状态 ----
struct RenderState {
  VkRenderPass render_pass = VK_NULL_HANDLE;
  VkCommandPool command_pool = VK_NULL_HANDLE;
  std::vector<VkCommandBuffer> command_buffers;
  std::vector<VkFramebuffer> framebuffers;
  ImGuiContext* ctx = nullptr;
  uint32_t width = 0, height = 0;
  VkFence fence = VK_NULL_HANDLE;
  bool ready = false;
};
RenderState rs;

bool InitImGuiVulkan() {
  if (rs.ready) return true;
  if (!g.device || !g.queue || !g.swapchain || g.image_count == 0 || g.format == VK_FORMAT_UNDEFINED) return false;
  ResolveVk();
  if (!vkCreateRenderPass || !vkCreateCommandPool || !vkAllocateCommandBuffers ||
      !vkGetSwapchainImagesKHR || !vkCreateImageView || !vkCreateFramebuffer) return false;

  rs.ctx = ImGui::CreateContext();
  ImGui::SetCurrentContext(rs.ctx);
  ImGui::StyleColorsDark();

  // 渲染通道：颜色附件 = swapchain 格式，LOAD 保留已画内容
  VkAttachmentDescription color{};
  color.format = g.format;
  color.samples = VK_SAMPLE_COUNT_1_BIT;
  color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  color.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &ref;
  VkRenderPassCreateInfo rp{};
  rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
  rp.attachmentCount = 1; rp.pAttachments = &color;
  rp.subpassCount = 1; rp.pSubpasses = &subpass;
  if (vkCreateRenderPass(g.device, &rp, nullptr, &rs.render_pass) != VK_SUCCESS) {
    LOGE("[Kibo] ESP: 创建渲染通道失败"); return false;
  }

  // 命令池 + 命令缓冲（每张 swapchain 图一个）
  VkCommandPoolCreateInfo cp{};
  cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cp.queueFamilyIndex = 0;
  if (vkCreateCommandPool(g.device, &cp, nullptr, &rs.command_pool) != VK_SUCCESS) {
    LOGE("[Kibo] ESP: 创建命令池失败"); return false;
  }
  // 拿 swapchain 图 + 建 image view + framebuffer（两阶段查询，避免越界）
  uint32_t img_n = 0;
  vkGetSwapchainImagesKHR(g.device, g.swapchain, &img_n, nullptr);
  if (img_n == 0 || img_n > 16) { LOGE("[Kibo] ESP: swapchain 图数量异常=%u", img_n); return false; }
  g.image_count = img_n;
  std::vector<VkImage> images(g.image_count);
  vkGetSwapchainImagesKHR(g.device, g.swapchain, &img_n, images.data());
  rs.command_buffers.resize(g.image_count);
  VkCommandBufferAllocateInfo cb{};
  cb.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cb.commandPool = rs.command_pool;
  cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cb.commandBufferCount = g.image_count;
  if (vkAllocateCommandBuffers(g.device, &cb, rs.command_buffers.data()) != VK_SUCCESS) {
    LOGE("[Kibo] ESP: 分配命令缓冲失败"); return false;
  }
  rs.framebuffers.resize(g.image_count);
  for (uint32_t i = 0; i < g.image_count; ++i) {
    VkImageViewCreateInfo iv{};
    iv.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    iv.image = images[i];
    iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
    iv.format = g.format;
    iv.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(g.device, &iv, nullptr, &view) != VK_SUCCESS) {
      LOGE("[Kibo] ESP: 创建 image view 失败"); return false;
    }
    VkFramebufferCreateInfo fb{};
    fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb.renderPass = rs.render_pass;
    fb.attachmentCount = 1; fb.pAttachments = &view;
    fb.width = rs.width; fb.height = rs.height; fb.layers = 1;
    if (vkCreateFramebuffer(g.device, &fb, nullptr, &rs.framebuffers[i]) != VK_SUCCESS) {
      LOGE("[Kibo] ESP: 创建 framebuffer 失败"); return false;
    }
  }

  ImGui_ImplVulkan_InitInfo init{};
  init.Instance = g.instance;
  init.PhysicalDevice = g.physical;
  init.Device = g.device;
  init.QueueFamily = 0;
  init.Queue = g.queue;
  init.DescriptorPoolSize = 16;
  init.MinImageCount = 2;
  init.ImageCount = g.image_count;
  init.PipelineInfoMain.RenderPass = rs.render_pass;
  init.PipelineInfoMain.Subpass = 0;
  if (!ImGui_ImplVulkan_LoadFunctions(VK_API_VERSION_1_1, LoadVk, nullptr)) {
    LOGE("[Kibo] ESP: 加载 Vulkan 函数失败"); return false;
  }
  if (!ImGui_ImplVulkan_Init(&init)) {
    LOGE("[Kibo] ESP: ImGui Vulkan 初始化失败"); return false;
  }

  VkFenceCreateInfo fi{};
  fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  if (vkCreateFence && vkCreateFence(g.device, &fi, nullptr, &rs.fence) != VK_SUCCESS) {
    LOGE("[Kibo] ESP: 创建 fence 失败"); return false;
  }

  rs.ready = true;
  LOGI("[Kibo] ESP: ImGui Vulkan 就绪（format=%u images=%u）", (unsigned)g.format, g.image_count);
  return true;
}

// ---- ESP：抄 PC CollectEsp(游戏线程) + Draw(渲染线程) ----
struct EspMark { float x, y; unsigned color; };
struct EspDisplay { std::vector<EspMark> marks; uint32_t width, height; };
std::mutex g_display_mu;
EspDisplay g_display;

// 游戏线程：实体遍历 + 投影，写进快照
void CollectEsp() {
  static void* get_camera = Method("Lens.Framework.Managers.CameraManager::get_mainCamera", 0);
  static void* project = Method("UnityEngine.Camera::WorldToScreenPoint", 1);
  static void* get_pw = Method("UnityEngine.Camera::get_pixelWidth", 0);
  static void* get_ph = Method("UnityEngine.Camera::get_pixelHeight", 0);
  static void* get_monsters = Method("Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllMonsters", 0);
  static void* get_items = Method("Lens.Gameplay.Modules.BigWorld.EntityManager::GetAllItems", 0);
  static void* handle_valid = Method("Lens.Gameplay.Modules.BigWorld.EntityHandle::IsValid", 0);
  static void* handle_entity = Method("Lens.Gameplay.Modules.BigWorld.EntityHandle::get_entity", 0);
  static void* data_transform = Method("Lens.Gameplay.Modules.BigWorld.BaseData::get_transform", 0);
  static void* rel_pos = Method("Lens.Gameplay.Modules.BigWorld.RelativeTransform::get_worldPosition", 0);
  static uintptr_t f_data = kibo::features::movement::Field("Lens.Gameplay.Modules.BigWorld.Entity::data");

  EspDisplay frame;
  void* camera = CallR<void*>(get_camera);
  if (!camera) { std::lock_guard<std::mutex> lk(g_display_mu); g_display = {}; return; }
  int sw = CallR<int>(get_pw, camera);
  int sh = CallR<int>(get_ph, camera);
  if (sw <= 0 || sh <= 0) { std::lock_guard<std::mutex> lk(g_display_mu); g_display = {}; return; }
  frame.width = (uint32_t)sw;
  frame.height = (uint32_t)sh;

  for (int li = 0; li < 2; ++li) {
    void* list = li == 0 ? CallR<void*>(get_monsters) : CallR<void*>(get_items);
    if (!list) continue;
    void* items = *reinterpret_cast<void**>(reinterpret_cast<char*>(list) + 0x10);
    int size = items ? *reinterpret_cast<int*>(reinterpret_cast<char*>(list) + 0x18) : 0;
    if (size < 0 || size > 100000) continue;
    for (int i = 0; i < size && (int)frame.marks.size() < 512; ++i) {
      void* handle = *reinterpret_cast<void**>(reinterpret_cast<char*>(items) + 0x18 + (size_t)i * 8);
      if (!handle || !CallR<bool>(handle_valid, handle)) continue;
      void* entity = CallR<void*>(handle_entity, handle);
      if (!entity) continue;
      void* data = kibo::game::ReadPtr(entity, f_data);
      if (!data) continue;
      void* transform = CallR<void*>(data_transform, data);
      if (!transform) continue;
      Vec3 pos = CallR<Vec3>(rel_pos, transform);
      Vec3 screen = CallR<Vec3>(project, camera, pos);
      if (screen.z <= 0 || screen.x < 0 || screen.y < 0 || screen.x > sw || screen.y > sh) continue;
      unsigned col = (li == 0) ? IM_COL32(255,105,105,255) : IM_COL32(100,220,190,255);
      frame.marks.push_back({screen.x, screen.y, col});
    }
  }
  std::lock_guard<std::mutex> lk(g_display_mu);
  g_display = std::move(frame);
}

// 渲染线程：只读快照画框（不碰任何 Unity/托管方法）
void DrawEsp() {
  auto* draw = ImGui::GetBackgroundDrawList();
  EspDisplay frame;
  { std::lock_guard<std::mutex> lk(g_display_mu); frame = g_display; }
  if (frame.width <= 0 || frame.height <= 0) return;
  const ImVec2 size = ImGui::GetIO().DisplaySize;
  if (size.x <= 0 || size.y <= 0) return;
  for (const auto& m : frame.marks) {
    float x = m.x * size.x / (float)frame.width;
    float y = size.y - m.y * size.y / (float)frame.height;  // y 翻转
    draw->AddRect({x - 14, y - 28}, {x + 14, y}, m.color, 0, 0, 2.0f);
    draw->AddLine({size.x * 0.5f, size.y}, {x, y}, m.color, 1.5f);
  }
}

void PresentDraw(void* queue, const void* info) {
  if (!rs.ready) return;
  const VkPresentInfoKHR* pi = (const VkPresentInfoKHR*)info;
  uint32_t idx = (pi && pi->pImageIndices && pi->swapchainCount > 0) ? pi->pImageIndices[0] : 0;
  if (idx >= rs.framebuffers.size()) return;

  ImGui::SetCurrentContext(rs.ctx);
  ImGui::GetIO().DisplaySize = ImVec2((float)rs.width, (float)rs.height);
  ImGui::GetIO().DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
  ImGui_ImplVulkan_NewFrame();
  ImGui::NewFrame();
  DrawEsp();
  ImGui::Render();

  if (rs.fence != VK_NULL_HANDLE && vkWaitForFences && vkResetFences) {
    vkWaitForFences(g.device, 1, &rs.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(g.device, 1, &rs.fence);
  }
  VkCommandBuffer cmd = rs.command_buffers[idx];
  VkCommandBufferBeginInfo b{};
  b.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  if (vkBeginCommandBuffer(cmd, &b) != VK_SUCCESS) return;
  VkRenderPassBeginInfo rpb{};
  rpb.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
  rpb.renderPass = rs.render_pass;
  rpb.framebuffer = rs.framebuffers[idx];
  rpb.renderArea = {{0, 0}, {rs.width, rs.height}};
  vkCmdBeginRenderPass(cmd, &rpb, VK_SUBPASS_CONTENTS_INLINE);
  ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd, VK_NULL_HANDLE);
  vkCmdEndRenderPass(cmd);
  vkEndCommandBuffer(cmd);

  VkSubmitInfo sub{};
  sub.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  sub.commandBufferCount = 1;
  sub.pCommandBuffers = &cmd;
  vkQueueSubmit(g.queue, 1, &sub, rs.fence);
}

}  // namespace

// ---- vkCreateSwapchainKHR 包装 ----
int (*g_original_sc)(void*, void*, void*, void*) = nullptr;
int SwapchainDetour(void* device, void* ci, void* alloc, void* out) {
  int rc = g_original_sc ? g_original_sc(device, ci, alloc, out) : -1;
  if (rc == 0 && ci) {
    auto* p = (const VkSwapchainCreateInfoKHR*)ci;
    g.format = p->imageFormat;
    g.image_count = p->minImageCount;
    rs.width = p->imageExtent.width;
    rs.height = p->imageExtent.height;
    LOGI("[Kibo] ESP: swapchain format=%u images=%u size=%ux%u",
         (unsigned)g.format, g.image_count, rs.width, rs.height);
  }
  return rc;
}
int (*g_ci)(void*, void*, void*) = nullptr;
int CIDetour(void* ci, void* alloc, void* out) {
  int rc = g_ci ? g_ci(ci, alloc, out) : -1;
  if (rc == 0 && out && *(void**)out) {
    g.instance = (VkInstance)*(void**)out;
    LOGI("[Kibo] ESP: 捕获 VkInstance=%p", (void*)g.instance);
  }
  return rc;
}
void* WrapCreateInstance(void* fn) { g_ci = (decltype(g_ci))fn; return (void*)&CIDetour; }

int (*g_cd)(void*, void*, void*, void*) = nullptr;
int CDDetour(void* physical, void* ci, void* alloc, void* out) {
  int rc = g_cd ? g_cd(physical, ci, alloc, out) : -1;
  if (rc == 0 && out && *(void**)out) {
    g.device = (VkDevice)*(void**)out;
    g.physical = (VkPhysicalDevice)physical;
    LOGI("[Kibo] ESP: 捕获 VkDevice=%p Physical=%p", (void*)g.device, physical);
  }
  return rc;
}
void* WrapCreateDevice(void* fn) { g_cd = (decltype(g_cd))fn; return (void*)&CDDetour; }

void* WrapSwapchain(void* fn) {
  g_original_sc = (decltype(g_original_sc))fn;
  return (void*)&SwapchainDetour;
}
void OnCreateSwapchain(uint32_t format, uint32_t image_count) {
  g.format = (VkFormat)format;
  g.image_count = image_count;
}

void OnCreateInstance(void* instance) {
  if (!g.instance && instance) g.instance = (VkInstance)instance;
}
void OnCreateDevice(void* device, void* physical) {
  if (device && physical) { g.device = (VkDevice)device; g.physical = (VkPhysicalDevice)physical; }
}
void OnGdpa(void* device) {
  if (!g.device && device) g.device = (VkDevice)device;
}
void OnPresent(void* queue, const void* info) {
  if (!queue || !info) return;
  g.queue = (VkQueue)queue;
  const VkPresentInfoKHR* pi = (const VkPresentInfoKHR*)info;
  if (pi->swapchainCount > 0 && pi->pSwapchains) g.swapchain = pi->pSwapchains[0];
  if (!rs.ready && !InitImGuiVulkan()) return;
  PresentDraw(queue, info);
}
bool AvailableEsp() { return true; }  // ESP 已实现
void TickCollect() { CollectEsp(); }  // 游戏线程每帧采集

}  // namespace vesp
}  // namespace kibo

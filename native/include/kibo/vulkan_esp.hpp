#pragma once
#include <cstdint>
// Vulkan 游戏进程内 ImGui ESP 绘制（等价 PC 端 hook D3D11 Present + ImGui）。
// 关键：游戏用 Vulkan 后端，不调 eglSwapBuffers，所以 ESP 必须挂在 vkQueuePresentKHR 上。
namespace kibo {
namespace vesp {
bool AvailableEsp();  // ESP 已接入（供 RegisterFeature 上报）
// 从 driver_present 的 hook 回调进来，收集 Vulkan 状态：
void OnCreateInstance(void* instance);          // vkCreateInstance
void OnCreateDevice(void* device, void* physical);  // vkCreateDevice
void OnCreateSwapchain(uint32_t format, uint32_t image_count);  // vkCreateSwapchainKHR
void* WrapSwapchain(void* fn);  // 包 vkCreateSwapchainKHR 抓格式
void* WrapCreateInstance(void* fn);  // 包 vkCreateInstance 抓 instance
void* WrapCreateDevice(void* fn);    // 包 vkCreateDevice 抓 device+physical
void OnGdpa(void* device);                      // vkGetDeviceProcAddr 的 device 参数
void OnPresent(void* queue, const void* info);  // vkQueuePresentKHR（在真 present 之前画 ESP）
void TickCollect();  // 游戏线程每帧采集实体+投影
}  // namespace vesp
}  // namespace kibo

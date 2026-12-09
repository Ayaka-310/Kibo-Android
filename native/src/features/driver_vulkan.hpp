#pragma once
#include <cstdint>
namespace kibo { namespace driver {
bool InstallVulkan();
bool VulkanInstalled();
uint64_t VulkanFrames();
} }

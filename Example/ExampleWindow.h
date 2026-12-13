#pragma once
#include <ZenRHI/Vulkan/VulkanSurface.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <span>

namespace example
{
inline std::span<const char* const> WindowExtensions()
{
    uint32_t           count = 0;
    const char* const* names = SDL_Vulkan_GetInstanceExtensions(&count);
    return {names, count};
}

inline VkResult MakeSurface(VkInstance instance, void* window, VkSurfaceKHR* surface)
{
    return SDL_Vulkan_CreateSurface(static_cast<SDL_Window*>(window), instance, nullptr, surface)
             ? VK_SUCCESS
             : VK_ERROR_INITIALIZATION_FAILED;
}
} // namespace example

#pragma once

#include "rhi/GraphicsLost.h"
#include "vk_mem_alloc.h"

namespace SFE::Render {
	// Told once as the device is found lost, before anything else is done of it (SFE_GPU_TRAIL).
	inline void (*gWhenLost)() = nullptr;
	// The calls that find out the device is lost, each telling so (GraphicsLost.h) and returning what it returned.
	inline VkResult noticed(const VkResult result) {
		if (result == VK_ERROR_DEVICE_LOST) {
			if (gWhenLost && !isGraphicsLost()) {
				gWhenLost();
			}
			graphicsLost();
		}
		return result;
	}
	inline VkResult noticedDeviceWaitIdle(VkDevice device) {
		return noticed(vkDeviceWaitIdle(device));
	}
	inline VkResult noticedWaitForFences(VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout) {
		return noticed(vkWaitForFences(device, count, fences, all, timeout));
	}
	inline VkResult noticedQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
		return noticed(vkQueueSubmit(queue, count, submits, fence));
	}
	inline VkResult noticedQueuePresent(VkQueue queue, const VkPresentInfoKHR* info) {
		return noticed(vkQueuePresentKHR(queue, info));
	}
	inline VkResult noticedAcquireNextImage(VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t* index) {
		return noticed(vkAcquireNextImageKHR(device, swapchain, timeout, semaphore, fence, index));
	}
}

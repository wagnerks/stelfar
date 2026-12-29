#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <vulkan/vulkan.h>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The driver's own allocations of the device's memory (VK_EXT_device_memory_report), as it tells of each: what it keeps
	// for its pipelines, its command pools, its queues, which no count of ours sees. A device made with it calls `told`
	// from any thread, for as long as the device is there.
	class VulkanMemoryReport {
	public:
		VkDeviceDeviceMemoryReportCreateInfoEXT createInfo() {
			VkDeviceDeviceMemoryReportCreateInfoEXT info{ VK_STRUCTURE_TYPE_DEVICE_DEVICE_MEMORY_REPORT_CREATE_INFO_EXT };
			info.pfnUserCallback = &told;
			info.pUserData = this;
			return info;
		}

		// By what they are for, the largest first; what we asked for ourselves (vkAllocateMemory) left out, that being counted.
		std::vector<RenderHardwareInterface::DriverGroup> groups(const VkPhysicalDevice device) const {
			VkPhysicalDeviceMemoryProperties memory{};
			vkGetPhysicalDeviceMemoryProperties(device, &memory);
			std::map<std::pair<VkObjectType, bool>, RenderHardwareInterface::DriverGroup> sums;
			{
				std::lock_guard lock(m_mutex);
				for (const auto& [id, one] : m_held) {
					if (one.type == VK_OBJECT_TYPE_DEVICE_MEMORY) {
						continue;
					}
					const bool host = one.heap >= memory.memoryHeapCount || !(memory.memoryHeaps[one.heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT);
					auto& sum = sums[{ one.type, host }];
					sum.host = host;
					sum.bytes += one.bytes;
					++sum.count;
				}
			}
			std::vector<RenderHardwareInterface::DriverGroup> out;
			{
				std::lock_guard lock(m_mutex);
				out = m_pipelines;
			}
			for (auto& [key, sum] : sums) {
				sum.what = nameOf(key.first);
				out.push_back(std::move(sum));
			}
			std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.bytes > b.bytes; });
			return out;
		}

		// What the driver took as a pipeline was made and tells nothing of: the room for what its shaders keep to themselves, a
		// thread's times all the threads the device has at once. What is past a MiB is kept by the pipeline's name.
		void pipelineMade(const std::string& label, const uint64_t before, const uint64_t after) {
			if (after > before + (uint64_t{ 1 } << 20)) {
				std::lock_guard lock(m_mutex);
				m_pipelines.push_back({ "as made: " + label, false, 1, after - before });
			}
		}

	private:
		struct One {
			VkObjectType type = VK_OBJECT_TYPE_UNKNOWN;
			uint32_t heap = 0;
			uint64_t bytes = 0;
		};

		static VKAPI_ATTR void VKAPI_CALL told(const VkDeviceMemoryReportCallbackDataEXT* what, void* to) {
			auto& self = *static_cast<VulkanMemoryReport*>(to);
			std::lock_guard lock(self.m_mutex);
			if (what->type == VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_ALLOCATE_EXT) {
				self.m_held[what->memoryObjectId] = { what->objectType, what->heapIndex, what->size };
			}
			else if (what->type == VK_DEVICE_MEMORY_REPORT_EVENT_TYPE_FREE_EXT) {
				self.m_held.erase(what->memoryObjectId);
			}
		}

		static std::string nameOf(const VkObjectType type) {
			switch (type) {
			case VK_OBJECT_TYPE_DEVICE: return "device";
			case VK_OBJECT_TYPE_QUEUE: return "queue";
			case VK_OBJECT_TYPE_COMMAND_BUFFER: return "command buffer";
			case VK_OBJECT_TYPE_COMMAND_POOL: return "command pool";
			case VK_OBJECT_TYPE_BUFFER: return "buffer";
			case VK_OBJECT_TYPE_IMAGE: return "image";
			case VK_OBJECT_TYPE_IMAGE_VIEW: return "image view";
			case VK_OBJECT_TYPE_QUERY_POOL: return "query pool";
			case VK_OBJECT_TYPE_SHADER_MODULE: return "shader module";
			case VK_OBJECT_TYPE_PIPELINE: return "pipeline";
			case VK_OBJECT_TYPE_PIPELINE_CACHE: return "pipeline cache";
			case VK_OBJECT_TYPE_PIPELINE_LAYOUT: return "pipeline layout";
			case VK_OBJECT_TYPE_SAMPLER: return "sampler";
			case VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT: return "descriptor set layout";
			case VK_OBJECT_TYPE_DESCRIPTOR_POOL: return "descriptor pool";
			case VK_OBJECT_TYPE_DESCRIPTOR_SET: return "descriptor set";
			case VK_OBJECT_TYPE_SWAPCHAIN_KHR: return "swapchain";
			case VK_OBJECT_TYPE_FENCE: return "fence";
			case VK_OBJECT_TYPE_SEMAPHORE: return "semaphore";
			default: return "object type " + std::to_string(static_cast<int>(type));
			}
		}

		mutable std::mutex m_mutex;
		std::unordered_map<uint64_t, One> m_held;
		std::vector<RenderHardwareInterface::DriverGroup> m_pipelines;
	};
}

#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include <vulkan/vulkan.h>

#include "rhi/Upscale.h"

// DLSS through NVIDIA's NGX under Vulkan, the device's own upscaler of VulkanRHI (upscaler, cmdUpscale): the extensions
// it asks of the instance and the device, NGX set up on the device, and the feature it draws up with, made again as the
// sizes or the way it draws up change. Built in with SFE_DLSS (rhi/CMakeLists.txt, SFE_DLSS_SDK); without, never available.
namespace SFE::Render {
	class VulkanUpscaler {
	public:
		// The instance extensions NGX asks for, added to `extensions` where `has` says the loader has every one; false,
		// none added, where it has not (or the build has no DLSS).
		static bool addInstanceExtensions(std::vector<const char*>& extensions, const std::function<bool(const char*)>& has);
		// The device's: added where `device` has every one; false, none added, where it has not.
		static bool addDeviceExtensions(VkInstance instance, VkPhysicalDevice device, std::vector<const char*>& extensions);

		// NGX on the device, after it is made with both kinds of extensions; whether DLSS can run on it, said once in the
		// log either way. `retire` lets go of a feature once every frame recorded before has finished.
		bool init(VkInstance instance, VkPhysicalDevice physical, VkDevice device, std::function<void(std::function<void()>)> retire);
		// Before the device goes, with it idle.
		void shutdown();
		bool available() const { return mAvailable; }

		// A texture as NGX reads or writes it.
		struct Image {
			VkImage image = VK_NULL_HANDLE;
			VkImageView view = VK_NULL_HANDLE;
			VkFormat format = VK_FORMAT_UNDEFINED;
			VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
			uint32_t width = 0;
			uint32_t height = 0;
		};
		// Records the draw-up into `cmd`, outside a render pass, the inputs readable by compute shaders and the output in
		// VK_IMAGE_LAYOUT_GENERAL; the feature made first where there is none for these sizes. False, said once, where it
		// cannot (no mode of DLSS takes the render's size for the output's, or NGX refused).
		bool evaluate(VkCommandBuffer cmd, VkDevice device, const UpscaleDesc& desc, const Image& color, const Image& depth,
			const Image& motion, const Image& output);

	private:
		bool mAvailable = false;
		std::function<void(std::function<void()>)> mRetire;
		VkDevice mDevice = VK_NULL_HANDLE;
		void* mParams = nullptr;  // NVSDK_NGX_Parameter
		void* mFeature = nullptr; // NVSDK_NGX_Handle
		uint32_t mOutputWidth = 0;
		uint32_t mOutputHeight = 0;
		int mMode = -1;
		uint32_t mModel = 0;
		// The sizes last refused, so a refusal is said once and not asked again each frame.
		uint64_t mRefused = 0;
	};
}

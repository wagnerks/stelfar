#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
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
		static bool addDeviceExtensions(VkPhysicalDevice device, std::vector<const char*>& extensions);

		// NGX is there only while it is used: it holds a couple of hundred MiB of the computer's memory, drawing or not. Started
		// on a device made with both kinds of extensions, on a thread of its own: it checks the signature of every library the
		// driver has for it, 3 to 4 s, which no frame stands still for. Asked every frame it is wanted: nothing where it is
		// started or starting. Whether DLSS can run on the device is said in the log either way, and never tried again where it
		// cannot. `retire` does a thing once every frame recorded before has finished.
		void start(VkInstance instance, VkPhysicalDevice physical, VkDevice device, std::function<void(std::function<void()>)> retire);
		// Let go of, all it held given back, once the frames that drew with it have finished; it may be started again after.
		void stop();
		// Before the device goes, with it idle; a start still under way is waited for.
		void shutdown();
		// Started, DLSS there to draw with.
		bool ready() const { return mState == State::On; }
		// Started once, and DLSS cannot run on this device.
		bool refused() const { return mState == State::Never; }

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
		enum class State : uint8_t { Off, Starting, On, Stopping, Never };
		bool startNow(VkInstance instance, VkPhysicalDevice physical, VkDevice device);
		void stopNow();

		std::jthread mStarting;
		// The device's thread moves it on, but for the start's end, which is the start's own to tell (last of what it writes).
		std::atomic<State> mState = State::Off;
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

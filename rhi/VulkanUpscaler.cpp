#include "rhi/VulkanUpscaler.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iterator>
#include <string>

#include "rhi/RhiLog.h"

#ifdef SFE_DLSS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_vk.h>
#endif

namespace SFE::Render {
#ifdef SFE_DLSS
	namespace {
		// The engine's project id for NGX (a GUID of its own, with the custom engine type): DLSS's development identity.
		// A shipped application asks NVIDIA for an application id of its own.
		constexpr const char* kProjectId = "6c1f3a52-8e4b-4d7a-9f20-35b8d1e7c4a9";
		constexpr const char* kEngineVersion = "1.0";

		// Where NGX may write its own files (its logs): beside the system's temporary files, never under the content.
		const std::wstring& dataPath() {
			static const std::wstring path = [] {
				std::error_code error;
				auto dir = std::filesystem::temp_directory_path(error) / "sfe_ngx";
				std::filesystem::create_directories(dir, error);
				return dir.wstring();
			}();
			return path;
		}

		NVSDK_NGX_FeatureDiscoveryInfo discovery() {
			NVSDK_NGX_FeatureDiscoveryInfo info{};
			info.SDKVersion = NVSDK_NGX_Version_API;
			info.FeatureID = NVSDK_NGX_Feature_SuperSampling;
			info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
			info.Identifier.v.ProjectDesc.ProjectId = kProjectId;
			info.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
			info.Identifier.v.ProjectDesc.EngineVersion = kEngineVersion;
			info.ApplicationDataPath = dataPath().c_str();
			return info;
		}

		// The extension names NGX gave, kept for as long as the instance and the device are made with them (a deque: what is
		// added never moves what is there).
		std::deque<std::string>& keptNames() {
			static std::deque<std::string> names;
			return names;
		}

		// DLSS's ways of drawing up, in the order upscaleModeFor picks among them.
		constexpr NVSDK_NGX_PerfQuality_Value kModes[] = {
			NVSDK_NGX_PerfQuality_Value_UltraPerformance,
			NVSDK_NGX_PerfQuality_Value_MaxPerf,
			NVSDK_NGX_PerfQuality_Value_Balanced,
			NVSDK_NGX_PerfQuality_Value_MaxQuality,
			NVSDK_NGX_PerfQuality_Value_DLAA,
		};
		constexpr const char* kModeNames[] = { "ultra performance", "performance", "balanced", "quality", "DLAA" };
		constexpr size_t kModeCount = sizeof(kModes) / sizeof(kModes[0]);

		// What NGX asks of the device for DLSS, as its GetFeatureDeviceExtensionRequirements names them. Named here, not asked
		// for: the first question to NGX about a device loads and checks its libraries, 3 s the device would wait to be made.
		// Where NGX comes to ask for others (another SDK), it does not start, and sayMissingExtensions names them.
		constexpr const char* kDeviceExtensions[] = {
			VK_NVX_BINARY_IMPORT_EXTENSION_NAME,
			VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME,
			VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
			VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
		};

		// Where DLSS would not start on a device made for it: what NGX asks of the device past kDeviceExtensions, if that is why.
		void sayMissingExtensions(VkInstance instance, VkPhysicalDevice device) {
			const auto info = discovery();
			uint32_t count = 0;
			VkExtensionProperties* wanted = nullptr;
			if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, device, &info, &count, &wanted))) {
				return;
			}
			for (uint32_t i = 0; i < count; ++i) {
				if (std::none_of(std::begin(kDeviceExtensions), std::end(kDeviceExtensions),
						[&](const char* name) { return std::strcmp(name, wanted[i].extensionName) == 0; })) {
					RhiLog::error("VulkanRHI: DLSS asks for %s, which the device was made without (VulkanUpscaler.cpp, kDeviceExtensions)",
						wanted[i].extensionName);
				}
			}
		}
	}

	bool VulkanUpscaler::addInstanceExtensions(std::vector<const char*>& extensions, const std::function<bool(const char*)>& has) {
		const auto info = discovery();
		uint32_t count = 0;
		VkExtensionProperties* wanted = nullptr;
		if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&info, &count, &wanted))) {
			RhiLog::info("VulkanRHI: DLSS's instance extensions could not be had: no DLSS");
			return false;
		}
		for (uint32_t i = 0; i < count; ++i) {
			if (!has(wanted[i].extensionName)) {
				RhiLog::info("VulkanRHI: no %s for DLSS: no DLSS", wanted[i].extensionName);
				return false;
			}
		}
		auto& names = keptNames();
		for (uint32_t i = 0; i < count; ++i) {
			const bool already = std::any_of(extensions.begin(), extensions.end(),
				[&](const char* name) { return std::strcmp(name, wanted[i].extensionName) == 0; });
			if (!already) {
				names.emplace_back(wanted[i].extensionName);
				extensions.push_back(names.back().c_str());
			}
		}
		return true;
	}

	bool VulkanUpscaler::addDeviceExtensions(VkPhysicalDevice device, std::vector<const char*>& extensions) {
		uint32_t available = 0;
		vkEnumerateDeviceExtensionProperties(device, nullptr, &available, nullptr);
		std::vector<VkExtensionProperties> has(available);
		vkEnumerateDeviceExtensionProperties(device, nullptr, &available, has.data());
		for (const char* wanted : kDeviceExtensions) {
			const bool there = std::any_of(has.begin(), has.end(),
				[&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, wanted) == 0; });
			if (!there) {
				RhiLog::info("VulkanRHI: the device has no %s for DLSS: no DLSS", wanted);
				return false;
			}
		}
		for (const char* wanted : kDeviceExtensions) {
			if (std::none_of(extensions.begin(), extensions.end(), [&](const char* name) { return std::strcmp(name, wanted) == 0; })) {
				extensions.push_back(wanted);
			}
		}
		return true;
	}

	void VulkanUpscaler::start(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
		std::function<void(std::function<void()>)> retire) {
		if (mState != State::Off) {
			return;
		}
		mRetire = std::move(retire);
		mDevice = device;
		mState = State::Starting;
		mStarting = std::jthread([this, instance, physical, device] {
			const bool started = startNow(instance, physical, device);
			if (!started) {
				sayMissingExtensions(instance, physical);
			}
			mState = started ? State::On : State::Never;
		});
	}

	void VulkanUpscaler::stop() {
		if (mState == State::Starting) {
			mStarting.join(); // seconds at the most, of a start nobody has asked for since
		}
		if (mState != State::On) {
			return;
		}
		mState = State::Stopping;
		mRetire([this] { stopNow(); });
	}

	void VulkanUpscaler::stopNow() {
		if (mFeature) {
			NVSDK_NGX_VULKAN_ReleaseFeature(static_cast<NVSDK_NGX_Handle*>(mFeature));
			mFeature = nullptr;
		}
		if (mParams) {
			NVSDK_NGX_VULKAN_DestroyParameters(static_cast<NVSDK_NGX_Parameter*>(mParams));
			mParams = nullptr;
		}
		NVSDK_NGX_VULKAN_Shutdown1(mDevice);
		mRefused = 0;
		mState = State::Off;
		RhiLog::info("VulkanRHI: DLSS let go of");
	}

	bool VulkanUpscaler::startNow(VkInstance instance, VkPhysicalDevice physical, VkDevice device) {
		const auto result = NVSDK_NGX_VULKAN_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, kEngineVersion,
			dataPath().c_str(), instance, physical, device, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
		if (NVSDK_NGX_FAILED(result)) {
			RhiLog::info("VulkanRHI: NGX would not start (0x%08x): no DLSS", static_cast<unsigned>(result));
			return false;
		}
		NVSDK_NGX_Parameter* params = nullptr;
		if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&params)) || !params) {
			RhiLog::info("VulkanRHI: NGX gave no parameters: no DLSS");
			NVSDK_NGX_VULKAN_Shutdown1(device);
			return false;
		}
		mParams = params;
		int available = 0;
		int needsDriver = 0;
		NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_Available, &available);
		NVSDK_NGX_Parameter_GetI(params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
		if (!available) {
			RhiLog::info("VulkanRHI: DLSS is not available on this device%s", needsDriver ? " (it needs a newer driver)" : "");
			NVSDK_NGX_VULKAN_DestroyParameters(params);
			mParams = nullptr;
			NVSDK_NGX_VULKAN_Shutdown1(device);
			return false;
		}
		RhiLog::info("VulkanRHI: DLSS available");
		return true;
	}

	void VulkanUpscaler::shutdown() {
		if (mStarting.joinable()) {
			mStarting.join();
		}
		if (mState == State::On || mState == State::Stopping) {
			stopNow();
		}
		mState = State::Off;
	}

	bool VulkanUpscaler::evaluate(VkCommandBuffer cmd, VkDevice device, const UpscaleDesc& desc, const Image& color,
		const Image& depth, const Image& motion, const Image& output) {
		if (!ready() || !mParams) {
			return false;
		}
		auto* params = static_cast<NVSDK_NGX_Parameter*>(mParams);
		const uint64_t sizes = (static_cast<uint64_t>(desc.renderWidth) << 48) | (static_cast<uint64_t>(desc.renderHeight) << 32)
			| (static_cast<uint64_t>(desc.outputWidth) << 16) | desc.outputHeight;

		// The way of drawing up that takes this render for this output: the feature made again for another one.
		UpscaleMode modes[kModeCount]{};
		for (size_t i = 0; i < kModeCount; ++i) {
			float sharpness = 0.f;
			auto& mode = modes[i];
			if (NVSDK_NGX_FAILED(NGX_DLSS_GET_OPTIMAL_SETTINGS(params, desc.outputWidth, desc.outputHeight, kModes[i],
				&mode.bestWidth, &mode.bestHeight, &mode.mostWidth, &mode.mostHeight, &mode.leastWidth, &mode.leastHeight,
				&sharpness))) {
				mode = {};
			}
		}
		const int picked = upscaleModeFor(modes, kModeCount, desc.renderWidth, desc.renderHeight);
		if (picked < 0) {
			if (mRefused != sizes) {
				mRefused = sizes;
				RhiLog::info("VulkanRHI: no way of DLSS takes %ux%u to %ux%u", desc.renderWidth, desc.renderHeight, desc.outputWidth,
					desc.outputHeight);
			}
			return false;
		}
		if (!mFeature || picked != mMode || desc.model != mModel || desc.outputWidth != mOutputWidth
			|| desc.outputHeight != mOutputHeight) {
			if (mFeature) {
				// Let go of once the frames that drew with it have finished.
				auto* old = static_cast<NVSDK_NGX_Handle*>(mFeature);
				mFeature = nullptr;
				mRetire([old] { NVSDK_NGX_VULKAN_ReleaseFeature(old); });
			}
			// The model asked for, whichever way it draws up; 0 leaves each way's own.
			for (const char* way : { NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
				NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality }) {
				NVSDK_NGX_Parameter_SetUI(params, way, desc.model);
			}
			NVSDK_NGX_DLSS_Create_Params create{};
			create.Feature.InWidth = modes[picked].bestWidth;
			create.Feature.InHeight = modes[picked].bestHeight;
			create.Feature.InTargetWidth = desc.outputWidth;
			create.Feature.InTargetHeight = desc.outputHeight;
			create.Feature.InPerfQualityValue = kModes[picked];
			// Linear light, motion at the render's size without the jitter, depth reversed, the exposure its own.
			create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes
				| NVSDK_NGX_DLSS_Feature_Flags_DepthInverted | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;
			NVSDK_NGX_Handle* feature = nullptr;
			const auto result = NGX_VULKAN_CREATE_DLSS_EXT1(device, cmd, 1, 1, &feature, params, &create);
			if (NVSDK_NGX_FAILED(result) || !feature) {
				if (mRefused != sizes) {
					mRefused = sizes;
					RhiLog::error("VulkanRHI: DLSS refused %ux%u in %s (0x%08x)", desc.outputWidth, desc.outputHeight, kModeNames[picked],
						static_cast<unsigned>(result));
				}
				return false;
			}
			mFeature = feature;
			mMode = picked;
			mModel = desc.model;
			mOutputWidth = desc.outputWidth;
			mOutputHeight = desc.outputHeight;
			const auto& made = modes[picked];
			RhiLog::info("VulkanRHI: DLSS %s, model %u, made for %ux%u (takes %ux%u to %ux%u), drawn up to %ux%u", kModeNames[picked],
				desc.model, made.bestWidth, made.bestHeight, made.leastWidth, made.leastHeight, made.mostWidth, made.mostHeight,
				desc.outputWidth, desc.outputHeight);
		}

		const auto resource = [](const Image& image, const bool written) {
			VkImageSubresourceRange range{};
			range.aspectMask = image.aspect;
			range.levelCount = 1;
			range.layerCount = 1;
			return NVSDK_NGX_Create_ImageView_Resource_VK(image.view, image.image, range, image.format, image.width, image.height, written);
		};
		auto colorIn = resource(color, false);
		auto depthIn = resource(depth, false);
		auto motionIn = resource(motion, false);
		auto out = resource(output, true);
		NVSDK_NGX_VK_DLSS_Eval_Params eval{};
		eval.Feature.pInColor = &colorIn;
		eval.Feature.pInOutput = &out;
		eval.pInDepth = &depthIn;
		eval.pInMotionVectors = &motionIn;
		eval.InJitterOffsetX = desc.jitterX;
		eval.InJitterOffsetY = desc.jitterY;
		eval.InRenderSubrectDimensions = { desc.renderWidth, desc.renderHeight };
		eval.InReset = desc.reset ? 1 : 0;
		eval.InMVScaleX = 1.f;
		eval.InMVScaleY = 1.f;
		eval.InFrameTimeDeltaInMsec = desc.frameMs;
		const auto result = NGX_VULKAN_EVALUATE_DLSS_EXT(cmd, static_cast<NVSDK_NGX_Handle*>(mFeature), params, &eval);
		if (NVSDK_NGX_FAILED(result)) {
			if (mRefused != sizes) {
				mRefused = sizes;
				RhiLog::error("VulkanRHI: DLSS failed to draw up (0x%08x)", static_cast<unsigned>(result));
			}
			return false;
		}
		return true;
	}
#else
	bool VulkanUpscaler::addInstanceExtensions(std::vector<const char*>&, const std::function<bool(const char*)>&) { return false; }
	bool VulkanUpscaler::addDeviceExtensions(VkPhysicalDevice, std::vector<const char*>&) { return false; }
	void VulkanUpscaler::start(VkInstance, VkPhysicalDevice, VkDevice, std::function<void(std::function<void()>)>) {}
	void VulkanUpscaler::stop() {}
	void VulkanUpscaler::shutdown() {}
	bool VulkanUpscaler::evaluate(VkCommandBuffer, VkDevice, const UpscaleDesc&, const Image&, const Image&, const Image&, const Image&) {
		return false;
	}
#endif
}

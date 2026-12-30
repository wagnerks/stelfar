#include <cstdlib>
#include <string_view>
#include "rhi/VulkanRHI.h"
#include "rhi/VulkanNoticed.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#define GLFW_INCLUDE_VULKAN
#include <GLFW/glfw3.h>

#include "rhi/RhiLog.h"
#include "rhi/SpirvCompiler.h"
#include "rhi/VulkanRHIVkUtil.h"

namespace SFE::Render {
	namespace {
		struct QueueFamilyIndices {
			uint32_t graphics = UINT32_MAX;
			uint32_t present = UINT32_MAX;
			uint32_t compute = UINT32_MAX; // computes and does not draw; none on many devices

			bool complete() const {
				return graphics != UINT32_MAX && present != UINT32_MAX;
			}
		};

		struct SwapchainSupport {
			VkSurfaceCapabilitiesKHR capabilities{};
			std::vector<VkSurfaceFormatKHR> formats;
			std::vector<VkPresentModeKHR> presentModes;
		};

		// Each message once in the instance's life, by what it has seen (VulkanValidationSeen, its pUserData).
		VKAPI_ATTR VkBool32 VKAPI_CALL debugMessengerCallback(
			VkDebugUtilsMessageSeverityFlagBitsEXT severity,
			VkDebugUtilsMessageTypeFlagsEXT type,
			const VkDebugUtilsMessengerCallbackDataEXT* data,
			void* userData)
		{
			if (!data || !data->pMessage || !userData) {
				return VK_FALSE;
			}
			auto& seen = *static_cast<VulkanValidationSeen*>(userData);
			std::lock_guard lock(seen.mutex);
			if (!seen.ids.insert(data->messageIdNumber).second || seen.ids.size() > 256) {
				return VK_FALSE;
			}
			const bool note = severity < VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT || (type & VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT);
			if (note && ++seen.notes > 24) {
				return VK_FALSE;
			}
			// Said while a pipeline is made: the layers cannot name it yet, its label does.
			const char* making = VulkanVkUtil::pipelineBeingMade();
			if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
				RhiLog::fatal("Vulkan validation: %s%s%s%s", data->pMessage, making ? " (making " : "", making ? making : "", making ? ")" : "");
			}
			else if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
				RhiLog::error("Vulkan validation: %s%s%s%s", data->pMessage, making ? " (making " : "", making ? making : "", making ? ")" : "");
			}
			return VK_FALSE;
		}

		VkDebugUtilsMessengerCreateInfoEXT makeDebugMessengerInfo(VulkanValidationSeen& seen) {
			VkDebugUtilsMessengerCreateInfoEXT info{};
			info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
			info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
				| VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
			info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
				| VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
			info.pfnUserCallback = debugMessengerCallback;
			info.pUserData = &seen;
			return info;
		}

		bool hasInstanceExtension(const char* name) {
			uint32_t count = 0;
			vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
			std::vector<VkExtensionProperties> exts(count);
			vkEnumerateInstanceExtensionProperties(nullptr, &count, exts.data());
			for (const auto& ext : exts) {
				if (std::strcmp(ext.extensionName, name) == 0) {
					return true;
				}
			}
			return false;
		}

		bool hasInstanceLayer(const char* name) {
			uint32_t count = 0;
			vkEnumerateInstanceLayerProperties(&count, nullptr);
			std::vector<VkLayerProperties> layers(count);
			vkEnumerateInstanceLayerProperties(&count, layers.data());
			for (const auto& layer : layers) {
				if (std::strcmp(layer.layerName, name) == 0) {
					return true;
				}
			}
			return false;
		}

		QueueFamilyIndices findQueueFamilies(VkPhysicalDevice device, VkSurfaceKHR surface) {
			QueueFamilyIndices indices;
			uint32_t count = 0;
			vkGetPhysicalDeviceQueueFamilyProperties(device, &count, nullptr);
			std::vector<VkQueueFamilyProperties> families(count);
			vkGetPhysicalDeviceQueueFamilyProperties(device, &count, families.data());

			for (uint32_t i = 0; i < count && indices.compute == UINT32_MAX; ++i) {
				if ((families[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
					indices.compute = i;
				}
			}
			for (uint32_t i = 0; i < count; ++i) {
				if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
					indices.graphics = i;
				}

				VkBool32 presentSupport = VK_FALSE;
				vkGetPhysicalDeviceSurfaceSupportKHR(device, i, surface, &presentSupport);
				if (presentSupport) {
					indices.present = i;
				}

				if (indices.complete()) {
					break;
				}
			}
			return indices;
		}

		SwapchainSupport querySwapchainSupport(VkPhysicalDevice device, VkSurfaceKHR surface) {
			SwapchainSupport details;
			vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device, surface, &details.capabilities);
			uint32_t formatCount = 0;
			vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, nullptr);
			if (formatCount > 0) {
				details.formats.resize(formatCount);
				vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &formatCount, details.formats.data());
			}
			uint32_t presentCount = 0;
			vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentCount, nullptr);
			if (presentCount > 0) {
				details.presentModes.resize(presentCount);
				vkGetPhysicalDeviceSurfacePresentModesKHR(device, surface, &presentCount, details.presentModes.data());
			}
			return details;
		}

		bool checkDeviceExtensionSupport(VkPhysicalDevice device) {
			uint32_t count = 0;
			vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
			std::vector<VkExtensionProperties> available(count);
			vkEnumerateDeviceExtensionProperties(device, nullptr, &count, available.data());
			for (const char* required : { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME }) {
				bool found = false;
				for (const auto& ext : available) {
					if (std::strcmp(ext.extensionName, required) == 0) {
						found = true;
						break;
					}
				}
				if (!found) {
					return false;
				}
			}
			return true;
		}

		bool isDeviceSuitable(VkPhysicalDevice device, VkSurfaceKHR surface) {
			const auto indices = findQueueFamilies(device, surface);
			if (!indices.complete() || !checkDeviceExtensionSupport(device)) {
				return false;
			}
			const auto support = querySwapchainSupport(device, surface);
			return !support.formats.empty() && !support.presentModes.empty();
		}

		VkSurfaceFormatKHR chooseSwapSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& formats) {
			// Match OpenGL default FB (GLFW_SRGB_CAPABLE is off): display-referred UNORM, no extra sRGB encode on present.
			for (const auto& format : formats) {
				if (format.format == VK_FORMAT_B8G8R8A8_UNORM && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
					return format;
				}
			}
			for (const auto& format : formats) {
				if (format.format == VK_FORMAT_B8G8R8A8_UNORM) {
					return format;
				}
			}
			for (const auto& format : formats) {
				if (format.format == VK_FORMAT_B8G8R8A8_SRGB && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
					return format;
				}
			}
			return formats.front();
		}

		VkPresentModeKHR chooseSwapPresentMode(const std::vector<VkPresentModeKHR>& modes) {
			for (const auto mode : modes) {
				if (mode == VK_PRESENT_MODE_IMMEDIATE_KHR) {
					return mode;
				}
			}
			for (const auto mode : modes) {
				if (mode == VK_PRESENT_MODE_MAILBOX_KHR) {
					return mode;
				}
			}
			return VK_PRESENT_MODE_FIFO_KHR;
		}

		// The window's framebuffer as its host reports it (RhiSurface), not asked of GLFW: the device may be used from
		// another thread than the window's, which alone may ask.
		VkExtent2D chooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities, const RhiSurface& surface) {
			if (capabilities.currentExtent.width != std::numeric_limits<uint32_t>::max()) {
				return capabilities.currentExtent;
			}
			VkExtent2D extent{
				static_cast<uint32_t>(std::max(1, surface.backbufferWidth)),
				static_cast<uint32_t>(std::max(1, surface.backbufferHeight))
			};
			extent.width = std::clamp(extent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
			extent.height = std::clamp(extent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
			return extent;
		}
	}

	VulkanRHI::VulkanRHI() = default;

	VulkanRHI::~VulkanRHI() {
		cleanup();
	}

	bool VulkanRHI::init() {
		bindDeviceThread();
		if (m_inited) {
			return true;
		}

		if (const auto surface = hostSurface(); !surface.window && (surface.backbufferWidth <= 0 || surface.backbufferHeight <= 0)) {
			RhiLog::fatal("VulkanRHI::init: no window, and no size to draw at without one");
			return false;
		}

		// Step by step, each on what the ones before made: each says whether it made what it is for, and the start stops at
		// the first that did not, what was made left for cleanup().
		const auto emptyLayout = [this] {
			// The hole expandSetLayouts puts where a desc has no live layout: no bindings, made once for every pipeline.
			VkDescriptorSetLayoutCreateInfo emptyLayoutInfo{};
			emptyLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
			if (vkCreateDescriptorSetLayout(m_device, &emptyLayoutInfo, nullptr, &m_emptySetLayout) != VK_SUCCESS) {
				m_emptySetLayout = VK_NULL_HANDLE;
				RhiLog::fatal("VulkanRHI: failed to create the empty descriptor set layout");
				return false;
			}
			return true;
		};
		const bool made = createInstance() && createSurface() && pickPhysicalDevice() && createDevice() && createAllocator()
			&& createDescriptorPool() && emptyLayout() && createSwapchain() && createImageViews()
			&& createSwapchainRenderPass() && createFramebuffers() && createCommandPool() && createSceneCommandPool()
			&& createSyncObjects() && createSwapchainSyncObjects() && createCommandBuffers() && createBlitPipeline()
			&& createUploadRings() && createTimestampQueries();
		if (!made) {
			return false;
		}

		m_inited = true;
		RhiLog::info("VulkanRHI initialized (full pipeline)");
		return true;
	}

	void VulkanRHI::waitDeviceIdle() {
		// The queue as any submit holds it: vkDeviceWaitIdle waits on every queue of the device, and a thread sending
		// what it made (sendInits) may be submitting meanwhile.
		std::lock_guard lock(m_queueMutex);
		noticedDeviceWaitIdle(m_device);
	}

	void VulkanRHI::waitIdle() {
		drainPosted();
		sendInits();
		if (m_device != VK_NULL_HANDLE) {
			waitDeviceIdle();
		}
	}

	void VulkanRHI::cleanup() {
		if (!m_inited && m_instance == VK_NULL_HANDLE) {
			return;
		}
		// A start that stopped before the device was made: only what is the instance's to let go of.
		if (m_device == VK_NULL_HANDLE) {
			destroyInstance();
			return;
		}

		// What other threads asked of the device's done, and the contents still pending sent, before the device is let go of.
		drainPosted();
		sendInits();
		if (m_device != VK_NULL_HANDLE) {
			waitDeviceIdle();
		}

		m_buffers.forEachLive([this](const uint32_t id, VkBufferResource& buffer) { destroyBufferInternal(buffer, id); });
		m_buffers.clear();
		// The device is idle: nothing binds them any more. The other kinds first, before the pools their sets came from
		// go and the images under their framebuffers.
		for (auto& retired : m_retiredObjects) {
			retired.destroy();
		}
		m_retiredObjects.clear();
		// After the features it let go of (retired above), before the device.
		m_upscaler.shutdown();
		for (const auto& retired : m_retiredBuffers) {
			vmaDestroyBuffer(m_allocator, retired.buffer, retired.allocation);
		}
		for (auto& retired : m_retiredTextures) {
			destroyTextureInternal(retired.texture);
		}
		m_retiredTextures.clear();
		m_retiredBuffers.clear();
		m_transientBuffer = {};
		m_transientRegion = 0;
		for (auto& overflow : m_transientOverflow) {
			overflow.clear();
		}

		m_textures.forEachLive([this](uint32_t, VkTextureResource& texture) { destroyTextureInternal(texture); });
		m_textures.clear();

		m_samplers.forEachLive([this](uint32_t, const VkSamplerResource& sampler) {
			if (sampler.sampler != VK_NULL_HANDLE) {
				vkDestroySampler(m_device, sampler.sampler, nullptr);
			}
		});
		m_samplers.clear();

		m_descriptorSetLayouts.forEachLive([this](uint32_t, const VkDescriptorSetLayoutResource& layout) {
			if (layout.layout != VK_NULL_HANDLE) {
				vkDestroyDescriptorSetLayout(m_device, layout.layout, nullptr);
			}
		});
		m_descriptorSetLayouts.clear();
		if (m_emptySetLayout != VK_NULL_HANDLE) {
			vkDestroyDescriptorSetLayout(m_device, m_emptySetLayout, nullptr);
			m_emptySetLayout = VK_NULL_HANDLE;
		}
		m_descriptorSets.clear();
		m_commandLists.clear();

		m_shaders.forEachLive([this](uint32_t, const VkShaderModuleResource& shader) {
			if (shader.module != VK_NULL_HANDLE) {
				vkDestroyShaderModule(m_device, shader.module, nullptr);
			}
		});
		m_shaders.clear();
		m_shaderByName.clear();

		m_pipelines.forEachLive([this](uint32_t, const VkGraphicsPipelineResource& pipeline) {
			if (pipeline.pipeline != VK_NULL_HANDLE) vkDestroyPipeline(m_device, pipeline.pipeline, nullptr);
			if (pipeline.layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(m_device, pipeline.layout, nullptr);
		});
		m_pipelines.clear();

		m_renderPasses.forEachLive([this](uint32_t, const VkRenderPassResource& pass) {
			if (pass.renderPass != VK_NULL_HANDLE) {
				vkDestroyRenderPass(m_device, pass.renderPass, nullptr);
			}
			if (pass.keepsRest != VK_NULL_HANDLE) {
				vkDestroyRenderPass(m_device, pass.keepsRest, nullptr);
			}
		});
		m_renderPasses.clear();

		m_framebuffers.forEachLive([this](uint32_t, VkFramebufferResource& fb) {
			if (fb.framebuffer != VK_NULL_HANDLE) {
				vkDestroyFramebuffer(m_device, fb.framebuffer, nullptr);
			}
			// destroyFramebuffer frees these; this sweep used not to, so every framebuffer still alive
			// at shutdown leaked one image view per pinned attachment layer and vkDestroyDevice named
			// each of them.
			for (VkImageView view : fb.ownedViews) {
				vkDestroyImageView(m_device, view, nullptr);
			}
			fb.ownedViews.clear();
		});
		m_framebuffers.clear();

		destroyBlitPipeline();
		destroyUploadRings();
		destroyPassCounts();
		destroyTimestampQueries();

		destroyImmediates();
		if (m_sceneCommandPool != VK_NULL_HANDLE) {
			vkDestroyCommandPool(m_device, m_sceneCommandPool, nullptr);
			m_sceneCommandPool = VK_NULL_HANDLE;
		}
		destroyPartPools();
		m_sceneCmds[0] = VK_NULL_HANDLE;
		m_sceneCmds[1] = VK_NULL_HANDLE;
		m_lateUploadCmds[0] = VK_NULL_HANDLE;
		m_lateUploadCmds[1] = VK_NULL_HANDLE;

		destroyDescriptorPool();
		// Freed with their pools.
		for (auto& retired : m_retiredSets) {
			retired.clear();
		}

		// The presents asked for done with their semaphores and images before those and the swapchain go.
		waitPresents();
		destroySwapchainSyncObjects();
		cleanupSwapchain();

		for (const VkFence fence : m_presentFences) {
			vkDestroyFence(m_device, fence, nullptr);
		}
		m_presentFences.clear();
		m_presentFencePending.clear();
		for (size_t i = 0; i < m_inFlightFences.size(); ++i) {
			if (m_inFlightFences[i] != VK_NULL_HANDLE) {
				vkDestroyFence(m_device, m_inFlightFences[i], nullptr);
			}
			if (i < m_imageAvailableSemaphores.size() && m_imageAvailableSemaphores[i] != VK_NULL_HANDLE) {
				vkDestroySemaphore(m_device, m_imageAvailableSemaphores[i], nullptr);
			}
		}
		m_inFlightFences.clear();
		m_imageAvailableSemaphores.clear();
		if (m_stretchTimeline != VK_NULL_HANDLE) {
			vkDestroySemaphore(m_device, m_stretchTimeline, nullptr);
			m_stretchTimeline = VK_NULL_HANDLE;
		}
		m_computeQueue = VK_NULL_HANDLE;

		if (m_commandPool != VK_NULL_HANDLE) {
			vkDestroyCommandPool(m_device, m_commandPool, nullptr);
			m_commandPool = VK_NULL_HANDLE;
		}

		destroyAllocator();

		if (m_device != VK_NULL_HANDLE) {
			vkDestroyDevice(m_device, nullptr);
			m_device = VK_NULL_HANDLE;
			m_memoryReport.reset();
		}

		destroyInstance();
	}

	void VulkanRHI::destroyInstance() {
		if (m_surface != VK_NULL_HANDLE) {
			vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
			m_surface = VK_NULL_HANDLE;
		}
		if (m_debugMessenger != VK_NULL_HANDLE) {
			if (const auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
					vkGetInstanceProcAddr(m_instance, "vkDestroyDebugUtilsMessengerEXT"))) {
				destroy(m_instance, m_debugMessenger, nullptr);
			}
			m_debugMessenger = VK_NULL_HANDLE;
		}
		if (m_instance != VK_NULL_HANDLE) {
			vkDestroyInstance(m_instance, nullptr);
			m_instance = VK_NULL_HANDLE;
		}
		m_physicalDevice = VK_NULL_HANDLE;
		m_inited = false;
	}

	bool VulkanRHI::createInstance() {
#ifdef _WIN32
		// Linked to be loaded by the first call of it (rhi/CMakeLists.txt), which would crash without it.
		if (!LoadLibraryW(L"vulkan-1.dll")) {
			RhiLog::fatal("VulkanRHI: no Vulkan on this computer (vulkan-1.dll, which comes with the graphics card's driver)");
			return false;
		}
#endif
#ifdef __linux__
		// Mesa's Intel driver has the GPU write the draws of an indirect list: a short one's into the command buffer itself, a
		// long one's into a ring. By the first way a UHD 630 (Mesa 25.2.8) is lost in a scene's first frames, every time; the
		// same lists by the ring, or one draw after another, are drawn. So all of them go by the ring, the quicker of the two.
		// An option of the driver is a variable of its name, read as the instance is made; other drivers have none such, and
		// one set outside stays.
		setenv("generated_indirect_ring_threshold", "1", 0);
#endif
		VkApplicationInfo appInfo{};
		appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
		appInfo.pApplicationName = "Stelfar";
		appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
		appInfo.pEngineName = "Stelfar";
		appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
		appInfo.apiVersion = VK_API_VERSION_1_2;

		// The window's surface, or with no window (a machine with no display) one that is shown nowhere: the frames go to
		// a swapchain all the same, so nothing else here knows of it.
		std::vector<const char*> extensions;
		if (hostSurface().window) {
			uint32_t count = 0;
			const char** ofWindow = glfwGetRequiredInstanceExtensions(&count);
			extensions.assign(ofWindow, ofWindow + count);
		}
		else if (hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME)) {
			extensions = { VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
		}
		else {
			RhiLog::fatal("VulkanRHI: no window, and no VK_EXT_headless_surface to draw without one");
			return false;
		}
		const bool debugUtils = hasInstanceExtension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
		bool alreadyHasDebugUtils = false;
		for (const char* ext : extensions) {
			if (std::strcmp(ext, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) {
				alreadyHasDebugUtils = true;
				break;
			}
		}
		if (debugUtils && !alreadyHasDebugUtils) {
			extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
		}
		const auto addOnce = [&extensions](const char* name) {
			if (std::none_of(extensions.begin(), extensions.end(), [name](const char* ext) { return std::strcmp(ext, name) == 0; })) {
				extensions.push_back(name);
			}
		};
		// Present fences (VK_KHR / VK_EXT_swapchain_maintenance1, at the device) need the surface's maintenance of the same
		// name here, both over VK_KHR_get_surface_capabilities2: each the loader has.
		if (hasInstanceExtension(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
			m_surfaceMaintenanceKhr = hasInstanceExtension(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
			m_surfaceMaintenanceExt = hasInstanceExtension(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
			if (m_surfaceMaintenanceKhr || m_surfaceMaintenanceExt) {
				addOnce(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
			}
			if (m_surfaceMaintenanceKhr) {
				addOnce(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
			}
			if (m_surfaceMaintenanceExt) {
				addOnce(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
			}
		}

		// The validation layer only when asked for (STELFAR_VALIDATION=1): on wherever the SDK is installed, it made the
		// main thread several times slower.
		const bool useValidation = debugUtils && std::getenv("STELFAR_VALIDATION") && hasInstanceLayer("VK_LAYER_KHRONOS_validation");
		const char* layers[] = { "VK_LAYER_KHRONOS_validation" };
		auto debugInfo = makeDebugMessengerInfo(m_validationSeen);
		// What DLSS asks of the instance, where the loader has it all (SFE_DISABLE_DLSS=1: never).
		m_upscalerInstance = !std::getenv("SFE_DISABLE_DLSS")
			&& VulkanUpscaler::addInstanceExtensions(extensions, [](const char* name) { return hasInstanceExtension(name); });

		VkInstanceCreateInfo createInfo{};
		createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
		createInfo.pApplicationInfo = &appInfo;
		createInfo.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
		createInfo.ppEnabledExtensionNames = extensions.data();
		if (useValidation) {
			createInfo.enabledLayerCount = 1;
			createInfo.ppEnabledLayerNames = layers;
			createInfo.pNext = &debugInfo;
		}

		if (vkCreateInstance(&createInfo, nullptr, &m_instance) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateInstance failed");
			return false;
		}
		if (useValidation) {
			setupDebugMessenger();
		}
		return true;
	}

	void VulkanRHI::setupDebugMessenger() {
		const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
			vkGetInstanceProcAddr(m_instance, "vkCreateDebugUtilsMessengerEXT"));
		if (!create) {
			return;
		}
		auto info = makeDebugMessengerInfo(m_validationSeen);
		if (create(m_instance, &info, nullptr, &m_debugMessenger) != VK_SUCCESS) {
			m_debugMessenger = VK_NULL_HANDLE;
			RhiLog::error("VulkanRHI: debug messenger create failed");
		}
	}

	bool VulkanRHI::createSurface() {
		auto* glfwWindow = hostSurface().window;
		if (!glfwWindow) {
			const auto create = reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(vkGetInstanceProcAddr(m_instance, "vkCreateHeadlessSurfaceEXT"));
			VkHeadlessSurfaceCreateInfoEXT info{ VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT };
			if (!create || create(m_instance, &info, nullptr, &m_surface) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkCreateHeadlessSurfaceEXT failed");
				return false;
			}
			return true;
		}
		if (glfwCreateWindowSurface(m_instance, glfwWindow, nullptr, &m_surface) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: glfwCreateWindowSurface failed");
			return false;
		}
		return true;
	}

	bool VulkanRHI::pickPhysicalDevice() {
		uint32_t deviceCount = 0;
		vkEnumeratePhysicalDevices(m_instance, &deviceCount, nullptr);
		if (deviceCount == 0) {
			RhiLog::fatal("VulkanRHI: no Vulkan-capable GPU found");
			return false;
		}

		std::vector<VkPhysicalDevice> devices(deviceCount);
		vkEnumeratePhysicalDevices(m_instance, &deviceCount, devices.data());

		// Prefer a discrete GPU. Enumeration lists the integrated one first on hybrid laptops, which ran Vulkan
		// on the iGPU while OpenGL, steered by NvOptimusEnablement, ran on the discrete card. SFE_GPU=integrated
		// prefers the integrated one instead, to see how the game runs on a machine without a discrete card.
		const char* wanted = std::getenv("SFE_GPU");
		const bool preferIntegrated = wanted && std::string_view(wanted) == "integrated";
		int bestScore = -1;
		for (const auto device : devices) {
			if (!isDeviceSuitable(device, m_surface)) {
				continue;
			}
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(device, &props);
			const int discrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 1 : 0;
			const int integrated = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
			const int score = preferIntegrated ? integrated * 2 + discrete : discrete * 2 + integrated;
			if (score > bestScore) {
				bestScore = score;
				m_physicalDevice = device;
			}
		}

		if (m_physicalDevice == VK_NULL_HANDLE) {
			RhiLog::fatal("VulkanRHI: no suitable Vulkan GPU found");
			return false;
		}

		VkPhysicalDeviceProperties picked{};
		vkGetPhysicalDeviceProperties(m_physicalDevice, &picked);
		m_deviceName = picked.deviceName;
		return true;
	}

	bool VulkanRHI::createDevice() {
		const auto indices = findQueueFamilies(m_physicalDevice, m_surface);
		m_graphicsQueueFamily = indices.graphics;
		m_presentQueueFamily = indices.present;

		VkPhysicalDeviceVulkan12Features timeline{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
		VkPhysicalDeviceFeatures2 timelineQuery{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
		timelineQuery.pNext = &timeline;
		vkGetPhysicalDeviceFeatures2(m_physicalDevice, &timelineQuery);
		const bool computeQueue = indices.compute != UINT32_MAX && timeline.timelineSemaphore && !computeQueueRefused();

		std::set<uint32_t> uniqueFamilies{ indices.graphics, indices.present };
		if (computeQueue) {
			uniqueFamilies.insert(indices.compute);
		}
		std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
		const float queuePriority = 1.f;
		for (const uint32_t family : uniqueFamilies) {
			VkDeviceQueueCreateInfo queueInfo{};
			queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
			queueInfo.queueFamilyIndex = family;
			queueInfo.queueCount = 1;
			queueInfo.pQueuePriorities = &queuePriority;
			queueCreateInfos.push_back(queueInfo);
		}

		VkPhysicalDeviceFeatures supportedFeatures{};
		vkGetPhysicalDeviceFeatures(m_physicalDevice, &supportedFeatures);

		VkPhysicalDeviceFeatures deviceFeatures{};
		if (supportedFeatures.samplerAnisotropy) {
			deviceFeatures.samplerAnisotropy = VK_TRUE;
			m_samplerAnisotropy = true;
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
			// A sampler asking for more than the device allows is invalid, so a caller can ask for 16 without
			// knowing what it runs on. OpenGL clamps to GL_MAX_TEXTURE_MAX_ANISOTROPY the same way.
			m_maxAnisotropy = props.limits.maxSamplerAnisotropy;
		}
		if (supportedFeatures.geometryShader) {
			deviceFeatures.geometryShader = VK_TRUE;
		}
		if (supportedFeatures.tessellationShader) {
			deviceFeatures.tessellationShader = VK_TRUE;
		}
		if (supportedFeatures.fillModeNonSolid) {
			deviceFeatures.fillModeNonSolid = VK_TRUE;
			m_fillModeNonSolid = true;
		}
		if (supportedFeatures.depthBiasClamp) {
			deviceFeatures.depthBiasClamp = VK_TRUE;
			m_depthBiasClamp = true;
		}
		if (supportedFeatures.multiDrawIndirect) {
			deviceFeatures.multiDrawIndirect = VK_TRUE;
		}
		if (supportedFeatures.pipelineStatisticsQuery) {
			deviceFeatures.pipelineStatisticsQuery = VK_TRUE;
			m_pipelineStatistics = true;
		}
		// A non-zero firstInstance inside an indirect record needs this; the direct vkCmdDraw path
		// does not. Without it the drivers that honour it anyway do so as undefined behaviour, and
		// the ones that do not draw the wrong instances with no diagnostic outside validation.
		if (supportedFeatures.drawIndirectFirstInstance) {
			deviceFeatures.drawIndirectFirstInstance = VK_TRUE;
		}
		// A fragment shader that writes a storage buffer or image: none of the engine's own does since bloom_extract went
		// to a compute shader (bloom_extract.cs), an application's may.
		if (supportedFeatures.fragmentStoresAndAtomics) {
			deviceFeatures.fragmentStoresAndAtomics = VK_TRUE;
		}

		VkPhysicalDeviceDepthClipControlFeaturesEXT depthClipControl{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT
		};
		// The 1.2 aggregate rather than the individual promoted structs: samplerMirrorClampToEdge lives in it, which AddressMode::MirrorClampToEdge requires and which
		// was previously used without being enabled. Chaining both the aggregate and a struct it
		// promotes is illegal, so it has to be one or the other.
		VkPhysicalDeviceVulkan12Features supported12{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
		};
		supported12.pNext = &depthClipControl;
		VkPhysicalDeviceVulkan11Features supported11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
		supported11.pNext = &supported12;
		VkPhysicalDeviceFeatures2 features2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
		features2.pNext = &supported11;
		vkGetPhysicalDeviceFeatures2(m_physicalDevice, &features2);

		if (!depthClipControl.depthClipControl) {
			RhiLog::fatal("VulkanRHI: VK_EXT_depth_clip_control required so shaders keep OpenGL clip Z [-1, 1]");
			return false;
		}
		// GPU-driven rendering: compute writes the draw count, shaders read gl_DrawID / gl_BaseInstance.
		// Glass picks its albedo out of a sampler array by an index that is constant within each draw. A point light's
		// shadow faces pick their layer in the vertex shader.
		if (!supported12.drawIndirectCount || !supported12.shaderOutputLayer || !supported11.shaderDrawParameters
			|| !supportedFeatures.multiDrawIndirect || !supportedFeatures.drawIndirectFirstInstance
			|| !supportedFeatures.shaderSampledImageArrayDynamicIndexing || !supportedFeatures.textureCompressionBC) {
			RhiLog::fatal("VulkanRHI: drawIndirectCount, shaderOutputLayer, shaderDrawParameters, multiDrawIndirect, drawIndirectFirstInstance, shaderSampledImageArrayDynamicIndexing and textureCompressionBC are required");
			return false;
		}
		deviceFeatures.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
		// Compute shaders writing textures (TextureUsage::Storage) in the formats past the few every device has (r8ui,
		// rg16f...), and reading and writing them without the format named where a shader leaves it out.
		deviceFeatures.shaderStorageImageExtendedFormats = supportedFeatures.shaderStorageImageExtendedFormats;
		deviceFeatures.shaderStorageImageWriteWithoutFormat = supportedFeatures.shaderStorageImageWriteWithoutFormat;
		deviceFeatures.shaderStorageImageReadWithoutFormat = supportedFeatures.shaderStorageImageReadWithoutFormat;
		// The textures read from files are BC7 and BC4 (TextureHandler).
		deviceFeatures.textureCompressionBC = VK_TRUE;

		std::vector<const char*> deviceExtensions = {
			VK_KHR_SWAPCHAIN_EXTENSION_NAME,
			VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME
		};
		// What the device has, asked once.
		std::vector<VkExtensionProperties> availableExtensions;
		{
			uint32_t count = 0;
			vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &count, nullptr);
			availableExtensions.resize(count);
			vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &count, availableExtensions.data());
		}
		const auto hasDeviceExtension = [&availableExtensions](const char* name) {
			return std::any_of(availableExtensions.begin(), availableExtensions.end(),
				[name](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
		};
		// The driver's numbers for each pipeline (VulkanVkUtil::pipelineStatisticsStart): only when SFE_PIPELINE_STATS names a
		// file to write them to, and the device has them.
		const char* statisticsFile = std::getenv("SFE_PIPELINE_STATS");
		VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR executableInfo{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR
		};
		if (statisticsFile && *statisticsFile) {
			if (hasDeviceExtension(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) {
				VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
				query.pNext = &executableInfo;
				vkGetPhysicalDeviceFeatures2(m_physicalDevice, &query);
			}
			if (executableInfo.pipelineExecutableInfo == VK_TRUE) {
				deviceExtensions.push_back(VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
			}
			else {
				RhiLog::warning("VulkanRHI: SFE_PIPELINE_STATS is set, but the device gives no pipeline statistics");
				statisticsFile = nullptr;
			}
		}
		else {
			statisticsFile = nullptr;
		}
		// Coarse shading (RenderPassDesc::shadingRate, GraphicsPipelineDesc::coarseShading): the pipeline's rate and the pass's
		// rate image, both or neither; the image's texel 16 pixels a side where the device takes that, else its smallest.
		// SFE_NO_SHADING_RATE=1 leaves it off: the passes then draw as on a device without it.
		VkPhysicalDeviceFragmentShadingRateFeaturesKHR rateEnabled{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR };
		{
			const bool has = hasDeviceExtension(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
			VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR };
			VkPhysicalDeviceFragmentShadingRatePropertiesKHR props{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR };
			if (has) {
				VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
				query.pNext = &rate;
				vkGetPhysicalDeviceFeatures2(m_physicalDevice, &query);
				VkPhysicalDeviceProperties2 queryProps{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
				queryProps.pNext = &props;
				vkGetPhysicalDeviceProperties2(m_physicalDevice, &queryProps);
			}
			const auto& least = props.minFragmentShadingRateAttachmentTexelSize;
			const auto& most = props.maxFragmentShadingRateAttachmentTexelSize;
			if (!std::getenv("SFE_NO_SHADING_RATE") && rate.pipelineFragmentShadingRate && rate.attachmentFragmentShadingRate && least.width == least.height
				&& props.maxFragmentSize.width >= 2 && props.maxFragmentSize.height >= 2) {
				deviceExtensions.push_back(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
				rateEnabled.pipelineFragmentShadingRate = VK_TRUE;
				rateEnabled.attachmentFragmentShadingRate = VK_TRUE;
				m_shadingRateTexel = least.width <= 16 && most.width >= 16 && most.height >= 16 ? 16u : least.width;
			}
		}
		// The GPU's clock read in a shader (GL_ARB_shader_clock's clock2x32ARB): what the pixel cost view times by
		// (Render::PixelCost). Enabled where the device has it; nothing reads it otherwise.
		VkPhysicalDeviceShaderClockFeaturesKHR clockEnabled{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR };
		{
			const bool has = hasDeviceExtension(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
			VkPhysicalDeviceShaderClockFeaturesKHR clock{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CLOCK_FEATURES_KHR };
			if (has) {
				VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
				query.pNext = &clock;
				vkGetPhysicalDeviceFeatures2(m_physicalDevice, &query);
			}
			if (clock.shaderSubgroupClock && deviceFeatures.fragmentStoresAndAtomics) {
				deviceExtensions.push_back(VK_KHR_SHADER_CLOCK_EXTENSION_NAME);
				clockEnabled.shaderSubgroupClock = VK_TRUE;
				m_shaderClock = true;
			}
		}
		// Present fences (submitAndPresent, waitPresents): the swapchain's maintenance, KHR's where the instance has the
		// surface's, else EXT's (the same structures under two names).
		VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR maintenanceEnabled{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR };
		{
			const char* name = m_surfaceMaintenanceKhr && hasDeviceExtension(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)
				? VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME
				: m_surfaceMaintenanceExt && hasDeviceExtension(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)
				? VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME : nullptr;
			VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR maintenance{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR };
			if (name) {
				VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
				query.pNext = &maintenance;
				vkGetPhysicalDeviceFeatures2(m_physicalDevice, &query);
			}
			if (maintenance.swapchainMaintenance1) {
				deviceExtensions.push_back(name);
				maintenanceEnabled.swapchainMaintenance1 = VK_TRUE;
				m_hasPresentFences = true;
				RhiLog::info("VulkanRHI: present fences by %s", name);
			}
			else {
				RhiLog::info("VulkanRHI: no present fences (swapchain maintenance): a swapchain is let go of once the present queue is idle");
			}
		}
		m_memoryBudget = hasDeviceExtension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
		if (m_memoryBudget) {
			deviceExtensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
		}
		// The driver's own allocations told of, in an application started to be looked at (core/AllocationTrace.h).
		VkPhysicalDeviceDeviceMemoryReportFeaturesEXT reportEnabled{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_MEMORY_REPORT_FEATURES_EXT };
		if (const char* trace = std::getenv("SFE_ALLOCATION_TRACE"); trace && trace[0] == '1' && hasDeviceExtension(VK_EXT_DEVICE_MEMORY_REPORT_EXTENSION_NAME)) {
			VkPhysicalDeviceFeatures2 query{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
			query.pNext = &reportEnabled;
			vkGetPhysicalDeviceFeatures2(m_physicalDevice, &query);
			if (reportEnabled.deviceMemoryReport) {
				deviceExtensions.push_back(VK_EXT_DEVICE_MEMORY_REPORT_EXTENSION_NAME);
				m_memoryReport = std::make_unique<VulkanMemoryReport>();
			}
		}
		// What DLSS asks of the device, where it has it all.
		m_upscalerDevice = m_upscalerInstance && VulkanUpscaler::addDeviceExtensions(m_physicalDevice, deviceExtensions);
		VkDeviceCreateInfo createInfo{};
		createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
		createInfo.queueCreateInfoCount = static_cast<uint32_t>(queueCreateInfos.size());
		createInfo.pQueueCreateInfos = queueCreateInfos.data();
		createInfo.pEnabledFeatures = &deviceFeatures;
		createInfo.enabledExtensionCount = static_cast<uint32_t>(deviceExtensions.size());
		createInfo.ppEnabledExtensionNames = deviceExtensions.data();

		depthClipControl.depthClipControl = VK_TRUE;
		depthClipControl.pNext = nullptr;
		m_negativeOneToOneDepth = true;
		// Only the bits the device reported: asking for an unsupported feature fails device creation.
		VkPhysicalDeviceVulkan12Features enabled12{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
		};
		enabled12.pNext = &depthClipControl;
		enabled12.samplerMirrorClampToEdge = supported12.samplerMirrorClampToEdge;
		enabled12.drawIndirectCount = VK_TRUE;
		enabled12.shaderOutputLayer = VK_TRUE;
		enabled12.timelineSemaphore = computeQueue ? VK_TRUE : VK_FALSE;
		// NGX reads its own buffers by their addresses.
		enabled12.bufferDeviceAddress = m_upscalerDevice ? supported12.bufferDeviceAddress : VK_FALSE;
		VkPhysicalDeviceVulkan11Features enabled11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
		enabled11.shaderDrawParameters = VK_TRUE;
		enabled11.pNext = &enabled12;
		createInfo.pNext = &enabled11;
		if (statisticsFile) {
			executableInfo.pNext = nullptr;
			depthClipControl.pNext = &executableInfo;
		}
		if (rateEnabled.pipelineFragmentShadingRate) {
			rateEnabled.pNext = const_cast<void*>(createInfo.pNext);
			createInfo.pNext = &rateEnabled;
		}
		if (clockEnabled.shaderSubgroupClock) {
			clockEnabled.pNext = const_cast<void*>(createInfo.pNext);
			createInfo.pNext = &clockEnabled;
		}
		if (maintenanceEnabled.swapchainMaintenance1) {
			maintenanceEnabled.pNext = const_cast<void*>(createInfo.pNext);
			createInfo.pNext = &maintenanceEnabled;
		}

		VkDeviceDeviceMemoryReportCreateInfoEXT reportTo{};
		if (m_memoryReport) {
			reportEnabled.pNext = const_cast<void*>(createInfo.pNext);
			reportTo = m_memoryReport->createInfo();
			reportTo.pNext = &reportEnabled;
			createInfo.pNext = &reportTo;
		}

		if (vkCreateDevice(m_physicalDevice, &createInfo, nullptr, &m_device) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateDevice failed");
			return false;
		}
		VulkanVkUtil::pipelineStatisticsStart(m_device, statisticsFile);

		vkGetDeviceQueue(m_device, indices.graphics, 0, &m_graphicsQueue);
		vkGetDeviceQueue(m_device, indices.present, 0, &m_presentQueue);
		if (computeQueue) {
			vkGetDeviceQueue(m_device, indices.compute, 0, &m_computeQueue);
			m_computeQueueFamily = indices.compute;
			m_sharedFamilies = { indices.graphics, indices.compute };
		}
		RhiLog::info("VulkanRHI: %s", computeQueue ? "a compute queue beside the drawing's" : "no compute queue of its own: all work on the drawing's");
		return true;
	}

	bool VulkanRHI::createAllocator() {
		VmaVulkanFunctions fns{};
		fns.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
		fns.vkGetDeviceProcAddr = vkGetDeviceProcAddr;

		VmaAllocatorCreateInfo info{};
		info.physicalDevice = m_physicalDevice;
		info.device = m_device;
		info.instance = m_instance;
		info.vulkanApiVersion = VK_API_VERSION_1_2;
		info.pVulkanFunctions = &fns;
		// What the small resources share, taken from the driver at a time (the large have allocations of their own,
		// allocationOfItsOwn): VMA's own size for a card like today's is 256 MiB.
		info.preferredLargeHeapBlockSize = VkDeviceSize{ 64 } << 20;
		if (vmaCreateAllocator(&info, &m_allocator) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vmaCreateAllocator failed");
			return false;
		}
		// Chunks of staging memory, mapped for good, made and let go of from any thread (VMA is).
		m_offThreadUploads = std::make_unique<UploadArena>(4u << 20,
			[this](const size_t size, UploadArena::Chunk& out) {
				VkBufferCreateInfo bufferInfo{};
				bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
				bufferInfo.size = (std::max)(size, size_t{ 16 });
				bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
				bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				VmaAllocationCreateInfo allocInfo{};
				allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
				allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
				VkBuffer buffer = VK_NULL_HANDLE;
				VmaAllocation allocation = VK_NULL_HANDLE;
				VmaAllocationInfo mapped{};
				if (vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &buffer, &allocation, &mapped) != VK_SUCCESS || !mapped.pMappedData) {
					if (buffer != VK_NULL_HANDLE) {
						vmaDestroyBuffer(m_allocator, buffer, allocation);
					}
					return false;
				}
				out.native = buffer;
				out.allocation = allocation;
				out.data = static_cast<uint8_t*>(mapped.pMappedData);
				out.size = static_cast<size_t>(bufferInfo.size);
				return true;
			},
			[this](UploadArena::Chunk& chunk) {
				vmaDestroyBuffer(m_allocator, static_cast<VkBuffer>(chunk.native), static_cast<VmaAllocation>(chunk.allocation));
			});
		return true;
	}

	void VulkanRHI::destroyAllocator() {
		// The device idle by now: every chunk let go of before the allocator they are in.
		m_offThreadUploads.reset();
		if (m_allocator != VK_NULL_HANDLE) {
			vmaDestroyAllocator(m_allocator);
			m_allocator = VK_NULL_HANDLE;
		}
	}

	bool VulkanRHI::createSwapchain() {
		const auto support = querySwapchainSupport(m_physicalDevice, m_surface);
		const auto surfaceFormat = chooseSwapSurfaceFormat(support.formats);
		const auto presentMode = chooseSwapPresentMode(support.presentModes);
		const auto extent = chooseSwapExtent(support.capabilities, hostSurface());

		uint32_t imageCount = support.capabilities.minImageCount + 1;
		if (support.capabilities.maxImageCount > 0 && imageCount > support.capabilities.maxImageCount) {
			imageCount = support.capabilities.maxImageCount;
		}

		VkSwapchainCreateInfoKHR createInfo{};
		createInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
		createInfo.surface = m_surface;
		createInfo.minImageCount = imageCount;
		createInfo.imageFormat = surfaceFormat.format;
		createInfo.imageColorSpace = surfaceFormat.colorSpace;
		createInfo.imageExtent = extent;
		createInfo.imageArrayLayers = 1;
		createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		m_swapchainTransferDst = false;
		if (support.capabilities.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT) {
			createInfo.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
			m_swapchainTransferDst = true;
		}

		const auto indices = findQueueFamilies(m_physicalDevice, m_surface);
		const uint32_t queueFamilyIndices[] = { indices.graphics, indices.present };
		if (indices.graphics != indices.present) {
			createInfo.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
			createInfo.queueFamilyIndexCount = 2;
			createInfo.pQueueFamilyIndices = queueFamilyIndices;
		}
		else {
			createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
		}

		createInfo.preTransform = support.capabilities.currentTransform;
		createInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
		createInfo.presentMode = presentMode;
		createInfo.clipped = VK_TRUE;
		createInfo.oldSwapchain = VK_NULL_HANDLE;

		if (vkCreateSwapchainKHR(m_device, &createInfo, nullptr, &m_swapchain) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateSwapchainKHR failed");
			return false;
		}

		uint32_t swapImageCount = 0;
		vkGetSwapchainImagesKHR(m_device, m_swapchain, &swapImageCount, nullptr);
		m_swapchainImages.resize(swapImageCount);
		vkGetSwapchainImagesKHR(m_device, m_swapchain, &swapImageCount, m_swapchainImages.data());

		m_swapchainFormat = surfaceFormat.format;
		m_swapchainExtent = extent;
		m_swapchainLayouts.assign(m_swapchainImages.size(), VK_IMAGE_LAYOUT_UNDEFINED);
		return true;
	}

	bool VulkanRHI::createImageViews() {
		m_swapchainImageViews.resize(m_swapchainImages.size());
		for (size_t i = 0; i < m_swapchainImages.size(); ++i) {
			VkImageViewCreateInfo createInfo{};
			createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			createInfo.image = m_swapchainImages[i];
			createInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
			createInfo.format = m_swapchainFormat;
			createInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
			createInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
			createInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
			createInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
			createInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			createInfo.subresourceRange.baseMipLevel = 0;
			createInfo.subresourceRange.levelCount = 1;
			createInfo.subresourceRange.baseArrayLayer = 0;
			createInfo.subresourceRange.layerCount = 1;

			if (vkCreateImageView(m_device, &createInfo, nullptr, &m_swapchainImageViews[i]) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkCreateImageView failed");
				return false;
			}
		}
		return true;
	}

	bool VulkanRHI::createSwapchainRenderPass() {
		VkAttachmentDescription colorAttachment{};
		colorAttachment.format = m_swapchainFormat;
		colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
		colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
		colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
		colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		colorAttachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

		VkAttachmentReference colorAttachmentRef{};
		colorAttachmentRef.attachment = 0;
		colorAttachmentRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

		VkSubpassDescription subpass{};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = 1;
		subpass.pColorAttachments = &colorAttachmentRef;

		VkSubpassDependency dependency{};
		dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
		dependency.dstSubpass = 0;
		dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dependency.srcAccessMask = 0;
		dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

		VkRenderPassCreateInfo renderPassInfo{};
		renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		renderPassInfo.attachmentCount = 1;
		renderPassInfo.pAttachments = &colorAttachment;
		renderPassInfo.subpassCount = 1;
		renderPassInfo.pSubpasses = &subpass;
		renderPassInfo.dependencyCount = 1;
		renderPassInfo.pDependencies = &dependency;

		if (vkCreateRenderPass(m_device, &renderPassInfo, nullptr, &m_swapchainRenderPass) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateRenderPass failed");
			return false;
		}
		return true;
	}

	bool VulkanRHI::createFramebuffers() {
		m_swapchainFramebuffers.resize(m_swapchainImageViews.size());
		for (size_t i = 0; i < m_swapchainImageViews.size(); ++i) {
			VkImageView attachments[] = { m_swapchainImageViews[i] };

			VkFramebufferCreateInfo framebufferInfo{};
			framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
			framebufferInfo.renderPass = m_swapchainRenderPass;
			framebufferInfo.attachmentCount = 1;
			framebufferInfo.pAttachments = attachments;
			framebufferInfo.width = m_swapchainExtent.width;
			framebufferInfo.height = m_swapchainExtent.height;
			framebufferInfo.layers = 1;

			if (vkCreateFramebuffer(m_device, &framebufferInfo, nullptr, &m_swapchainFramebuffers[i]) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkCreateFramebuffer failed");
				return false;
			}
		}
		return true;
	}

	bool VulkanRHI::createCommandPool() {
		VkCommandPoolCreateInfo poolInfo{};
		poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		poolInfo.queueFamilyIndex = m_graphicsQueueFamily;

		if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateCommandPool failed");
			return false;
		}
		return true;
	}

	bool VulkanRHI::createTimestampQueries() {
		VkPhysicalDeviceProperties props{};
		vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
		m_timestampPeriod = props.limits.timestampPeriod;

		uint32_t familyCount = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, nullptr);
		std::vector<VkQueueFamilyProperties> families(familyCount);
		vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, families.data());
		if (m_graphicsQueueFamily < familyCount) {
			m_timestampValidBits = families[m_graphicsQueueFamily].timestampValidBits;
		}
		if (m_timestampPeriod <= 0.f || m_timestampValidBits == 0) {
			return true;
		}

		VkQueryPoolCreateInfo info{};
		info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
		info.queryType = VK_QUERY_TYPE_TIMESTAMP;
		info.queryCount = kMaxFramesInFlight * kTimestampsPerFrame;
		if (vkCreateQueryPool(m_device, &info, nullptr, &m_timestampPool) != VK_SUCCESS) {
			RhiLog::error("VulkanRHI: failed to create timestamp query pool");
			m_timestampPool = VK_NULL_HANDLE;
		}
		info.queryCount = kMaxFramesInFlight * kMaxGpuMarks;
		if (vkCreateQueryPool(m_device, &info, nullptr, &m_markPool) != VK_SUCCESS) {
			m_markPool = VK_NULL_HANDLE;
		}
		if (m_computeQueue != VK_NULL_HANDLE && families[m_computeQueueFamily].timestampValidBits > 0) {
			m_besideValidBits = families[m_computeQueueFamily].timestampValidBits;
			info.queryCount = kMaxFramesInFlight * kMaxBesideMarks;
			if (vkCreateQueryPool(m_device, &info, nullptr, &m_besideMarkPool) != VK_SUCCESS) {
				m_besideMarkPool = VK_NULL_HANDLE;
			}
		}
		return true;
	}

	void VulkanRHI::destroyTimestampQueries() {
		if (m_timestampPool != VK_NULL_HANDLE) {
			vkDestroyQueryPool(m_device, m_timestampPool, nullptr);
			m_timestampPool = VK_NULL_HANDLE;
		}
		if (m_markPool != VK_NULL_HANDLE) {
			vkDestroyQueryPool(m_device, m_markPool, nullptr);
			m_markPool = VK_NULL_HANDLE;
		}
		if (m_besideMarkPool != VK_NULL_HANDLE) {
			vkDestroyQueryPool(m_device, m_besideMarkPool, nullptr);
			m_besideMarkPool = VK_NULL_HANDLE;
		}
		m_timestampPending[0] = false;
		m_timestampPending[1] = false;
	}

	void VulkanRHI::collectGpuTimestamp() {
		const uint64_t validMask = m_timestampValidBits >= 64 ? ~uint64_t{ 0 } : ((uint64_t{ 1 } << m_timestampValidBits) - 1);
		if (const uint32_t marks = m_markCount[m_currentFrame]; m_markPool != VK_NULL_HANDLE && marks > 1) {
			uint64_t stamps[kMaxGpuMarks]{};
			if (vkGetQueryPoolResults(m_device, m_markPool, m_currentFrame * kMaxGpuMarks, marks, sizeof(uint64_t) * marks, stamps,
				sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
				double atMs[kMaxGpuMarks]{};
				for (uint32_t i = 0; i < marks; ++i) {
					atMs[i] = static_cast<double>((stamps[i] - stamps[0]) & validMask) * static_cast<double>(m_timestampPeriod) / 1'000'000.0;
				}
				publishGpuSpans(m_markLabels[m_currentFrame], atMs, marks);
				collectBesideMarks();
			}
		}
		if (m_timestampPool == VK_NULL_HANDLE || !m_timestampPending[m_currentFrame]) {
			return;
		}
		uint64_t ts[kTimestampsPerFrame]{};
		const uint32_t first = m_currentFrame * kTimestampsPerFrame;
		const VkResult result = vkGetQueryPoolResults(
			m_device, m_timestampPool, first, kTimestampsPerFrame,
			sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
		if (result != VK_SUCCESS) {
			return;
		}
		const uint64_t mask = m_timestampValidBits >= 64
			? ~uint64_t{ 0 }
			: ((uint64_t{ 1 } << m_timestampValidBits) - 1);
		const uint64_t delta = (ts[1] - ts[0]) & mask;
		mLastGpuMs = static_cast<double>(delta) * static_cast<double>(m_timestampPeriod) / 1'000'000.0;
		m_timestampPending[m_currentFrame] = false;
	}

	void VulkanRHI::collectBesideMarks() {
		const uint32_t marks = m_besideMarkCount[m_currentFrame];
		if (m_besideMarkPool == VK_NULL_HANDLE || marks < 2) {
			return;
		}
		uint64_t stamps[kMaxBesideMarks]{};
		if (vkGetQueryPoolResults(m_device, m_besideMarkPool, m_currentFrame * kMaxBesideMarks, marks, sizeof(uint64_t) * marks, stamps,
			sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) {
			return;
		}
		const uint64_t mask = m_besideValidBits >= 64 ? ~uint64_t{ 0 } : ((uint64_t{ 1 } << m_besideValidBits) - 1);
		double atMs[kMaxBesideMarks]{};
		for (uint32_t i = 0; i < marks; ++i) {
			atMs[i] = static_cast<double>((stamps[i] - stamps[0]) & mask) * static_cast<double>(m_timestampPeriod) / 1'000'000.0;
		}
		publishBesideSpans(m_besideMarkLabels[m_currentFrame], atMs, marks);
	}

	bool VulkanRHI::createSyncObjects() {
		m_imageAvailableSemaphores.resize(kMaxFramesInFlight);
		m_inFlightFences.resize(kMaxFramesInFlight);

		VkSemaphoreCreateInfo semaphoreInfo{};
		semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

		VkFenceCreateInfo fenceInfo{};
		fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
		fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

		for (int i = 0; i < kMaxFramesInFlight; ++i) {
			if (vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_imageAvailableSemaphores[i]) != VK_SUCCESS ||
				vkCreateFence(m_device, &fenceInfo, nullptr, &m_inFlightFences[i]) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to create sync objects");
				return false;
			}
		}
		if (m_computeQueue != VK_NULL_HANDLE) {
			VkSemaphoreTypeCreateInfo type{ VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO };
			type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
			VkSemaphoreCreateInfo timelineInfo{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
			timelineInfo.pNext = &type;
			m_stretchTime = 0;
			if (vkCreateSemaphore(m_device, &timelineInfo, nullptr, &m_stretchTimeline) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to create the compute queue's semaphore");
				return false;
			}
		}
		if (m_hasPresentFences) {
			VkFenceCreateInfo presentInfo{};
			presentInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
			m_presentFences.assign(kMaxFramesInFlight, VK_NULL_HANDLE);
			m_presentFencePending.assign(kMaxFramesInFlight, false);
			for (auto& fence : m_presentFences) {
				if (vkCreateFence(m_device, &presentInfo, nullptr, &fence) != VK_SUCCESS) {
					RhiLog::fatal("VulkanRHI: failed to create a present fence");
					return false;
				}
			}
		}
		return true;
	}

	void VulkanRHI::waitPresents() {
		if (m_device == VK_NULL_HANDLE || m_presentQueue == VK_NULL_HANDLE) {
			return;
		}
		if (m_presentFences.empty()) {
			// No present fences: the present queue idle has every present on it done (vkDeviceWaitIdle did not say so).
			std::lock_guard lock(m_queueMutex);
			noticed(vkQueueWaitIdle(m_presentQueue));
			return;
		}
		for (size_t i = 0; i < m_presentFences.size(); ++i) {
			if (m_presentFencePending[i]) {
				noticedWaitForFences(m_device, 1, &m_presentFences[i], VK_TRUE, UINT64_MAX);
				vkResetFences(m_device, 1, &m_presentFences[i]);
				m_presentFencePending[i] = false;
			}
		}
	}

	void VulkanRHI::destroySwapchainSyncObjects() {
		for (auto semaphore : m_renderFinishedSemaphores) {
			if (semaphore != VK_NULL_HANDLE) {
				vkDestroySemaphore(m_device, semaphore, nullptr);
			}
		}
		m_renderFinishedSemaphores.clear();
		m_imagesInFlight.clear();
	}

	bool VulkanRHI::createSwapchainSyncObjects() {
		destroySwapchainSyncObjects();

		const size_t imageCount = m_swapchainImages.size();
		m_renderFinishedSemaphores.resize(imageCount, VK_NULL_HANDLE);
		m_imagesInFlight.resize(imageCount, VK_NULL_HANDLE);

		VkSemaphoreCreateInfo semaphoreInfo{};
		semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
		for (size_t i = 0; i < imageCount; ++i) {
			if (vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_renderFinishedSemaphores[i]) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to create swapchain sync objects");
				return false;
			}
		}
		return true;
	}

	bool VulkanRHI::createCommandBuffers() {
		m_commandBuffers.resize(kMaxFramesInFlight);
		VkCommandBufferAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		allocInfo.commandPool = m_commandPool;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandBufferCount = static_cast<uint32_t>(m_commandBuffers.size());

		if (vkAllocateCommandBuffers(m_device, &allocInfo, m_commandBuffers.data()) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkAllocateCommandBuffers failed");
			return false;
		}
		return true;
	}

	void VulkanRHI::cleanupSwapchain() {
		for (auto framebuffer : m_swapchainFramebuffers) {
			if (framebuffer != VK_NULL_HANDLE) {
				vkDestroyFramebuffer(m_device, framebuffer, nullptr);
			}
		}
		m_swapchainFramebuffers.clear();

		for (auto view : m_swapchainImageViews) {
			if (view != VK_NULL_HANDLE) {
				vkDestroyImageView(m_device, view, nullptr);
			}
		}
		m_swapchainImageViews.clear();
		m_swapchainImages.clear();
		m_swapchainLayouts.clear();

		if (m_swapchainRenderPass != VK_NULL_HANDLE) {
			vkDestroyRenderPass(m_device, m_swapchainRenderPass, nullptr);
			m_swapchainRenderPass = VK_NULL_HANDLE;
		}

		if (m_swapchain != VK_NULL_HANDLE) {
			vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
			m_swapchain = VK_NULL_HANDLE;
		}
	}

	bool VulkanRHI::recreateSwapchain() {
		// As the host last saw the window (RhiSurface): GLFW is asked on the window's thread alone.
		const auto surface = hostSurface();
		const int width = surface.backbufferWidth;
		const int height = surface.backbufferHeight;
		// Minimized, the window has no size: it waited here for one, and with it the whole frame -- the world, the network,
		// the commands -- until the window came back, Windows calling it hung. The frame goes on without a picture on the
		// screen instead (the engine paces it meanwhile), and the swapchain is made again once the window has a size.
		if (width == 0 || height == 0) {
			m_framebufferResized = true;
			return false;
		}

		waitDeviceIdle();
		waitPresents();
		destroyBlitPipeline();
		cleanupSwapchain();
		// Stopped at the first step that could not be made, as init: tried again at the next frame.
		const bool made = createSwapchain() && createImageViews() && createSwapchainRenderPass() && createFramebuffers()
			&& createSwapchainSyncObjects() && createBlitPipeline();
		m_framebufferResized = !made;
		return made;
	}

	void VulkanRHI::endUnpresented() {
		// Nothing goes after the frame's list to end the slot's fence: a submit of the fence alone, which ends when all
		// submitted before it has (the slot's fence was waited for at the frame's start, so it is free to reset).
		if (m_hasPendingScene) {
			vkResetFences(m_device, 1, &m_inFlightFences[m_currentFrame]);
			{
				std::lock_guard lock(m_queueMutex);
				noticedQueueSubmit(m_graphicsQueue, 0, nullptr, m_inFlightFences[m_currentFrame]);
			}
			handPendingScene();
		}
		m_currentFrame = (m_currentFrame + 1) % kMaxFramesInFlight;
		m_frameWaited = false;
	}

	void VulkanRHI::recordSwapchainClear(const VkCommandBuffer cmd, const uint32_t imageIndex) {
		VkRenderPassBeginInfo renderPassInfo{};
		renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		renderPassInfo.renderPass = m_swapchainRenderPass;
		renderPassInfo.framebuffer = m_swapchainFramebuffers[imageIndex];
		renderPassInfo.renderArea.offset = { 0, 0 };
		renderPassInfo.renderArea.extent = m_swapchainExtent;
		VkClearValue clearValue{};
		clearValue.color = kClearColor;
		renderPassInfo.clearValueCount = 1;
		renderPassInfo.pClearValues = &clearValue;
		vkCmdBeginRenderPass(cmd, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);
		vkCmdEndRenderPass(cmd);
	}

	VkResult VulkanRHI::acquireSwapchainImage(uint32_t& imageIndex) {
		const VkResult result = noticedAcquireNextImage(m_device, m_swapchain, UINT64_MAX,
			m_imageAvailableSemaphores[m_currentFrame], VK_NULL_HANDLE, &imageIndex);
		if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
			return result;
		}
		if (imageIndex < m_imagesInFlight.size() && m_imagesInFlight[imageIndex] != VK_NULL_HANDLE
			&& m_imagesInFlight[imageIndex] != m_inFlightFences[m_currentFrame]) {
			noticedWaitForFences(m_device, 1, &m_imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX);
		}
		return result;
	}

	VkResult VulkanRHI::submitStretches(const std::vector<VkListStretch>& stretches, const VkCommandBuffer late, const VkSemaphore acquired,
		const VkSemaphore finished, const VkFence fence)
	{
		// What each batch waits for and tells: the timeline, and the last one's the swapchain's binary semaphores (whose
		// values are not looked at).
		struct Batch {
			std::array<VkCommandBuffer, 2> cmds{};
			std::array<VkSemaphore, 2> waits{};
			std::array<uint64_t, 2> waitValues{};
			std::array<VkPipelineStageFlags, 2> waitStages{};
			std::array<VkSemaphore, 2> tells{};
			std::array<uint64_t, 2> tellValues{};
			VkTimelineSemaphoreSubmitInfo values{ VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO };
			VkSubmitInfo info{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
		};
		std::vector<Batch> batches(stretches.size());
		for (size_t i = 0; i < stretches.size(); ++i) {
			const auto& stretch = stretches[i];
			auto& batch = batches[i];
			uint32_t cmds = 0, waits = 0, tells = 0;
			if (i == 0 && late != VK_NULL_HANDLE) {
				batch.cmds[cmds++] = late;
			}
			batch.cmds[cmds++] = stretch.cmd;
			if (stretch.after > 0) {
				batch.waits[waits] = m_stretchTimeline;
				batch.waitValues[waits] = stretch.after;
				batch.waitStages[waits++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			}
			if (stretch.ends > 0) {
				batch.tells[tells] = m_stretchTimeline;
				batch.tellValues[tells++] = stretch.ends;
			}
			if (i + 1 == stretches.size()) {
				if (acquired != VK_NULL_HANDLE) {
					batch.waits[waits] = acquired;
					batch.waitStages[waits++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
				}
				if (finished != VK_NULL_HANDLE) {
					batch.tells[tells++] = finished;
				}
			}
			if (stretch.after > 0 || stretch.ends > 0) {
				batch.values.waitSemaphoreValueCount = waits;
				batch.values.pWaitSemaphoreValues = batch.waitValues.data();
				batch.values.signalSemaphoreValueCount = tells;
				batch.values.pSignalSemaphoreValues = batch.tellValues.data();
				batch.info.pNext = &batch.values;
			}
			batch.info.commandBufferCount = cmds;
			batch.info.pCommandBuffers = batch.cmds.data();
			batch.info.waitSemaphoreCount = waits;
			batch.info.pWaitSemaphores = batch.waits.data();
			batch.info.pWaitDstStageMask = batch.waitStages.data();
			batch.info.signalSemaphoreCount = tells;
			batch.info.pSignalSemaphores = batch.tells.data();
		}
		// A submit a queue: the compute queue's waits on the timeline until the drawing's first stretch has told it.
		std::vector<VkSubmitInfo> beside, drawing;
		for (size_t i = 0; i < stretches.size(); ++i) {
			(stretches[i].beside ? beside : drawing).push_back(batches[i].info);
		}
		const VkResult drawn = noticedQueueSubmit(m_graphicsQueue, static_cast<uint32_t>(drawing.size()), drawing.data(), fence);
		if (drawn != VK_SUCCESS || beside.empty()) {
			return drawn;
		}
		return noticedQueueSubmit(m_computeQueue, static_cast<uint32_t>(beside.size()), beside.data(), VK_NULL_HANDLE);
	}

	void VulkanRHI::submitAndPresent(const std::vector<VkListStretch>& stretches, const VkCommandBuffer late, const uint32_t imageIndex) {
		if (imageIndex >= m_renderFinishedSemaphores.size()) {
			RhiLog::fatal("VulkanRHI: swapchain image index out of range");
			return;
		}
		vkResetFences(m_device, 1, &m_inFlightFences[m_currentFrame]);
		if (imageIndex < m_imagesInFlight.size()) {
			m_imagesInFlight[imageIndex] = m_inFlightFences[m_currentFrame];
		}

		VkPresentInfoKHR presentInfo{};
		presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
		presentInfo.waitSemaphoreCount = 1;
		presentInfo.pWaitSemaphores = &m_renderFinishedSemaphores[imageIndex];
		presentInfo.swapchainCount = 1;
		presentInfo.pSwapchains = &m_swapchain;
		presentInfo.pImageIndices = &imageIndex;
		// The slot's present fence, free once the present asked two frames ago in it is done.
		VkSwapchainPresentFenceInfoKHR presentFence{ VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR };
		if (!m_presentFences.empty()) {
			if (m_presentFencePending[m_currentFrame]) {
				noticedWaitForFences(m_device, 1, &m_presentFences[m_currentFrame], VK_TRUE, UINT64_MAX);
				vkResetFences(m_device, 1, &m_presentFences[m_currentFrame]);
				m_presentFencePending[m_currentFrame] = false;
			}
			presentFence.swapchainCount = 1;
			presentFence.pFences = &m_presentFences[m_currentFrame];
			presentInfo.pNext = &presentFence;
		}

		VkResult presentResult = VK_SUCCESS;
		{
			std::lock_guard lock(m_queueMutex);
			const VkResult submitResult = submitStretches(stretches, late, m_imageAvailableSemaphores[m_currentFrame],
				m_renderFinishedSemaphores[imageIndex], m_inFlightFences[m_currentFrame]);
			if (submitResult != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkQueueSubmit failed (%d)", static_cast<int>(submitResult));
			}
			presentResult = noticedQueuePresent(m_presentQueue, &presentInfo);
		}
		// A present the engine took, out of date or not, is queued and signals its fence (VK_KHR_swapchain_maintenance1).
		const bool queued = presentResult == VK_SUCCESS || presentResult == VK_SUBOPTIMAL_KHR || presentResult == VK_ERROR_OUT_OF_DATE_KHR;
		if (!m_presentFences.empty()) {
			m_presentFencePending[m_currentFrame] = queued;
		}
		if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR) {
			m_framebufferResized = true;
		}
		else if (!queued) {
			RhiLog::fatal("VulkanRHI: vkQueuePresentKHR failed (%d)", static_cast<int>(presentResult));
		}
		m_currentFrame = (m_currentFrame + 1) % kMaxFramesInFlight;
		m_frameWaited = false;
	}

	void VulkanRHI::recycleSceneList(const CommandListHandle handle) {
		if (!handle) {
			return;
		}
		if (auto* list = getLive(m_commandLists, handle.id)) {
			// Its first command buffer: those of the stretches after it are their pools'.
			const VkCommandBuffer first = list->stretches.empty() ? list->cmd : list->stretches.front().cmd;
			if (first != VK_NULL_HANDLE && first != m_sceneCmds[0] && first != m_sceneCmds[1]) {
				vkFreeCommandBuffers(m_device, m_sceneCommandPool, 1, &first);
			}
			list->cmd = VK_NULL_HANDLE;
			for (const CommandListHandle beside : list->besides) {
				recycleResource(m_commandLists, beside.id);
			}
			recycleResource(m_commandLists, handle.id);
		}
	}

	bool VulkanRHI::prepareInlinePresent() {
		m_swapchainAcquired = false;
		m_inlinePresent = false;
		m_presentedThisFrame = false;
		m_swapchainBlitted = false;
		if (!m_inited || m_swapchain == VK_NULL_HANDLE) {
			return false;
		}
		if ((m_framebufferResized || swapchainOutOfDate()) && !recreateSwapchain()) {
			// Nothing to present into: the frame's lists go as when it presents to no screen, and present ends it.
			waitForInFlightFrame();
			return false;
		}

		waitForInFlightFrame();

		if (!hostPresentsToScreen()) {
			return false;
		}

		uint32_t imageIndex = 0;
		const VkResult acquireResult = acquireSwapchainImage(imageIndex);
		if (acquireResult == VK_ERROR_OUT_OF_DATE_KHR) {
			recreateSwapchain();
			return false;
		}
		if (acquireResult != VK_SUCCESS && acquireResult != VK_SUBOPTIMAL_KHR) {
			RhiLog::fatal("VulkanRHI: vkAcquireNextImageKHR failed");
			return false;
		}
		m_acquiredImageIndex = imageIndex;
		if (imageIndex < m_swapchainLayouts.size()) {
			m_swapchainLayouts[imageIndex] = VK_IMAGE_LAYOUT_UNDEFINED;
		}
		m_swapchainAcquired = true;
		return true;
	}

	void VulkanRHI::submitInlinePresent(const std::vector<VkListStretch>& stretches, const VkCommandBuffer late) {
		submitAndPresent(stretches, late, m_acquiredImageIndex);
		m_presentedThisFrame = true;
		m_swapchainAcquired = false;
	}

	// A second list in one frame (the passes dumped one by one) records into the command buffer the first went in: that one
	// must have ended. The frame's one list never waits here: present() hands it on.
	void VulkanRHI::finishPendingScene() {
		if (!m_hasPendingScene) {
			return;
		}
		{
			std::lock_guard lock(m_queueMutex);
			noticed(vkQueueWaitIdle(m_graphicsQueue));
		}
		recycleSceneList(m_pendingSceneCmd);
		m_hasPendingScene = false;
		m_pendingSceneCmd = {};
	}

	void VulkanRHI::handPendingScene() {
		if (!m_hasPendingScene) {
			return;
		}
		recycleSceneList(m_inflightSceneCmd[m_currentFrame]);
		m_inflightSceneCmd[m_currentFrame] = m_pendingSceneCmd;
		m_hasPendingScene = false;
		m_pendingSceneCmd = {};
	}

	// The swapchain follows the host's backbuffer size. It used to hook the engine window's resize
	// callback; asking the surface each frame needs no window class and no callback chain.
	bool VulkanRHI::swapchainOutOfDate() const {
		const RhiSurface surface = hostSurface();
		// No window and no size: a host that has let go of both.
		const bool any = surface.window || surface.backbufferWidth > 0;
		return any && (surface.backbufferWidth != static_cast<int>(m_swapchainExtent.width)
			|| surface.backbufferHeight != static_cast<int>(m_swapchainExtent.height));
	}

	void VulkanRHI::drawFrame() {
		noticedWaitForFences(m_device, 1, &m_inFlightFences[m_currentFrame], VK_TRUE, UINT64_MAX);
		// The images the slot's last frame drew into are done with (waitForInFlightFrame).
		for (auto& imageFence : m_imagesInFlight) {
			if (imageFence == m_inFlightFences[m_currentFrame]) {
				imageFence = VK_NULL_HANDLE;
			}
		}
		if ((m_framebufferResized || swapchainOutOfDate()) && !recreateSwapchain()) {
			endUnpresented();
			return;
		}

		// The frame's list is not waited for here: the blit's submit below, on the same queue after it, ends the slot's
		// fence only once it has ended too. It was: the CPU then began the next frame only after the GPU had drawn this one,
		// the frame shown on no screen (a hidden window, a streamed picture) as long as the two together.
		uint32_t imageIndex = 0;
		const VkResult acquireResult = acquireSwapchainImage(imageIndex);

		// No image to present into: the swapchain made again for the next frame, this one ended without one.
		if (acquireResult == VK_ERROR_OUT_OF_DATE_KHR) {
			recreateSwapchain();
			endUnpresented();
			return;
		}
		if (acquireResult != VK_SUCCESS && acquireResult != VK_SUBOPTIMAL_KHR) {
			RhiLog::fatal("VulkanRHI: vkAcquireNextImageKHR failed");
		}

		VkCommandBuffer cmd = m_commandBuffers[m_currentFrame];
		vkResetCommandBuffer(cmd, 0);
		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		if (vkBeginCommandBuffer(cmd, &beginInfo) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkBeginCommandBuffer failed");
		}
		// Contents of what was made since the frame's list (or with none this frame), ahead of the next frame's lists.
		takeInits(cmd);
		if (m_presentBlitTexture) {
			recordPresentBlit(cmd, imageIndex);
		}
		else {
			recordSwapchainClear(cmd, imageIndex);
		}
		if (vkEndCommandBuffer(cmd) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkEndCommandBuffer failed");
		}
		// The frame's list, handed on before the slot moves: the slot's fence now ends after it too.
		handPendingScene();
		submitAndPresent({ { cmd } }, VK_NULL_HANDLE, imageIndex);
	}

	void VulkanRHI::present() {
		if (!m_inited) {
			return;
		}
		if (m_presentedThisFrame) {
			m_presentedThisFrame = false;
			return;
		}
		drawFrame();
	}
}

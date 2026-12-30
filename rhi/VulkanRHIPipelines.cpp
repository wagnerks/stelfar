#include "rhi/VulkanRHI.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <fstream>
#include <vector>

#include "rhi/VulkanRHIVkUtil.h"
#include "rhi/RhiLog.h"
#include "rhi/RhiReadback.h"
#include "rhi/SpirvCompiler.h"
#include "rhi/Upscale.h"

namespace SFE::Render::VulkanVkUtil {
	namespace {
		PFN_vkGetPipelineExecutablePropertiesKHR getExecutables = nullptr;
		PFN_vkGetPipelineExecutableStatisticsKHR getStatistics = nullptr;
		std::string statisticsFile;

		std::string statisticText(const VkPipelineExecutableStatisticKHR& s) {
			switch (s.format) {
			case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: return s.value.b32 ? "yes" : "no";
			case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: return std::to_string(s.value.i64);
			case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: return std::to_string(s.value.u64);
			case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: return std::to_string(s.value.f64);
			default: return "?";
			}
		}
	}

	void pipelineStatisticsStart(VkDevice device, const char* file) {
		getExecutables = file ? reinterpret_cast<PFN_vkGetPipelineExecutablePropertiesKHR>(vkGetDeviceProcAddr(device, "vkGetPipelineExecutablePropertiesKHR")) : nullptr;
		getStatistics = file ? reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(vkGetDeviceProcAddr(device, "vkGetPipelineExecutableStatisticsKHR")) : nullptr;
		if (!getExecutables || !getStatistics) {
			getExecutables = nullptr;
			getStatistics = nullptr;
			return;
		}
		statisticsFile = file;
		RhiLog::warning("VulkanRHI: every pipeline's statistics (registers, spills) appended to %s", file);
	}

	VkFormat vkFormatOf(const TextureFormat format) {
		const auto out = toVkFormat(format);
		if (out == VK_FORMAT_UNDEFINED) {
			RhiLog::fatal("VulkanRHI: texture format %u has no Vulkan format: made RGBA8", static_cast<unsigned>(format));
			return VK_FORMAT_R8G8B8A8_UNORM;
		}
		return out;
	}

	VkPipelineCreateFlags pipelineStatisticsFlags() {
		return getStatistics ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0;
	}

	namespace {
		thread_local const char* beingMade = nullptr;
	}
	void setPipelineBeingMade(const char* label) {
		beingMade = label;
	}
	const char* pipelineBeingMade() {
		return beingMade;
	}

	void pipelineStatisticsWrite(VkDevice device, VkPipeline pipeline, const char* name) {
		if (!getStatistics || pipeline == VK_NULL_HANDLE) {
			return;
		}
		VkPipelineInfoKHR info{ VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR };
		info.pipeline = pipeline;
		uint32_t count = 0;
		if (getExecutables(device, &info, &count, nullptr) != VK_SUCCESS || count == 0) {
			return;
		}
		std::vector<VkPipelineExecutablePropertiesKHR> executables(count, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR });
		getExecutables(device, &info, &count, executables.data());
		std::ofstream out(statisticsFile, std::ios::app);
		for (uint32_t i = 0; i < count; ++i) {
			VkPipelineExecutableInfoKHR which{ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR };
			which.pipeline = pipeline;
			which.executableIndex = i;
			uint32_t n = 0;
			getStatistics(device, &which, &n, nullptr);
			std::vector<VkPipelineExecutableStatisticKHR> stats(n, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR });
			getStatistics(device, &which, &n, stats.data());
			out << (name ? name : "?") << "\t" << executables[i].name;
			for (const auto& s : stats) {
				out << "\t" << s.name << "=" << statisticText(s);
			}
			out << "\n";
		}
	}
}

using namespace SFE::Render::VulkanVkUtil;

namespace SFE::Render {
	namespace {
		// The present blit belongs to the backend, so its shaders live here rather than in a content
		// directory the host may not have.
		constexpr const char* kBlitVertexSource = R"(#version 450 core
layout(location = 0) out vec2 vUV;
void main() {
    const vec2 positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
    const vec2 uvs[3] = vec2[](vec2(0.0, 1.0), vec2(2.0, 1.0), vec2(0.0, -1.0));
    vUV = uvs[gl_VertexIndex];
    gl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);
}
)";

		constexpr const char* kBlitFragmentSource = R"(#version 450 core
layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;
layout(set = 0, binding = 0) uniform sampler2D sourceTex;
void main() {
    outColor = vec4(texture(sourceTex, vUV).rgb, 1.0);
}
)";

		VkShaderModule createVkShaderModule(VkDevice device, const std::vector<uint32_t>& code) {
			if (code.empty()) {
				RhiLog::fatal("VulkanRHI: empty SPIR-V");
				return VK_NULL_HANDLE;
			}
			VkShaderModuleCreateInfo createInfo{};
			createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
			createInfo.codeSize = code.size() * sizeof(uint32_t);
			createInfo.pCode = code.data();
			VkShaderModule module = VK_NULL_HANDLE;
			if (vkCreateShaderModule(device, &createInfo, nullptr, &module) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkCreateShaderModule failed");
			}
			return module;
		}

		// What a pipeline's stages use, one entry per (set, binding): the draw check's list.
		std::vector<SpirvResource> usedResources(const std::initializer_list<const VkShaderModuleResource*> stages) {
			std::vector<SpirvResource> used;
			for (const auto* stage : stages) {
				if (!stage) {
					continue;
				}
				for (const auto& resource : stage->resources) {
					// The pixel cost view's set is the RHI's own to bind (bindPixelCost), not a pass's.
					if (resource.set == kPixelCostSet) {
						continue;
					}
					const bool listed = std::any_of(used.begin(), used.end(), [&](const SpirvResource& other) {
						return other.set == resource.set && other.binding == resource.binding;
					});
					if (resource.used && !listed) {
						used.push_back(resource);
					}
				}
			}
			return used;
		}
	}

	void VulkanRHI::setPresentBlitSource(const TextureHandle texture, const SamplerHandle sampler) {
		m_presentBlitTexture = texture;
		m_presentBlitSampler = sampler;
	}

	VkDescriptorSetLayout VulkanRHI::pixelCostLayout() {
		// Made by the first pipeline that needs it, on whatever thread that is made.
		std::lock_guard lock(m_pixelCostLayoutMutex);
		if (!getLive(m_descriptorSetLayouts, m_pixelCostLayout.id)) {
			DescriptorSetLayoutDesc desc;
			desc.bindings.emplace_back(0, DescriptorType::StorageBufferDynamic, ShaderStage::Fragment);
			m_pixelCostLayout = createDescriptorSetLayout(desc);
		}
		const auto* layout = getLive(m_descriptorSetLayouts, m_pixelCostLayout.id);
		return layout ? layout->layout : VK_NULL_HANDLE;
	}

	void VulkanRHI::setPixelCost(const BufferHandle buffer, const std::vector<PixelCostRegion>& regions) {
		m_pixelCostBuffer = buffer;
		m_pixelCostRegions = regions;
		if (!getLive(m_buffers, buffer.id) || regions.empty() || pixelCostLayout() == VK_NULL_HANDLE) {
			return;
		}
		if (m_pixelCostSets.empty()) {
			for (int i = 0; i < kMaxFramesInFlight; ++i) {
				m_pixelCostSets.push_back(allocateDescriptorSet(m_pixelCostLayout));
				m_pixelCostSetBuffer.push_back(UINT32_MAX);
			}
		}
		// This frame slot's set, which no frame in flight reads now: written again where the buffer is another.
		const auto slot = m_currentFrame % m_pixelCostSets.size();
		if (m_pixelCostSetBuffer[slot] != buffer.id) {
			size_t range = 0;
			for (const auto& region : regions) {
				range = (std::max)(range, region.size);
			}
			updateDescriptorSets({ { .set = m_pixelCostSets[slot], .binding = 0, .buffers{ { buffer, 0, range } } } });
			m_pixelCostSetBuffer[slot] = buffer.id;
		}
	}

	void VulkanRHI::bindPixelCost(VkRecordedCommandList& list) {
		const auto* gp = getLive(m_pipelines, list.pointPipeline[0]);
		if (!gp || !gp->pixelCost || (list.pixelCostLayout == gp->layout && list.pixelCostCmd == list.cmd)) {
			return;
		}
		const auto slot = m_currentFrame % (std::max)(size_t{ 1 }, m_pixelCostSets.size());
		const auto* set = slot < m_pixelCostSets.size() && m_pixelCostSetBuffer[slot] == m_pixelCostBuffer.id
			? getLive(m_descriptorSets, m_pixelCostSets[slot].id) : nullptr;
		if (!set) {
			return;
		}
		// The region of the pass's size; a pass of no region's size (a shadow map) the 0 x 0 one.
		const PixelCostRegion* chosen = nullptr;
		for (const auto& region : m_pixelCostRegions) {
			// A half size rounded up is a texel wider than the region, rounded down: its last column is dropped.
			const bool fits = region.width > 0 && std::abs(list.passWidth - static_cast<int>(region.width)) <= 1
				&& std::abs(list.passHeight - static_cast<int>(region.height)) <= 1;
			if (fits || (!chosen && region.width == 0)) {
				chosen = &region;
			}
			if (fits) {
				break;
			}
		}
		if (!chosen) {
			return;
		}
		const auto offset = static_cast<uint32_t>(chosen->offset);
		vkCmdBindDescriptorSets(list.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gp->layout, kPixelCostSet, 1, &set->set, 1, &offset);
		list.pixelCostLayout = gp->layout;
		list.pixelCostCmd = list.cmd;
	}

	bool VulkanRHI::readTexture(TextureHandle handle, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer) {
		// What was made and written so far, on any thread, in first: what was written is read. Each immediate submit below
		// sends what was made before its own work (executeImmediate).
		drainPosted();
		// Texture writes still waiting in the frame's upload ring (queueTextureUpload) copied first: what was written is read.
		if (!m_textureUploadOps.empty() || !m_lateTextureUploadOps.empty()) {
			executeImmediate([&](VkCommandBuffer cmd) {
				recordTextureUploads(cmd, m_textureUploadOps);
				recordTextureUploads(cmd, m_lateTextureUploadOps);
			});
		}
		auto* tex = getLive(m_textures, handle.id);
		if (!tex || tex->desc.sampleCount > 1 || isBlockCompressed(tex->desc.format)) {
			return false;
		}
		width = static_cast<int>(tex->desc.width);
		height = static_cast<int>(tex->desc.height);
		if (width <= 0 || height <= 0) {
			return false;
		}

		// The slice `layer` picks: an array's layer, a cube's face, a volume's depth (its z: a 3D image has the one layer); a
		// plain 2D texture has one slice, whatever `layer` says.
		const auto dimension = tex->desc.dimension;
		const uint32_t slices = dimension == TextureDimension::Tex2D ? 1u
			: dimension == TextureDimension::Cube ? 6u : (std::max)(1u, static_cast<uint32_t>(tex->desc.depth));
		const uint32_t slice = dimension == TextureDimension::Tex2D ? 0u : layer;
		if (slice >= slices) {
			return false;
		}
		const bool volume = dimension == TextureDimension::Tex3D;

		// The texels raw, every format copied out as the image keeps it -- bytesPerPixel's layout; the depth plane alone of
		// a depth one, 16 bits for D16 and 32 for the rest -- and turned into RGBA8 on the CPU by the rule every backend
		// reads by (texelToRgba8). A blit into an RGBA8 image did it before: it made sRGB linear, refused integer formats
		// and rounded some values to other bytes than the other backends.
		const auto format = tex->desc.format;
		const bool isDepth = (aspectMaskForFormat(toVkFormat(format)) & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
		const VkDeviceSize texelBytes = isDepth ? (format == TextureFormat::DEPTH_COMPONENT16 ? 2u : 4u) : bytesPerPixel(format);
		const VkDeviceSize byteSize = static_cast<VkDeviceSize>(width) * static_cast<VkDeviceSize>(height) * texelBytes;
		VkBuffer staging = VK_NULL_HANDLE;
		VmaAllocation stagingAlloc = VK_NULL_HANDLE;
		VmaAllocationInfo mappedInfo{};
		{
			VkBufferCreateInfo bufferInfo{};
			bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
			bufferInfo.size = byteSize;
			bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			VmaAllocationCreateInfo allocInfo{};
			allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
			allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
			if (vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &staging, &stagingAlloc, &mappedInfo) != VK_SUCCESS) {
				return false;
			}
		}

		const VkImageLayout restore = tex->layout;
		executeImmediate([&](VkCommandBuffer cmd) {
			ensureTextureLayout(cmd, *tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			VkBufferImageCopy region{};
			region.imageSubresource.aspectMask = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
			region.imageSubresource.mipLevel = 0;
			region.imageSubresource.baseArrayLayer = volume ? 0u : slice;
			region.imageSubresource.layerCount = 1;
			region.imageOffset = { 0, 0, volume ? static_cast<int32_t>(slice) : 0 };
			region.imageExtent = { static_cast<uint32_t>(width), static_cast<uint32_t>(height), 1 };
			vkCmdCopyImageToBuffer(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);
			ensureTextureLayout(cmd, *tex, restore != VK_IMAGE_LAYOUT_UNDEFINED ? restore : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		});

		if (!mappedInfo.pMappedData) {
			destroyStagingBuffer(staging, stagingAlloc);
			return false;
		}
		vmaInvalidateAllocation(m_allocator, stagingAlloc, 0, VK_WHOLE_SIZE);
		const auto* src = static_cast<const uint8_t*>(mappedInfo.pMappedData);
		const size_t texels = static_cast<size_t>(width) * static_cast<size_t>(height);
		rgba.resize(texels * 4u);
		texelsToRgba8(format, src, static_cast<size_t>(texelBytes), texels, rgba.data());
		destroyStagingBuffer(staging, stagingAlloc);
		return true;
	}

	void VulkanRHI::beginFrame() {
		waitForInFlightFrame();
		drainPosted();
	}

	void VulkanRHI::blitToSwapchain(VkCommandBuffer cmd, VkTextureResource& src) {
		if (!m_swapchainAcquired || m_acquiredImageIndex >= m_swapchainImages.size() || !src.image) {
			return;
		}
		if (!m_swapchainTransferDst || src.format != m_swapchainFormat) {
			return;
		}

		ensureTextureLayout(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		auto& layout = m_swapchainLayouts[m_acquiredImageIndex];
		transitionImageLayout(cmd, m_swapchainImages[m_acquiredImageIndex], m_swapchainFormat,
			layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

		VkImageBlit blit{};
		blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.layerCount = 1;
		blit.srcOffsets[1] = {
			static_cast<int32_t>((std::max)(1u, src.desc.width)),
			static_cast<int32_t>((std::max)(1u, src.desc.height)),
			1
		};
		blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.dstSubresource.layerCount = 1;
		const int32_t dstW = static_cast<int32_t>((std::max)(1u, m_swapchainExtent.width));
		const int32_t dstH = static_cast<int32_t>((std::max)(1u, m_swapchainExtent.height));
		blit.dstOffsets[0] = { 0, dstH, 0 };
		blit.dstOffsets[1] = { dstW, 0, 1 };
		vkCmdBlitImage(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			m_swapchainImages[m_acquiredImageIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			1, &blit, VK_FILTER_NEAREST);
		ensureTextureLayout(cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		m_swapchainBlitted = true;
	}

	bool VulkanRHI::createSceneCommandPool() {
		VkCommandPoolCreateInfo poolInfo{};
		poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
		poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		poolInfo.queueFamilyIndex = m_graphicsQueueFamily;
		if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_sceneCommandPool) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: failed to create scene command pool");
			return false;
		}

		VkCommandBufferAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
		allocInfo.commandPool = m_sceneCommandPool;
		allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		allocInfo.commandBufferCount = 2;
		if (vkAllocateCommandBuffers(m_device, &allocInfo, m_sceneCmds) != VK_SUCCESS) {
			m_sceneCmds[0] = VK_NULL_HANDLE;
			m_sceneCmds[1] = VK_NULL_HANDLE;
			RhiLog::fatal("VulkanRHI: failed to allocate scene command buffers");
			return false;
		}
		return true;
	}

	std::vector<uint32_t> VulkanRHI::compileShader(const ShaderStage stage, const std::string& name, const std::string& source) {
		const RhiHost* h = host();
		auto code = compileSpirv(stage, name, source, h ? h->shaderCacheDir() : std::filesystem::path{}, [&] {
			if (h) {
				h->onShaderCompile(name, false);
			}
		});
		if (h) {
			h->onShaderCompile(name, true);
		}
		return code;
	}

	bool VulkanRHI::createBlitPipeline() {
		const auto vertCode = compileShader(ShaderStage::Vertex, "vulkan_blit.vs", kBlitVertexSource);
		const auto fragCode = compileShader(ShaderStage::Fragment, "vulkan_blit.fs", kBlitFragmentSource);
		const VkShaderModule vertModule = createVkShaderModule(m_device, vertCode);
		const VkShaderModule fragModule = createVkShaderModule(m_device, fragCode);
		// The modules let go of on every way out: the pipeline keeps what it needs of them.
		struct Modules {
			VkDevice device;
			VkShaderModule vertex, fragment;
			~Modules() {
				for (const VkShaderModule module : { vertex, fragment }) {
					if (module != VK_NULL_HANDLE) {
						vkDestroyShaderModule(device, module, nullptr);
					}
				}
			}
		} const modules{ m_device, vertModule, fragModule };
		if (vertModule == VK_NULL_HANDLE || fragModule == VK_NULL_HANDLE) {
			RhiLog::fatal("VulkanRHI: the blit shaders could not be made");
			return false;
		}

		VkDescriptorSetLayoutBinding samplerBinding{};
		samplerBinding.binding = 0;
		samplerBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		samplerBinding.descriptorCount = 1;
		samplerBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

		VkDescriptorSetLayoutCreateInfo layoutInfo{};
		layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
		layoutInfo.bindingCount = 1;
		layoutInfo.pBindings = &samplerBinding;
		if (vkCreateDescriptorSetLayout(m_device, &layoutInfo, nullptr, &m_blitSetLayout) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: blit descriptor set layout failed");
			return false;
		}

		VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
		pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
		pipelineLayoutInfo.setLayoutCount = 1;
		pipelineLayoutInfo.pSetLayouts = &m_blitSetLayout;
		if (vkCreatePipelineLayout(m_device, &pipelineLayoutInfo, nullptr, &m_blitPipelineLayout) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: blit pipeline layout failed");
			return false;
		}

		VkSamplerCreateInfo samplerInfo{};
		samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		samplerInfo.magFilter = VK_FILTER_LINEAR;
		samplerInfo.minFilter = VK_FILTER_LINEAR;
		samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		// What a texture is read with where no sampler is given (DescriptorImageInfo::sampler): every level read.
		samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
		if (vkCreateSampler(m_device, &samplerInfo, nullptr, &m_defaultSampler) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: default sampler failed");
			return false;
		}

		VkDescriptorSetAllocateInfo allocInfo{};
		allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		allocInfo.descriptorPool = m_descriptorPool;
		const VkDescriptorSetLayout blitLayouts[kMaxFramesInFlight] = { m_blitSetLayout, m_blitSetLayout };
		allocInfo.descriptorSetCount = kMaxFramesInFlight;
		allocInfo.pSetLayouts = blitLayouts;
		if (vkAllocateDescriptorSets(m_device, &allocInfo, m_blitDescriptorSets) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: blit descriptor set allocation failed");
			return false;
		}

		VkPipelineShaderStageCreateInfo stages[2]{};
		stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		stages[0].module = vertModule;
		stages[0].pName = "main";
		stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		stages[1].module = fragModule;
		stages[1].pName = "main";

		VkPipelineVertexInputStateCreateInfo vertexInput{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
		VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
		inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
		inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

		VkPipelineViewportStateCreateInfo viewportState{};
		viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		viewportState.viewportCount = 1;
		viewportState.scissorCount = 1;

		VkPipelineRasterizationStateCreateInfo rasterizer{};
		rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
		rasterizer.cullMode = VK_CULL_MODE_NONE;
		rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
		rasterizer.lineWidth = 1.f;

		VkPipelineMultisampleStateCreateInfo multisampling{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
		multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

		VkPipelineColorBlendAttachmentState blendAttachment{};
		blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

		VkPipelineColorBlendStateCreateInfo colorBlending{};
		colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		colorBlending.attachmentCount = 1;
		colorBlending.pAttachments = &blendAttachment;

		const std::array dynamicStates = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
		VkPipelineDynamicStateCreateInfo dynamicState{};
		dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
		dynamicState.pDynamicStates = dynamicStates.data();

		VkGraphicsPipelineCreateInfo pipelineInfo{};
		pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		pipelineInfo.stageCount = 2;
		pipelineInfo.pStages = stages;
		pipelineInfo.pVertexInputState = &vertexInput;
		pipelineInfo.pInputAssemblyState = &inputAssembly;
		pipelineInfo.pViewportState = &viewportState;
		pipelineInfo.pRasterizationState = &rasterizer;
		pipelineInfo.pMultisampleState = &multisampling;
		pipelineInfo.pColorBlendState = &colorBlending;
		pipelineInfo.pDynamicState = &dynamicState;
		pipelineInfo.layout = m_blitPipelineLayout;
		pipelineInfo.renderPass = m_swapchainRenderPass;
		pipelineInfo.subpass = 0;

		if (vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &m_blitPipeline) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: blit pipeline creation failed");
			return false;
		}
		return true;
	}

	void VulkanRHI::destroyBlitPipeline() {
		if (m_blitPipeline != VK_NULL_HANDLE) {
			vkDestroyPipeline(m_device, m_blitPipeline, nullptr);
			m_blitPipeline = VK_NULL_HANDLE;
		}
		if (m_blitPipelineLayout != VK_NULL_HANDLE) {
			vkDestroyPipelineLayout(m_device, m_blitPipelineLayout, nullptr);
			m_blitPipelineLayout = VK_NULL_HANDLE;
		}
		if (m_blitSetLayout != VK_NULL_HANDLE) {
			vkDestroyDescriptorSetLayout(m_device, m_blitSetLayout, nullptr);
			m_blitSetLayout = VK_NULL_HANDLE;
		}
		if (m_defaultSampler != VK_NULL_HANDLE) {
			vkDestroySampler(m_device, m_defaultSampler, nullptr);
			m_defaultSampler = VK_NULL_HANDLE;
		}
		for (auto& set : m_blitDescriptorSets) {
			set = VK_NULL_HANDLE;
		}
	}

	void VulkanRHI::recordPresentBlit(const VkCommandBuffer cmd, const uint32_t imageIndex) {
		auto* tex = getLive(m_textures, m_presentBlitTexture.id);
		if (!tex || !tex->view) {
			recordSwapchainClear(cmd, imageIndex);
			return;
		}

		const bool blitCompatible = m_swapchainTransferDst
			&& imageIndex < m_swapchainImages.size()
			&& tex->image
			&& tex->format == m_swapchainFormat;
		if (blitCompatible) {
			ensureTextureLayout(cmd, *tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			transitionImageLayout(cmd, m_swapchainImages[imageIndex], m_swapchainFormat,
				VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			VkImageBlit blit{};
			blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			blit.srcSubresource.layerCount = 1;
			blit.srcOffsets[1] = {
				static_cast<int32_t>((std::max)(1u, tex->desc.width)),
				static_cast<int32_t>((std::max)(1u, tex->desc.height)),
				1
			};
			blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			blit.dstSubresource.layerCount = 1;
			const int32_t dstW = static_cast<int32_t>((std::max)(1u, m_swapchainExtent.width));
			const int32_t dstH = static_cast<int32_t>((std::max)(1u, m_swapchainExtent.height));
			blit.dstOffsets[0] = { 0, dstH, 0 };
			blit.dstOffsets[1] = { dstW, 0, 1 };
			vkCmdBlitImage(cmd, tex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				m_swapchainImages[imageIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				1, &blit, VK_FILTER_NEAREST);
			transitionImageLayout(cmd, m_swapchainImages[imageIndex], m_swapchainFormat,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
			ensureTextureLayout(cmd, *tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			return;
		}

		ensureTextureLayout(cmd, *tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

		const VkDescriptorSet blitSet = m_blitDescriptorSets[m_currentFrame];
		if (m_blitPipeline == VK_NULL_HANDLE || blitSet == VK_NULL_HANDLE) {
			recordSwapchainClear(cmd, imageIndex);
			return;
		}

		auto* samplerRes = getLive(m_samplers, m_presentBlitSampler.id);
		VkSampler sampler = samplerRes ? samplerRes->sampler : m_defaultSampler;

		VkDescriptorImageInfo imageInfo{};
		imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		imageInfo.imageView = tex->sampledView ? tex->sampledView : tex->view;
		imageInfo.sampler = sampler;

		VkWriteDescriptorSet write{};
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = blitSet;
		write.dstBinding = 0;
		write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		write.descriptorCount = 1;
		write.pImageInfo = &imageInfo;
		vkUpdateDescriptorSets(m_device, 1, &write, 0, nullptr);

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

		VkViewport viewport{};
		viewport.width = static_cast<float>(m_swapchainExtent.width);
		viewport.height = static_cast<float>(m_swapchainExtent.height);
		viewport.minDepth = 0.f;
		viewport.maxDepth = 1.f;
		VkRect2D scissor{ { 0, 0 }, m_swapchainExtent };
		vkCmdSetViewport(cmd, 0, 1, &viewport);
		vkCmdSetScissor(cmd, 0, 1, &scissor);

		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_blitPipeline);
		vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_blitPipelineLayout, 0, 1, &blitSet, 0, nullptr);
		vkCmdDraw(cmd, 3, 1, 0, 0);
		vkCmdEndRenderPass(cmd);
	}

	void VulkanRHI::expandSetLayouts(const std::vector<DescriptorSetLayoutHandle>& handles, std::vector<VkDescriptorSetLayout>& out) const {
		out.clear();
		out.reserve(handles.size() * 2);
		for (const auto layoutHandle : handles) {
			const auto* layout = getLive(m_descriptorSetLayouts, layoutHandle.id);
			if (!layout) {
				// A hole, not a shift: dropped, every later set landed one index lower than its shaders declare it.
				if (m_emptySetLayout != VK_NULL_HANDLE) {
					out.push_back(m_emptySetLayout);
				}
				continue;
			}
			out.push_back(layout->layout);
		}
	}

	void VulkanRHI::checkLayout(const char* vertex, const char* fragment, const std::initializer_list<const VkShaderModuleResource*> stages,
		const std::vector<DescriptorSetLayoutHandle>& sets) const
	{
		// Without the pixel cost view's set: the RHI's own (bindPixelCost), not in the pass's layout.
		std::vector<std::vector<SpirvResource>> kept;
		kept.reserve(stages.size());
		std::vector<SpirvStage> live;
		for (const auto* stage : stages) {
			if (stage) {
				auto& resources = kept.emplace_back();
				std::copy_if(stage->resources.begin(), stage->resources.end(), std::back_inserter(resources),
					[](const SpirvResource& resource) { return resource.set != kPixelCostSet; });
				live.push_back({ stage->desc.stage, stage->desc.name.c_str(), &resources });
			}
		}
		std::vector<const DescriptorSetLayoutDesc*> descs;
		descs.reserve(sets.size());
		for (const auto handle : sets) {
			const auto* layout = getLive(m_descriptorSetLayouts, handle.id);
			descs.push_back(layout ? &layout->desc : nullptr);
		}
		const auto lines = layoutMismatches(live, descs);
		if (lines.empty()) {
			return;
		}
		std::string message;
		for (const auto& line : lines) {
			message += (message.empty() ? "" : "; ") + line;
		}
		RhiLog::error("VulkanRHI: layout mismatch: %s (pipeline %s%s%s)", message.c_str(), vertex ? vertex : "?",
			fragment ? " | " : "", fragment ? fragment : "");
	}

	void VulkanRHI::checkDraw(VkRecordedCommandList& list, const bool compute) {
		if (list.drawChecked[compute ? 1 : 0]) {
			return;
		}
		auto* gp = getLive(m_pipelines, list.pointPipeline[compute ? 1 : 0]);
		if (!gp) {
			return;
		}
		list.drawChecked[compute ? 1 : 0] = true;
		if (gp->warnedDraw) {
			return;
		}
		const auto& bound = list.bound[compute ? 1 : 0];
		// By masks first, nothing made on the way: a scene's draws each bind a material's set of their own, and missing()
		// below, sorting and searching for each, cost the main thread as much as recording the draws themselves.
		if (gp->usedMasked && bound.readable(gp->compat, gp->usedMask, [this](const uint32_t setId) {
			const auto* set = getLive(m_descriptorSets, setId);
			return set ? set->writtenMask : BoundSets::Mask{};
		})) {
			return;
		}
		// The pipeline's `complete` and `warnedDraw` are written: parts of a pass are checked on their own threads.
		std::lock_guard lock(m_drawCheckMutex);
		const auto lines = bound.missing(gp->compat, gp->used, gp->complete, [this](const uint32_t setId, const uint32_t binding) {
			// A detached copy keeps what was written (detachBoundSet), so the handle's list is the set's.
			const auto* set = getLive(m_descriptorSets, setId);
			return set && std::any_of(set->written.begin(), set->written.end(), [binding](const auto& entry) { return entry.first == binding; });
		});
		if (lines.empty()) {
			// What it reads is all there: the sets bound now need no second look until another is bound.
			for (const auto& resource : gp->used) {
				if (resource.set < BoundSets::kMaxSets) {
					gp->complete[resource.set] = bound.setAt(resource.set);
				}
			}
			return;
		}
		gp->warnedDraw = true;
		std::string message;
		for (const auto& line : lines) {
			message += (message.empty() ? "" : "; ") + line;
		}
		RhiLog::error("VulkanRHI: draw with %s: %s", gp->label ? gp->label : "a pipeline", message.c_str());
	}

	uint32_t VulkanRHI::inferFramebufferLayers(const FramebufferDesc& desc) const {
		auto layersOf = [this](const TextureHandle handle) -> uint32_t {
			const auto* tex = getLive(m_textures, handle.id);
			if (!tex) {
				return 1u;
			}
			if (tex->desc.dimension == TextureDimension::Array) {
				return (std::max)(1u, static_cast<uint32_t>(tex->desc.depth));
			}
			if (tex->desc.dimension == TextureDimension::Cube) {
				return 6u;
			}
			return 1u;
		};

		uint32_t layers = (std::max)(1u, desc.layers);
		for (const auto& color : desc.colorAttachments) {
			if (color.layer != UINT32_MAX) {
				continue;
			}
			layers = (std::max)(layers, layersOf(color.texture));
		}
		if (desc.depthStencilAttachment.has_value() && desc.depthStencilAttachment->layer == UINT32_MAX) {
			layers = (std::max)(layers, layersOf(desc.depthStencilAttachment->texture));
		}
		return layers;
	}

	bool VulkanRHI::realizeFramebuffer(VkFramebufferResource& resource, VkRenderPass vkPass) {
		if (resource.framebuffer != VK_NULL_HANDLE) {
			return true;
		}
		if (vkPass == VK_NULL_HANDLE) {
			return false;
		}

		// A texture's own view spans all its levels and its whole array, so attaching it drew into level 0 whatever level
		// was asked (a framebuffer's view may hold one level) and into every layer when one was pinned. An attachment of
		// one level, and of one layer where it pins one, gets a view of just that; it is owned here and destroyed with the
		// framebuffer.
		auto viewFor = [this, &resource](const FramebufferAttachmentDesc& att, const VkTextureResource& tex) -> VkImageView {
			const bool pinned = att.layer != UINT32_MAX && tex.desc.dimension != TextureDimension::Tex2D;
			const bool oneLevel = (std::max)(1u, tex.desc.mipLevels) == 1;
			if (!pinned && (oneLevel || tex.desc.dimension == TextureDimension::Tex3D)) {
				return tex.view;
			}
			const bool flat = pinned || tex.desc.dimension == TextureDimension::Tex2D;
			VkImageViewCreateInfo viewInfo{};
			viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
			viewInfo.image = tex.image;
			viewInfo.viewType = flat ? VK_IMAGE_VIEW_TYPE_2D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
			viewInfo.format = tex.format;
			viewInfo.subresourceRange.aspectMask = aspectMaskForFormat(tex.format);
			viewInfo.subresourceRange.baseMipLevel = att.mipLevel;
			viewInfo.subresourceRange.levelCount = 1;
			viewInfo.subresourceRange.baseArrayLayer = pinned ? att.layer : 0u;
			viewInfo.subresourceRange.layerCount = flat ? 1u
				: tex.desc.dimension == TextureDimension::Cube ? 6u : (std::max)(1u, tex.desc.depth);
			VkImageView view = VK_NULL_HANDLE;
			if (vkCreateImageView(m_device, &viewInfo, nullptr, &view) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkCreateImageView failed for layer %u", att.layer);
				return tex.view;
			}
			resource.ownedViews.push_back(view);
			return view;
		};

		std::vector<VkImageView> attachments;
		attachments.reserve(resource.desc.colorAttachments.size() + 1);
		for (const auto& color : resource.desc.colorAttachments) {
			const auto* tex = getLive(m_textures, color.texture.id);
			if (!tex || !tex->view) {
				RhiLog::fatal("VulkanRHI: invalid color attachment texture");
				return false;
			}
			attachments.push_back(viewFor(color, *tex));
		}
		if (resource.desc.depthStencilAttachment.has_value()) {
			const auto* tex = getLive(m_textures, resource.desc.depthStencilAttachment->texture.id);
			if (!tex || !tex->view) {
				RhiLog::fatal("VulkanRHI: invalid depth attachment texture");
				return false;
			}
			attachments.push_back(viewFor(*resource.desc.depthStencilAttachment, *tex));
		}
		if (resource.desc.shadingRate.has_value() && m_shadingRateTexel > 0) {
			const auto* tex = getLive(m_textures, resource.desc.shadingRate->texture.id);
			if (!tex || !tex->view) {
				RhiLog::fatal("VulkanRHI: invalid rate image");
				return false;
			}
			attachments.push_back(tex->view);
		}

		VkFramebufferCreateInfo framebufferInfo{};
		framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
		framebufferInfo.renderPass = vkPass;
		framebufferInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
		framebufferInfo.pAttachments = attachments.data();
		framebufferInfo.width = (std::max)(1u, resource.desc.width);
		framebufferInfo.height = (std::max)(1u, resource.desc.height);
		framebufferInfo.layers = inferFramebufferLayers(resource.desc);

		if (vkCreateFramebuffer(m_device, &framebufferInfo, nullptr, &resource.framebuffer) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateFramebuffer failed");
			return false;
		}
		resource.vkRenderPass = vkPass;
		return true;
	}

	RenderPassHandle VulkanRHI::synthesizeGraphicsRenderPass(const GraphicsPipelineDesc& desc) {
		RenderPassDesc rpDesc;
		const bool depthOnly = desc.depthStencilState.depthTest && desc.depthStencilState.depthWrite
			&& desc.cullMode == CullMode::Front && !desc.blend.enabled;
		if (depthOnly) {
			rpDesc.hasDepthStencil = true;
			rpDesc.depthAttachment.loadOp = AttachmentLoadOp::Clear;
			rpDesc.depthAttachment.storeOp = AttachmentStoreOp::Store;
			rpDesc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
		}
		else {
			rpDesc.colorAttachmentCount = 1;
			rpDesc.colorAttachments[0].loadOp = AttachmentLoadOp::Load;
			rpDesc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
			rpDesc.colorAttachments[0].format = TextureFormat::RGBA8;
			if (desc.depthStencilState.depthTest) {
				rpDesc.hasDepthStencil = true;
				rpDesc.depthAttachment.loadOp = AttachmentLoadOp::Load;
				rpDesc.depthAttachment.storeOp = AttachmentStoreOp::Store;
				rpDesc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT24;
			}
		}
		rpDesc.sampleCount = desc.sampleCount;
		return createRenderPass(rpDesc);
	}

	static std::string spvNameOf(const std::string& name) {
		const auto pos = name.find_last_of("/\\");
		return pos == std::string::npos ? name : name.substr(pos + 1);
	}

	ShaderModuleHandle VulkanRHI::createShaderModule(const ShaderModuleDesc& desc) {
		std::shared_lock made(m_pipelinesMutex);
		const std::string spvName = spvNameOf(desc.name);
		const bool together = onDeviceThread() && m_together;
		{
			std::lock_guard lock(m_shadersMutex);
			const auto shared = [&](const auto& byName) -> ShaderModuleHandle {
				const auto it = byName.find(spvName);
				auto* shader = it != byName.end() ? getLive(m_shaders, it->second.id) : nullptr;
				if (!shader) {
					return {};
				}
				++shader->refs;
				return it->second;
			};
			if (const auto one = shared(m_shaderByName)) {
				return one;
			}
			if (together) {
				if (const auto one = shared(m_asked.byName)) {
					return one;
				}
			}
		}
		VkShaderModuleResource resource{};
		resource.refs = 1;
		ShaderModuleHandle handle{};
		if (together) {
			resource.desc = { desc.stage, desc.name, {} };
			handle.id = storeResource(m_shaders, std::move(resource));
			m_asked.modules.push_back(handle);
			m_asked.texts.push_back(desc.source);
			m_asked.byName[spvName] = handle;
			return handle;
		}
		if (!buildShaderModule(desc.stage, desc.name, desc.source, resource)) {
			return {};
		}
		handle.id = storeResource(m_shaders, std::move(resource));
		std::lock_guard lock(m_shadersMutex);
		m_shaderByName[spvName] = handle;
		return handle;
	}

	bool VulkanRHI::buildShaderModule(const ShaderStage stage, const std::string& name, const std::string& text, VkShaderModuleResource& out) {
		const auto code = compileShader(stage, name, text);
		if (code.empty()) {
			RhiLog::fatal("VulkanRHI: shader %s did not compile", name.c_str());
			return false;
		}
		out.module = createVkShaderModule(m_device, code);
		out.desc = { stage, name, {} };
		out.text = shaderTextKey(text);
		auto reflection = reflectSpirv(code);
		if (!reflection.ok) {
			RhiLog::error("VulkanRHI: cannot read the bindings of %s", name.c_str());
		}
		out.resources = std::move(reflection.resources);
		out.inputLocations = std::move(reflection.inputLocations);
		out.inputsKnown = reflection.ok;
		return true;
	}

	void VulkanRHI::makeTogether(const std::function<void()>& make) {
		// What the driver takes as each pipeline is made is told apart only made one by one (VulkanMemoryReport).
		if (!onDeviceThread() || m_together || m_memoryReport) {
			make();
			return;
		}
		m_together = true;
		make();
		m_together = false;
		makeAsked();
	}

	void VulkanRHI::makeAsked() {
		if (m_asked.modules.empty() && m_asked.pipelines.empty()) {
			return;
		}
		const auto asked = std::exchange(m_asked, {});
		const RhiHost* h = host();
		const auto sideBySide = [h](const size_t count, const std::function<void(size_t)>& f) {
			h ? h->sideBySide(count, f) : RhiHost::oneByOne(count, f);
		};
		// Each filled in where it lies, which nobody but this reads yet.
		sideBySide(asked.modules.size(), [&](const size_t i) {
			std::shared_lock made(m_pipelinesMutex);
			auto* shader = getLive(m_shaders, asked.modules[i].id);
			const auto name = shader->desc.name;
			buildShaderModule(shader->desc.stage, name, asked.texts[i], *shader);
		});
		{
			std::lock_guard lock(m_shadersMutex);
			for (const auto& [name, handle] : asked.byName) {
				// One that did not compile is nobody's to share: asked for again, it is tried again.
				if (getLive(m_shaders, handle.id)->module != VK_NULL_HANDLE) {
					m_shaderByName[name] = handle;
				}
			}
		}
		sideBySide(asked.pipelines.size(), [&](const size_t i) {
			std::shared_lock made(m_pipelinesMutex);
			auto* pipeline = getLive(m_pipelines, asked.pipelines[i].id);
			VkGraphicsPipelineResource built{};
			if (!(pipeline->isCompute ? buildComputePipeline(pipeline->computeDesc, built) : buildGraphicsPipeline(pipeline->desc, built))) {
				pipeline->asked = false;
				return;
			}
			built.generation = pipeline->generation;
			*pipeline = std::move(built);
		});
	}

	VkGraphicsPipelineResource* VulkanRHI::pipelineToUse(const PipelineHandle pipeline) {
		auto* gp = getLive(m_pipelines, pipeline.id);
		if (gp && gp->asked) {
			makeAsked();
		}
		return gp;
	}

	RenderHardwareInterface::PipelineMade VulkanRHI::pipelineMade(const PipelineHandle pipeline) const {
		const auto* gp = getLive(m_pipelines, pipeline.id);
		return gp && gp->asked ? PipelineMade::Pending : gp && gp->pipeline != VK_NULL_HANDLE ? PipelineMade::Made : PipelineMade::Failed;
	}

	void VulkanRHI::destroyShaderModule(const ShaderModuleHandle handle) {
		if (!onDeviceThread()) {
			post([this, handle] { destroyShaderModule(handle); });
			return;
		}
		drainPosted();
		makeAsked();
		std::lock_guard lock(m_shadersMutex);
		auto* shader = getLive(m_shaders, handle.id);
		if (!shader || --shader->refs > 0) {
			return;
		}
		if (const auto it = m_shaderByName.find(spvNameOf(shader->desc.name)); it != m_shaderByName.end() && it->second.id == handle.id) {
			m_shaderByName.erase(it);
		}
		if (shader->module != VK_NULL_HANDLE) {
			retire([device = m_device, module = shader->module] { vkDestroyShaderModule(device, module, nullptr); });
		}
		recycleResource(m_shaders, handle.id);
	}

	// `keepsRest`: a pass over a part of its framebuffer, which clears that part and leaves the rest as it was. An
	// attachment whose layout is not told (UNDEFINED) has nothing of it kept, outside the pass's area too: NVIDIA keeps it
	// all the same, Intel does not. The two are compatible: a framebuffer and a pipeline of one serve the other.
	VkRenderPass VulkanRHI::makeRenderPass(const RenderPassDesc& desc, const bool keepsRest) {
		std::vector<VkAttachmentDescription> attachments;
		std::vector<VkAttachmentReference> colorRefs;
		attachments.reserve(desc.colorAttachmentCount + (desc.hasDepthStencil ? 1u : 0u));
		colorRefs.reserve(desc.colorAttachmentCount);

		for (uint32_t i = 0; i < desc.colorAttachmentCount; ++i) {
			const auto& src = desc.colorAttachments[i];
			VkAttachmentDescription attachment{};
			attachment.format = vkFormatOf(src.format);
			attachment.samples = toVkSampleCount(desc.sampleCount);
			attachment.loadOp = toVkLoadOp(src.loadOp);
			attachment.storeOp = toVkStoreOp(src.storeOp);
			attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			attachment.initialLayout = keepsRest || src.loadOp == AttachmentLoadOp::Load
				? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				: VK_IMAGE_LAYOUT_UNDEFINED;
			attachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			attachments.push_back(attachment);

			VkAttachmentReference ref{};
			ref.attachment = i;
			ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			colorRefs.push_back(ref);
		}

		VkAttachmentReference depthRef{};
		const VkAttachmentReference* depthRefPtr = nullptr;
		if (desc.hasDepthStencil) {
			VkAttachmentDescription depthAttachment{};
			depthAttachment.format = vkFormatOf(desc.depthAttachment.format);
			depthAttachment.samples = toVkSampleCount(desc.sampleCount);
			depthAttachment.loadOp = toVkLoadOp(desc.depthAttachment.loadOp);
			depthAttachment.storeOp = toVkStoreOp(desc.depthAttachment.storeOp);
			depthAttachment.stencilLoadOp = desc.depthAttachment.hasStencil ? depthAttachment.loadOp : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			depthAttachment.stencilStoreOp = desc.depthAttachment.hasStencil ? depthAttachment.storeOp : VK_ATTACHMENT_STORE_OP_DONT_CARE;
			depthAttachment.initialLayout = keepsRest || desc.depthAttachment.loadOp == AttachmentLoadOp::Load
				? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				: VK_IMAGE_LAYOUT_UNDEFINED;
			depthAttachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			depthRef.attachment = desc.colorAttachmentCount;
			depthRef.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
			attachments.push_back(depthAttachment);
			depthRefPtr = &depthRef;
		}

		VkSubpassDescription subpass{};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = static_cast<uint32_t>(colorRefs.size());
		subpass.pColorAttachments = colorRefs.empty() ? nullptr : colorRefs.data();
		subpass.pDepthStencilAttachment = depthRefPtr;

		std::array<VkSubpassDependency, 2> dependencies{};
		// Same dependency masks for Load and Clear so overlay RPs (Load on Final)
		// stay compatible with the framebuffer created from the Clear pass.
		dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
		dependencies[0].dstSubpass = 0;
		dependencies[0].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
		dependencies[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
			| VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		// A rate image drawn anew (GeometryPass's) only once the passes that read it as rates are done with it.
		if (m_shadingRateTexel > 0) {
			dependencies[0].srcStageMask |= VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
		}
		dependencies[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
			| VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
		dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
			| VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
			| VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

		dependencies[1].srcSubpass = 0;
		dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
		dependencies[1].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
		dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
			| VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
		dependencies[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
		dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		dependencies[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

		VkRenderPassCreateInfo renderPassInfo{};
		renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
		renderPassInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
		renderPassInfo.pAttachments = attachments.data();
		renderPassInfo.subpassCount = 1;
		renderPassInfo.pSubpasses = &subpass;
		renderPassInfo.dependencyCount = static_cast<uint32_t>(dependencies.size());
		renderPassInfo.pDependencies = dependencies.data();

		VkRenderPass made = VK_NULL_HANDLE;
		if (desc.shadingRate && m_shadingRateTexel > 0) {
			// With a rate image after the other attachments: the same pass in the structs that can say so.
			std::vector<VkAttachmentDescription2> attachments2;
			for (const auto& a : attachments) {
				VkAttachmentDescription2 d{ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2 };
				d.flags = a.flags;
				d.format = a.format;
				d.samples = a.samples;
				d.loadOp = a.loadOp;
				d.storeOp = a.storeOp;
				d.stencilLoadOp = a.stencilLoadOp;
				d.stencilStoreOp = a.stencilStoreOp;
				d.initialLayout = a.initialLayout;
				d.finalLayout = a.finalLayout;
				attachments2.push_back(d);
			}
			VkAttachmentDescription2 rateImage{ VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2 };
			rateImage.format = VK_FORMAT_R8_UINT;
			rateImage.samples = VK_SAMPLE_COUNT_1_BIT;
			rateImage.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			rateImage.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
			rateImage.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
			rateImage.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
			rateImage.initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			rateImage.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			attachments2.push_back(rateImage);
			auto ref2 = [](const VkAttachmentReference& r) {
				VkAttachmentReference2 out{ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
				out.attachment = r.attachment;
				out.layout = r.layout;
				return out;
			};
			std::vector<VkAttachmentReference2> colorRefs2;
			for (const auto& r : colorRefs) {
				colorRefs2.push_back(ref2(r));
			}
			VkAttachmentReference2 depthRef2 = ref2(depthRef);
			VkAttachmentReference2 rateRef{ VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2 };
			rateRef.attachment = static_cast<uint32_t>(attachments2.size() - 1);
			rateRef.layout = VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR;
			VkFragmentShadingRateAttachmentInfoKHR rateInfo{ VK_STRUCTURE_TYPE_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR };
			rateInfo.pFragmentShadingRateAttachment = &rateRef;
			rateInfo.shadingRateAttachmentTexelSize = { m_shadingRateTexel, m_shadingRateTexel };
			VkSubpassDescription2 subpass2{ VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2 };
			subpass2.pNext = &rateInfo;
			subpass2.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
			subpass2.colorAttachmentCount = static_cast<uint32_t>(colorRefs2.size());
			subpass2.pColorAttachments = colorRefs2.empty() ? nullptr : colorRefs2.data();
			subpass2.pDepthStencilAttachment = depthRefPtr ? &depthRef2 : nullptr;
			std::array<VkSubpassDependency2, 2> dependencies2{};
			for (size_t i = 0; i < dependencies.size(); ++i) {
				auto& d = dependencies2[i];
				d.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
				d.srcSubpass = dependencies[i].srcSubpass;
				d.dstSubpass = dependencies[i].dstSubpass;
				d.srcStageMask = dependencies[i].srcStageMask;
				d.dstStageMask = dependencies[i].dstStageMask;
				d.srcAccessMask = dependencies[i].srcAccessMask;
				d.dstAccessMask = dependencies[i].dstAccessMask;
				d.dependencyFlags = dependencies[i].dependencyFlags;
			}
			// The rate image, drawn by a pass before, read as the rates.
			dependencies2[0].dstStageMask |= VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
			dependencies2[0].dstAccessMask |= VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
			VkRenderPassCreateInfo2 info2{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2 };
			info2.attachmentCount = static_cast<uint32_t>(attachments2.size());
			info2.pAttachments = attachments2.data();
			info2.subpassCount = 1;
			info2.pSubpasses = &subpass2;
			info2.dependencyCount = static_cast<uint32_t>(dependencies2.size());
			info2.pDependencies = dependencies2.data();
			if (vkCreateRenderPass2(m_device, &info2, nullptr, &made) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: createRenderPass with a rate image failed");
			}
		}
		else if (vkCreateRenderPass(m_device, &renderPassInfo, nullptr, &made) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: createRenderPass failed");
		}
		return made;
	}

	RenderPassHandle VulkanRHI::createRenderPass(const RenderPassDesc& desc) {
		VkRenderPassResource resource{};
		resource.desc = desc;
		resource.live = true;
		resource.renderPass = makeRenderPass(desc, false);
		RenderPassHandle handle{};
		handle.id = storeResource(m_renderPasses, std::move(resource));
		return handle;
	}

	void VulkanRHI::destroyRenderPass(const RenderPassHandle renderPass) {
		if (!onDeviceThread()) {
			post([this, renderPass] { destroyRenderPass(renderPass); });
			return;
		}
		drainPosted();
		makeAsked();
		if (auto* pass = getLive(m_renderPasses, renderPass.id)) {
			if (pass->renderPass != VK_NULL_HANDLE) {
				retire([device = m_device, vkPass = pass->renderPass, keeps = pass->keepsRest] {
					vkDestroyRenderPass(device, vkPass, nullptr);
					vkDestroyRenderPass(device, keeps, nullptr);
				});
			}
			recycleResource(m_renderPasses, renderPass.id);
		}
	}

	FramebufferHandle VulkanRHI::createFramebuffer(const FramebufferDesc& desc) {
		VkFramebufferResource resource{};
		resource.desc = desc;
		resource.desc.layers = inferFramebufferLayers(desc);
		resource.live = true;

		if (const auto* pass = getLive(m_renderPasses, desc.renderPass.id)) {
			if (!realizeFramebuffer(resource, pass->renderPass)) {
				return {};
			}
		}

		FramebufferHandle handle{};
		handle.id = storeResource(m_framebuffers, std::move(resource));
		return handle;
	}

	void VulkanRHI::destroyFramebuffer(const FramebufferHandle framebuffer) {
		if (!onDeviceThread()) {
			post([this, framebuffer] { destroyFramebuffer(framebuffer); });
			return;
		}
		drainPosted();
		if (auto* fb = getLive(m_framebuffers, framebuffer.id)) {
			retire([device = m_device, vkFramebuffer = fb->framebuffer, views = std::move(fb->ownedViews)] {
				if (vkFramebuffer != VK_NULL_HANDLE) {
					vkDestroyFramebuffer(device, vkFramebuffer, nullptr);
				}
				for (VkImageView view : views) {
					vkDestroyImageView(device, view, nullptr);
				}
			});
			fb->ownedViews.clear();
			if (fb->ownedRenderPass) {
				destroyRenderPass(fb->ownedRenderPass);
			}
			recycleResource(m_framebuffers, framebuffer.id);
		}
	}

	PipelineHandle VulkanRHI::createGraphicsPipeline(const GraphicsPipelineDesc& desc) {
		std::shared_lock made(m_pipelinesMutex);
		VkGraphicsPipelineResource resource{};
		const bool together = onDeviceThread() && m_together;
		if (together) {
			resource.desc = desc;
			resource.asked = true;
		}
		else if (!buildGraphicsPipeline(desc, resource)) {
			return {};
		}
		PipelineHandle handle{};
		handle.id = storeResource(m_pipelines, std::move(resource));
		if (together) {
			m_asked.pipelines.push_back(handle);
		}
		return handle;
	}

	bool VulkanRHI::buildGraphicsPipeline(const GraphicsPipelineDesc& desc, VkGraphicsPipelineResource& out) {
		const auto* vert = getLive(m_shaders, desc.shaders.vertex.id);
		const auto* frag = getLive(m_shaders, desc.shaders.fragment.id);
		const auto* geom = desc.shaders.geometry.id != UINT32_MAX ? getLive(m_shaders, desc.shaders.geometry.id) : nullptr;
		const auto* tessCtrl = desc.shaders.tessControl.id != UINT32_MAX ? getLive(m_shaders, desc.shaders.tessControl.id) : nullptr;
		const auto* tessEval = desc.shaders.tessEval.id != UINT32_MAX ? getLive(m_shaders, desc.shaders.tessEval.id) : nullptr;
		// One asked for with others (makeTogether) may have not compiled.
		const auto unmade = [](const VkShaderModuleResource* shader) { return shader && shader->module == VK_NULL_HANDLE; };
		if (!vert || !frag || unmade(vert) || unmade(frag) || unmade(geom) || unmade(tessCtrl) || unmade(tessEval)) {
			RhiLog::fatal("VulkanRHI: createGraphicsPipeline requires vertex/fragment shaders");
			return false;
		}

		GraphicsPipelineDesc local = desc;
		RenderPassHandle ownedRp{};
		const auto* renderPass = getLive(m_renderPasses, local.renderPass.id);
		if (!renderPass) {
			ownedRp = synthesizeGraphicsRenderPass(local);
			local.renderPass = ownedRp;
			renderPass = getLive(m_renderPasses, local.renderPass.id);
		}
		if (!renderPass) {
			RhiLog::fatal("VulkanRHI: createGraphicsPipeline requires renderPass");
			return false;
		}

		std::vector<VkDescriptorSetLayout> setLayouts;
		expandSetLayouts(local.descriptorSetLayouts, setLayouts);
		checkLayout(vert->desc.name.c_str(), frag->desc.name.c_str(), { vert, tessCtrl, tessEval, geom, frag }, local.descriptorSetLayouts);
		// A fragment shader timed for the pixel cost view (Render::PixelCost) declares its set: past the pass's, empty sets
		// between.
		const bool pixelCost = std::any_of(frag->resources.begin(), frag->resources.end(),
			[](const SpirvResource& resource) { return resource.set == kPixelCostSet; });
		if (pixelCost) {
			if (setLayouts.size() > kPixelCostSet) {
				RhiLog::error("VulkanRHI: %s has a set %u of its own: no pixel cost", frag->desc.name.c_str(), kPixelCostSet);
			}
			else {
				while (setLayouts.size() < kPixelCostSet) {
					setLayouts.push_back(m_emptySetLayout);
				}
				setLayouts.push_back(pixelCostLayout());
			}
		}
		// What the draw check compares: the layout's compat ids and what its stages read.
		std::vector<const DescriptorSetLayoutDesc*> layoutDescs;
		layoutDescs.reserve(local.descriptorSetLayouts.size());
		for (const auto handle : local.descriptorSetLayouts) {
			const auto* layout = getLive(m_descriptorSetLayouts, handle.id);
			layoutDescs.push_back(layout ? &layout->desc : nullptr);
		}
		auto compat = [&] {
			std::lock_guard lock(m_layoutCompatMutex);
			return m_layoutCompat.idsOf(layoutDescs, desc.pushConstantSize, desc.pushConstantStages);
		}();
		auto used = usedResources({ vert, tessCtrl, tessEval, geom, frag });

		VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
		{
			VkPushConstantRange pushRange{};
			if (desc.pushConstantSize > 0) {
				pushRange.stageFlags = toVkShaderStage(desc.pushConstantStages);
				pushRange.offset = 0;
				pushRange.size = desc.pushConstantSize;
			}

			VkPipelineLayoutCreateInfo layoutInfo{};
			layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			layoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
			layoutInfo.pSetLayouts = setLayouts.empty() ? nullptr : setLayouts.data();
			layoutInfo.pushConstantRangeCount = desc.pushConstantSize > 0 ? 1u : 0u;
			layoutInfo.pPushConstantRanges = desc.pushConstantSize > 0 ? &pushRange : nullptr;
			if (vkCreatePipelineLayout(m_device, &layoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS) {
				if (ownedRp) {
					destroyRenderPass(ownedRp);
				}
				RhiLog::fatal("VulkanRHI: pipeline layout creation failed");
				return false;
			}
		}

		std::vector<VkVertexInputBindingDescription> bindings(desc.layout.bindings.size());
		for (size_t i = 0; i < desc.layout.bindings.size(); ++i) {
			bindings[i].binding = desc.layout.bindings[i].binding;
			bindings[i].stride = desc.layout.bindings[i].stride;
			bindings[i].inputRate = desc.layout.bindings[i].inputRate == VertexInputRate::PerInstance
				? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
		}

		// The attributes the vertex shader reads: one the layout names past them is left out, as OpenGL and Direct3D
		// leave it unread (a shared vertex layout, a shader that needs fewer of its streams).
		std::vector<VkVertexInputAttributeDescription> attributes;
		attributes.reserve(desc.layout.attributes.size());
		for (const auto& attr : desc.layout.attributes) {
			if (vert->inputsKnown && !std::binary_search(vert->inputLocations.begin(), vert->inputLocations.end(), attr.location)) {
				continue;
			}
			VkVertexInputAttributeDescription attribute{};
			attribute.location = attr.location;
			attribute.binding = attr.binding;
			attribute.format = vertexFormatToVk(attr.format);
			attribute.offset = attr.offset;
			attributes.push_back(attribute);
		}

		VkPipelineVertexInputStateCreateInfo vertexInput{};
		vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
		vertexInput.vertexBindingDescriptionCount = static_cast<uint32_t>(bindings.size());
		vertexInput.pVertexBindingDescriptions = bindings.empty() ? nullptr : bindings.data();
		vertexInput.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
		vertexInput.pVertexAttributeDescriptions = attributes.empty() ? nullptr : attributes.data();

		VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
		inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
		const bool useTess = tessEval != nullptr;
		inputAssembly.topology = useTess ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : toVkTopology(desc.topology);

		VkPipelineTessellationStateCreateInfo tessellation{};
		tessellation.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
		tessellation.patchControlPoints = (std::max)(1u, desc.patchControlPoints);
		// The domain's origin at the lower left, as OpenGL has it: a shader's `ccw` then makes triangles wound as their
		// patch is on both backends. At Vulkan's own upper left they came out wound the other way, and what culls by the
		// winding (a shadow caster's front faces) culled the wrong side of a tessellated mesh.
		VkPipelineTessellationDomainOriginStateCreateInfo domainOrigin{};
		domainOrigin.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO;
		domainOrigin.domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT;
		tessellation.pNext = &domainOrigin;

		VkPipelineViewportStateCreateInfo viewportState{};
		viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		viewportState.viewportCount = 1;
		viewportState.scissorCount = 1;
		VkPipelineViewportDepthClipControlCreateInfoEXT clipControl{};
		// Clip depth 0..1 as it is where its pass says so (RenderPassDepthAttachmentDesc::clipZeroToOne), else OpenGL's -1..1.
		const bool clipZeroToOne = renderPass->desc.hasDepthStencil && renderPass->desc.depthAttachment.clipZeroToOne;
		if (m_negativeOneToOneDepth && !clipZeroToOne) {
			clipControl.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT;
			clipControl.negativeOneToOne = VK_TRUE;
			viewportState.pNext = &clipControl;
		}

		VkPipelineRasterizationStateCreateInfo rasterizer{};
		rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
		rasterizer.polygonMode = toVkPolygonMode(desc.fillMode);
		rasterizer.cullMode = toVkCullMode(desc.cullMode);
		rasterizer.frontFace = toVkFrontFace(desc.frontFace);
		rasterizer.lineWidth = 1.f;
		rasterizer.depthBiasEnable = toVkBool(desc.depthBias);

		VkPipelineMultisampleStateCreateInfo multisampling{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
		multisampling.rasterizationSamples = toVkSampleCount(renderPass->desc.sampleCount);

		VkPipelineDepthStencilStateCreateInfo depthStencil{};
		depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
		// By the rule every backend keeps (depthRule): a depth written with no test is a test that always passes.
		const DepthRule depth = depthRule(desc.depthStencilState);
		depthStencil.depthTestEnable = toVkBool(depth.test);
		depthStencil.depthWriteEnable = toVkBool(depth.write);
		depthStencil.depthCompareOp = toVkCompareOp(depth.compare);
		if (const auto& stencil = desc.depthStencilState.stencil; stencil.enabled) {
			depthStencil.stencilTestEnable = VK_TRUE;
			depthStencil.front.failOp = toVkStencilOp(stencil.failOp);
			depthStencil.front.passOp = toVkStencilOp(stencil.passOp);
			depthStencil.front.depthFailOp = toVkStencilOp(stencil.depthFailOp);
			depthStencil.front.compareOp = toVkCompareOp(stencil.compareOp);
			depthStencil.front.compareMask = stencil.compareMask;
			depthStencil.front.writeMask = stencil.writeMask;
			depthStencil.front.reference = stencil.reference;
			depthStencil.back = depthStencil.front;
		}

		VkPipelineColorBlendAttachmentState blendAttachment{};
		blendAttachment.blendEnable = toVkBool(desc.blend.enabled);
		blendAttachment.srcColorBlendFactor = toVkBlendFactor(desc.blend.srcColor);
		blendAttachment.dstColorBlendFactor = toVkBlendFactor(desc.blend.dstColor);
		blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
		blendAttachment.srcAlphaBlendFactor = toVkBlendFactor(desc.blend.srcAlpha.value_or(desc.blend.srcColor));
		blendAttachment.dstAlphaBlendFactor = toVkBlendFactor(desc.blend.dstAlpha.value_or(desc.blend.dstColor));
		blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
		blendAttachment.colorWriteMask = desc.colorWrite
			? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT : 0;

		// Must match the render pass subpass (0 for depth-only CSM). Forcing 1 breaks
		// vkCreateGraphicsPipelines / produces a pipeline that cannot draw into layered depth FBOs.
		const uint32_t colorAttachmentCount = renderPass->desc.colorAttachmentCount;
		std::vector<VkPipelineColorBlendAttachmentState> blendAttachments(
			colorAttachmentCount, blendAttachment);

		VkPipelineColorBlendStateCreateInfo colorBlending{};
		colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
		colorBlending.attachmentCount = colorAttachmentCount;
		colorBlending.pAttachments = colorAttachmentCount ? blendAttachments.data() : nullptr;

		std::vector<VkDynamicState> dynamicStates = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
		if (desc.depthBias) {
			dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
		}
		VkPipelineDynamicStateCreateInfo dynamicState{};
		dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamicState.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
		dynamicState.pDynamicStates = dynamicStates.data();

		std::vector<VkPipelineShaderStageCreateInfo> stages;
		stages.reserve(5u);
		{
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_VERTEX_BIT;
			stage.module = vert->module;
			stage.pName = "main";
			stages.push_back(stage);
		}
		if (tessCtrl) {
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
			stage.module = tessCtrl->module;
			stage.pName = "main";
			stages.push_back(stage);
		}
		if (tessEval) {
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
			stage.module = tessEval->module;
			stage.pName = "main";
			stages.push_back(stage);
		}
		if (geom) {
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
			stage.module = geom->module;
			stage.pName = "main";
			stages.push_back(stage);
		}
		{
			VkPipelineShaderStageCreateInfo stage{};
			stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
			stage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
			stage.module = frag->module;
			stage.pName = "main";
			stages.push_back(stage);
		}

		VkGraphicsPipelineCreateInfo pipelineInfo{};
		pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		pipelineInfo.stageCount = static_cast<uint32_t>(stages.size());
		pipelineInfo.pStages = stages.data();
		pipelineInfo.pVertexInputState = &vertexInput;
		pipelineInfo.pInputAssemblyState = &inputAssembly;
		pipelineInfo.pTessellationState = useTess ? &tessellation : nullptr;
		pipelineInfo.pViewportState = &viewportState;
		pipelineInfo.pRasterizationState = &rasterizer;
		pipelineInfo.pMultisampleState = &multisampling;
		pipelineInfo.pDepthStencilState = &depthStencil;
		pipelineInfo.pColorBlendState = &colorBlending;
		pipelineInfo.pDynamicState = &dynamicState;
		pipelineInfo.layout = pipelineLayout;
		pipelineInfo.renderPass = renderPass->renderPass;
		pipelineInfo.subpass = desc.subpassIndex;
		// Coarsely shaded: each block at its rate image's rate (the attachment's, the second combiner), a pixel a
		// fragment by the pipeline's own; in a pass without a rate image a pixel a fragment.
		VkPipelineFragmentShadingRateStateCreateInfoKHR coarse{ VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR };
		if (desc.coarseShading && m_shadingRateTexel > 0 && renderPass->desc.shadingRate) {
			coarse.fragmentSize = { 1, 1 };
			coarse.combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
			coarse.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
			pipelineInfo.pNext = &coarse;
		}

		out = {};
		out.desc = local;
		out.label = pipelineLabel(vert->desc.name, frag->desc.name);
		out.ownedRenderPass = ownedRp;
		out.layout = pipelineLayout;
		out.setCount = static_cast<uint32_t>(setLayouts.size());
		out.pixelCost = pixelCost && setLayouts.size() == kPixelCostSet + 1;
		out.compat = std::move(compat);
		out.used = std::move(used);
		out.usedMasked = BoundSets::usedMasks(out.used, out.usedMask);
		out.complete.fill(BoundSets::kNone);
		out.live = true;
		pipelineInfo.flags |= VulkanVkUtil::pipelineStatisticsFlags();
		VulkanVkUtil::setPipelineBeingMade(out.label);
		// No cache of ours: the driver keeps its own on the disk, and one of ours held every pipeline a second time in RAM.
		const uint64_t before = m_memoryReport ? gpuMemory().taken : 0;
		const VkResult made = vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &out.pipeline);
		if (m_memoryReport) {
			m_memoryReport->pipelineMade(out.label, before, gpuMemory().taken);
		}
		VulkanVkUtil::setPipelineBeingMade(nullptr);
		if (made != VK_SUCCESS) {
			vkDestroyPipelineLayout(m_device, pipelineLayout, nullptr);
			if (ownedRp) {
				destroyRenderPass(ownedRp);
			}
			RhiLog::fatal("VulkanRHI: vkCreateGraphicsPipelines failed for %s", vert->desc.name.c_str());
			return false;
		}
		VulkanVkUtil::pipelineStatisticsWrite(m_device, out.pipeline, out.label);
		return true;
	}

	PipelineHandle VulkanRHI::createComputePipeline(const ComputePipelineDesc& desc) {
		std::shared_lock made(m_pipelinesMutex);
		VkGraphicsPipelineResource resource{};
		const bool together = onDeviceThread() && m_together;
		if (together) {
			resource.computeDesc = desc;
			resource.isCompute = true;
			resource.asked = true;
		}
		else if (!buildComputePipeline(desc, resource)) {
			return {};
		}
		PipelineHandle handle{};
		handle.id = storeResource(m_pipelines, std::move(resource));
		if (together) {
			m_asked.pipelines.push_back(handle);
		}
		return handle;
	}

	bool VulkanRHI::buildComputePipeline(const ComputePipelineDesc& desc, VkGraphicsPipelineResource& out) {
		const auto* compute = getLive(m_shaders, desc.compute.id);
		if (!compute || compute->module == VK_NULL_HANDLE) {
			RhiLog::fatal("VulkanRHI: createComputePipeline requires compute shader");
			return false;
		}

		std::vector<VkDescriptorSetLayout> setLayouts;
		expandSetLayouts(desc.descriptorSetLayouts, setLayouts);
		checkLayout(compute->desc.name.c_str(), nullptr, { compute }, desc.descriptorSetLayouts);
		std::vector<const DescriptorSetLayoutDesc*> layoutDescs;
		layoutDescs.reserve(desc.descriptorSetLayouts.size());
		for (const auto handle : desc.descriptorSetLayouts) {
			const auto* layout = getLive(m_descriptorSetLayouts, handle.id);
			layoutDescs.push_back(layout ? &layout->desc : nullptr);
		}
		auto compat = [&] {
			std::lock_guard lock(m_layoutCompatMutex);
			return m_layoutCompat.idsOf(layoutDescs, desc.pushConstantSize, ShaderStage::Compute);
		}();
		auto used = usedResources({ compute });

		VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
		{
			const VkPushConstantRange pushRange{ VK_SHADER_STAGE_COMPUTE_BIT, 0, desc.pushConstantSize };
			VkPipelineLayoutCreateInfo layoutInfo{};
			layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
			layoutInfo.setLayoutCount = static_cast<uint32_t>(setLayouts.size());
			layoutInfo.pSetLayouts = setLayouts.empty() ? nullptr : setLayouts.data();
			layoutInfo.pushConstantRangeCount = desc.pushConstantSize > 0 ? 1u : 0u;
			layoutInfo.pPushConstantRanges = desc.pushConstantSize > 0 ? &pushRange : nullptr;
			if (vkCreatePipelineLayout(m_device, &layoutInfo, nullptr, &pipelineLayout) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: compute pipeline layout creation failed");
				return false;
			}
		}

		VkPipelineShaderStageCreateInfo stage{};
		stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		stage.module = compute->module;
		stage.pName = "main";

		VkComputePipelineCreateInfo pipelineInfo{};
		pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
		pipelineInfo.stage = stage;
		pipelineInfo.layout = pipelineLayout;

		out = {};
		out.computeDesc = desc;
		out.label = pipelineLabel(compute->desc.name);
		out.layout = pipelineLayout;
		out.isCompute = true;
		out.setCount = static_cast<uint32_t>(setLayouts.size());
		out.compat = std::move(compat);
		out.used = std::move(used);
		out.usedMasked = BoundSets::usedMasks(out.used, out.usedMask);
		out.complete.fill(BoundSets::kNone);
		out.live = true;
		pipelineInfo.flags |= VulkanVkUtil::pipelineStatisticsFlags();
		VulkanVkUtil::setPipelineBeingMade(out.label);
		const uint64_t before = m_memoryReport ? gpuMemory().taken : 0;
		const VkResult made = vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &out.pipeline);
		if (m_memoryReport) {
			m_memoryReport->pipelineMade(out.label, before, gpuMemory().taken);
		}
		VulkanVkUtil::setPipelineBeingMade(nullptr);
		if (made != VK_SUCCESS) {
			vkDestroyPipelineLayout(m_device, pipelineLayout, nullptr);
			RhiLog::fatal("VulkanRHI: vkCreateComputePipelines failed");
			return false;
		}
		VulkanVkUtil::pipelineStatisticsWrite(m_device, out.pipeline, out.label);
		return true;
	}

	size_t VulkanRHI::reloadShaders() {
		const RhiHost* h = host();
		if (!h) {
			return 0;
		}
		// Shaders and pipelines remade in place: none made on another thread meanwhile.
		std::unique_lock made(m_pipelinesMutex);
		// The modules whose text has moved on, compiled again; one that fails keeps what it had.
		std::vector<std::pair<VkShaderModuleResource*, VkShaderModule>> fresh;
		std::vector<uint32_t> remade;
		m_shaders.forEachLive([&](const uint32_t id, VkShaderModuleResource& shader) {
			if (shader.desc.name.empty()) {
				return;
			}
			auto source = h->loadShaderSource(shader.desc.name);
			if (source.empty() || shaderTextKey(source) == shader.text) {
				return;
			}
			const auto code = compileShader(shader.desc.stage, shader.desc.name, source);
			if (code.empty()) {
				RhiLog::error("VulkanRHI: %s does not compile; the old one stays", shader.desc.name.c_str());
				return;
			}
			fresh.emplace_back(&shader, createVkShaderModule(m_device, code));
			// Its handle's id, generation and all, as the pipelines hold it.
			remade.push_back(id);
			shader.text = shaderTextKey(source);
			// Before the pipelines below are made again: their checks read the new module's bindings.
			auto reflection = reflectSpirv(code);
			if (!reflection.ok) {
				RhiLog::error("VulkanRHI: cannot read the bindings of %s", shader.desc.name.c_str());
			}
			shader.resources = std::move(reflection.resources);
			shader.inputLocations = std::move(reflection.inputLocations);
			shader.inputsKnown = reflection.ok;
		});
		if (fresh.empty()) {
			return 0;
		}
		waitDeviceIdle();
		for (const auto& [shader, module] : fresh) {
			vkDestroyShaderModule(m_device, shader->module, nullptr);
			shader->module = module;
		}
		const auto uses = [&](const ShaderModuleHandle handle) {
			return handle.id != UINT32_MAX && std::find(remade.begin(), remade.end(), handle.id) != remade.end();
		};
		// Every pipeline made with one of them, made again from its own desc; its render pass (its own, if it made one)
		// is the one it had.
		m_pipelines.forEachLive([&](uint32_t, VkGraphicsPipelineResource& pipeline) {
			const auto& shaders = pipeline.desc.shaders;
			const bool affected = pipeline.isCompute ? uses(pipeline.computeDesc.compute)
				: uses(shaders.vertex) || uses(shaders.fragment) || uses(shaders.geometry) || uses(shaders.tessControl) || uses(shaders.tessEval);
			if (!affected) {
				return;
			}
			VkGraphicsPipelineResource rebuilt{};
			if (!(pipeline.isCompute ? buildComputePipeline(pipeline.computeDesc, rebuilt) : buildGraphicsPipeline(pipeline.desc, rebuilt))) {
				return;
			}
			vkDestroyPipeline(m_device, pipeline.pipeline, nullptr);
			vkDestroyPipelineLayout(m_device, pipeline.layout, nullptr);
			pipeline.pipeline = rebuilt.pipeline;
			pipeline.layout = rebuilt.layout;
			// Checked afresh with what the new stages read: a fault the old ones had said once is said again.
			pipeline.setCount = rebuilt.setCount;
			pipeline.pixelCost = rebuilt.pixelCost;
			pipeline.compat = std::move(rebuilt.compat);
			pipeline.used = std::move(rebuilt.used);
			pipeline.usedMask = rebuilt.usedMask;
			pipeline.usedMasked = rebuilt.usedMasked;
			pipeline.complete.fill(BoundSets::kNone);
			pipeline.warnedSets = false;
			pipeline.warnedDraw = false;
		});
		return remade.size();
	}

	void VulkanRHI::destroyGraphicsPipeline(const PipelineHandle pipeline) {
		if (!onDeviceThread()) {
			post([this, pipeline] { destroyGraphicsPipeline(pipeline); });
			return;
		}
		drainPosted();
		makeAsked();
		if (auto* gp = getLive(m_pipelines, pipeline.id)) {
			retire([device = m_device, vkPipeline = gp->pipeline, vkLayout = gp->layout] {
				if (vkPipeline != VK_NULL_HANDLE) {
					vkDestroyPipeline(device, vkPipeline, nullptr);
				}
				if (vkLayout != VK_NULL_HANDLE) {
					vkDestroyPipelineLayout(device, vkLayout, nullptr);
				}
			});
			if (gp->ownedRenderPass) {
				destroyRenderPass(gp->ownedRenderPass);
			}
			recycleResource(m_pipelines, pipeline.id);
		}
	}

	void VulkanRHI::cmdBeginRenderPass(const CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) {
		auto* list = getLive(m_commandLists, cmd.id);
		auto* pass = getLive(m_renderPasses, beginInfo.renderPass.id);
		auto* fb = getLive(m_framebuffers, beginInfo.framebuffer.id);
		if (!list || refusedBeside(*list, "cmdBeginRenderPass")) {
			return;
		}
		if (!pass || !fb) {
			// The window is never a pass's target: a pass draws into a framebuffer made for it, blitted to the window.
			RhiLog::error("VulkanRHI: cmdBeginRenderPass: %s is not live; refused", !pass ? "the render pass" : "the framebuffer");
			return;
		}
		if (!fb->framebuffer && !realizeFramebuffer(*fb, pass->renderPass)) {
			return;
		}

		// The area every backend gives the pass (passViewport, passArea): a width or height of 0 reaches the framebuffer's
		// edge, the clears cover what of it lies inside the framebuffer.
		const RhiRect view = passViewport(beginInfo, fb->desc.width, fb->desc.height);
		const RhiRect area = passArea(beginInfo, fb->desc.width, fb->desc.height);
		// A part of the framebuffer: the rest stays as it was (makeRenderPass).
		const bool part = area.x > 0 || area.y > 0 || area.width < static_cast<int>(fb->desc.width)
			|| area.height < static_cast<int>(fb->desc.height);
		if (part && !pass->keepsRest) {
			pass->keepsRest = makeRenderPass(pass->desc, true);
		}
		const VkRenderPass renderPass = part ? pass->keepsRest : pass->renderPass;

		for (uint32_t i = 0; i < fb->desc.colorAttachments.size(); ++i) {
			if (auto* tex = getLive(m_textures, fb->desc.colorAttachments[i].texture.id)) {
				if (i < pass->desc.colorAttachmentCount && (part || pass->desc.colorAttachments[i].loadOp == AttachmentLoadOp::Load)) {
					ensureTextureLayout(list->cmd, *tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
				}
			}
		}
		if (fb->desc.depthStencilAttachment.has_value()) {
			if (auto* tex = getLive(m_textures, fb->desc.depthStencilAttachment->texture.id)) {
				if (pass->desc.hasDepthStencil && (part || pass->desc.depthAttachment.loadOp == AttachmentLoadOp::Load)) {
					ensureTextureLayout(list->cmd, *tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
				}
			}
		}
		if (fb->desc.shadingRate.has_value() && pass->desc.shadingRate && m_shadingRateTexel > 0) {
			if (auto* tex = getLive(m_textures, fb->desc.shadingRate->texture.id)) {
				ensureTextureLayout(list->cmd, *tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			}
		}
		list->activeFramebuffer = beginInfo.framebuffer;
		list->passWidth = view.width;
		list->passHeight = view.height;
		list->pixelCostLayout = VK_NULL_HANDLE;

		std::array<VkClearValue, std::size(RenderPassDesc{}.colorAttachments) + 1> clearValues{};
		uint32_t clearCount = 0;
		for (uint32_t i = 0; i < pass->desc.colorAttachmentCount && clearCount < clearValues.size(); ++i) {
			const RhiVec4 color = i < beginInfo.overrideClearColors.size() ? beginInfo.overrideClearColors[i] : pass->desc.colorAttachments[i].clearColor;
			// An integer attachment takes the colour as whole numbers, as Direct3D clears an integer view: not the floats'
			// bits, which VkClearColorValue's union would hand it.
			const IntegerFormat integer = integerFormat(pass->desc.colorAttachments[i].format);
			auto& value = clearValues[clearCount++].color;
			const float channels[4] = { color.x, color.y, color.z, color.w };
			for (int c = 0; c < 4; ++c) {
				if (integer.channels == 0) {
					value.float32[c] = channels[c];
				}
				else if (integer.isSigned) {
					value.int32[c] = static_cast<int32_t>(channels[c]);
				}
				else {
					value.uint32[c] = static_cast<uint32_t>((std::max)(channels[c], 0.f));
				}
			}
		}
		if (pass->desc.hasDepthStencil) {
			auto& value = clearValues[clearCount++];
			value.depthStencil.depth = beginInfo.overrideClearDepth ? *beginInfo.overrideClearDepth : pass->desc.depthAttachment.clearDepth;
			value.depthStencil.stencil = beginInfo.overrideClearStencil ? *beginInfo.overrideClearStencil : pass->desc.depthAttachment.clearStencil;
		}

		VkRenderPassBeginInfo rpBegin{};
		rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
		rpBegin.renderPass = renderPass;
		rpBegin.framebuffer = fb->framebuffer;
		rpBegin.renderArea.offset = { area.x, area.y };
		rpBegin.renderArea.extent = { static_cast<uint32_t>(area.width), static_cast<uint32_t>(area.height) };
		rpBegin.clearValueCount = clearCount;
		rpBegin.pClearValues = clearCount ? clearValues.data() : nullptr;
		vkCmdBeginRenderPass(list->cmd, &rpBegin, beginInfo.parts ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);

		VkViewport viewport{};
		viewport.x = static_cast<float>(view.x);
		viewport.y = static_cast<float>(view.y);
		viewport.width = static_cast<float>(view.width);
		viewport.height = static_cast<float>(view.height);
		viewport.minDepth = 0.f;
		viewport.maxDepth = 1.f;
		const VkRect2D scissor{ { area.x, area.y }, { static_cast<uint32_t>(area.width), static_cast<uint32_t>(area.height) } };
		if (beginInfo.parts) {
			// Its own commands into a secondary from here, the parts' between (beginParts), all run at its end.
			list->primary = list->cmd;
			list->partPass = renderPass;
			list->partFramebuffer = fb->framebuffer;
			list->partViewport = viewport;
			list->partScissor = scissor;
			list->cmd = beginPartBuffer(0, *list);
			return;
		}
		vkCmdSetViewport(list->cmd, 0, 1, &viewport);
		vkCmdSetScissor(list->cmd, 0, 1, &scissor);
	}

	VkCommandBuffer VulkanRHI::nextBuffer(PartPool& pool, const uint32_t family, const VkCommandBufferLevel level) {
		if (pool.pool == VK_NULL_HANDLE) {
			VkCommandPoolCreateInfo poolInfo{};
			poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
			poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
			poolInfo.queueFamilyIndex = family;
			if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &pool.pool) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to create a pool for a frame's command buffers");
				return VK_NULL_HANDLE;
			}
		}
		if (pool.used == pool.buffers.size()) {
			VkCommandBufferAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			allocInfo.commandPool = pool.pool;
			allocInfo.level = level;
			allocInfo.commandBufferCount = 1;
			VkCommandBuffer made = VK_NULL_HANDLE;
			if (vkAllocateCommandBuffers(m_device, &allocInfo, &made) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to allocate one of a frame's command buffers");
				return VK_NULL_HANDLE;
			}
			pool.buffers.push_back(made);
		}
		return pool.buffers[pool.used++];
	}

	VkCommandBuffer VulkanRHI::beginStretch(const bool beside) {
		const VkCommandBuffer buffer = nextBuffer(m_stretchPools[m_currentFrame][beside ? 1 : 0], beside ? m_computeQueueFamily : m_graphicsQueueFamily,
			VK_COMMAND_BUFFER_LEVEL_PRIMARY);
		if (buffer != VK_NULL_HANDLE) {
			VkCommandBufferBeginInfo beginInfo{};
			beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
			beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
			vkBeginCommandBuffer(buffer, &beginInfo);
		}
		return buffer;
	}

	CommandListHandle VulkanRHI::cmdFork(const CommandListHandle cmd) {
		auto* list = getLive(m_commandLists, cmd.id);
		// In its place where it cannot run beside, and where each pass is to be told apart (SFE_GPU_SERIAL) or counted by a
		// query open over the list's command buffer (SFE_PASS_COUNTS).
		if (!list || !list->recording || m_computeQueue == VK_NULL_HANDLE || list->beside || gpuSerial() || countingPasses()) {
			return cmd;
		}
		if (list->activeFramebuffer || list->forked) {
			RhiLog::error("VulkanRHI: cmdFork %s: recorded in its place", list->forked ? "with work beside the list already" : "inside a render pass");
			return cmd;
		}
		// Every command buffer the fork and the join need, taken before anything is cut.
		const VkCommandBuffer beside = beginStretch(true);
		const VkCommandBuffer next = beginStretch(false);
		const VkCommandBuffer joined = beginStretch(false);
		if (beside == VK_NULL_HANDLE || next == VK_NULL_HANDLE || joined == VK_NULL_HANDLE) {
			return cmd;
		}
		VkRecordedCommandList made{};
		made.cmd = beside;
		made.type = CommandListType::Compute;
		made.recording = true;
		made.live = true;
		made.beside = true;
		made.after = ++m_stretchTime;
		CommandListHandle forked{};
		forked.id = storeResource(m_commandLists, std::move(made));

		vkEndCommandBuffer(list->cmd);
		list->stretches.push_back({ list->cmd, list->after, m_stretchTime, false });
		list->after = 0;
		list->cmd = next;
		list->joined = joined;
		list->forked = forked;
		list->besides.push_back(forked);
		list->forgetBound();
		if (m_besideMarkPool != VK_NULL_HANDLE && m_besideMarkCount[m_currentFrame] == 0) {
			vkCmdResetQueryPool(beside, m_besideMarkPool, m_currentFrame * kMaxBesideMarks, kMaxBesideMarks);
		}
		writeGpuMark(forked, nullptr, false);
		return forked;
	}

	void VulkanRHI::cmdJoin(const CommandListHandle cmd, const CommandListHandle forked) {
		auto* list = getLive(m_commandLists, cmd.id);
		auto* beside = getLive(m_commandLists, forked.id);
		if (cmd.id == forked.id || !list || !beside || !list->recording || list->forked.id != forked.id) {
			return;
		}
		if (list->activeFramebuffer) {
			RhiLog::error("VulkanRHI: cmdJoin inside a render pass: joined as the list ends");
			return;
		}
		vkEndCommandBuffer(beside->cmd);
		beside->recording = false;
		const uint64_t done = ++m_stretchTime;
		list->stretches.push_back({ beside->cmd, beside->after, done, true });
		vkEndCommandBuffer(list->cmd);
		list->stretches.push_back({ list->cmd, list->after, 0, false });
		list->after = done;
		list->cmd = list->joined;
		list->joined = VK_NULL_HANDLE;
		list->forked = {};
		list->forgetBound();
	}

	bool VulkanRHI::refusedBeside(const VkRecordedCommandList& list, const char* command) {
		if (list.beside) {
			RhiLog::error("VulkanRHI: %s on a list beside the drawing (cmdFork), dropped", command);
		}
		return list.beside;
	}

	void VulkanRHI::checkBeside(const VkRecordedCommandList& list, VkGraphicsPipelineResource& pipeline) const {
		if (pipeline.warnedBeside) {
			return;
		}
		for (const auto& used : pipeline.used) {
			const auto* set = used.set < BoundSets::kMaxSets ? getLive(m_descriptorSets, list.bound[1].setAt(used.set)) : nullptr;
			const auto* layout = set ? getLive(m_descriptorSetLayouts, set->layoutHandle.id) : nullptr;
			if (!layout) {
				continue;
			}
			const auto image = std::any_of(layout->desc.bindings.begin(), layout->desc.bindings.end(), [&](const auto& binding) {
				return binding.binding == used.binding && (binding.type == DescriptorType::CombinedImageSampler || binding.type == DescriptorType::StorageImage);
			});
			const auto written = std::find_if(set->written.begin(), set->written.end(), [&](const auto& entry) { return entry.first == used.binding; });
			if (!image || written == set->written.end()) {
				continue;
			}
			for (size_t i = 0; i + 1 < written->second.size(); i += 2) {
				const auto* texture = getLive(m_textures, static_cast<uint32_t>(written->second[i]));
				if (texture && !sharedTexture(texture->desc)) {
					pipeline.warnedBeside = true;
					RhiLog::error("VulkanRHI: %s beside the drawing (cmdFork) reaches '%s', an attachment made without TextureUsage::Beside",
						pipeline.label ? pipeline.label : "a pipeline", texture->desc.debugName ? texture->desc.debugName : "a texture");
				}
			}
		}
	}

	VkCommandBuffer VulkanRHI::beginPartBuffer(const size_t poolIndex, const VkRecordedCommandList& list) {
		auto& pools = m_partPools[m_currentFrame];
		if (pools.size() <= poolIndex) {
			pools.resize(poolIndex + 1);
		}
		const VkCommandBuffer buffer = nextBuffer(pools[poolIndex], m_graphicsQueueFamily, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
		if (buffer == VK_NULL_HANDLE) {
			return VK_NULL_HANDLE;
		}
		VkCommandBufferInheritanceInfo inheritance{};
		inheritance.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
		inheritance.renderPass = list.partPass;
		inheritance.subpass = 0;
		inheritance.framebuffer = list.partFramebuffer;
		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
		beginInfo.pInheritanceInfo = &inheritance;
		vkBeginCommandBuffer(buffer, &beginInfo);
		// A secondary inherits no dynamic state.
		vkCmdSetViewport(buffer, 0, 1, &list.partViewport);
		vkCmdSetScissor(buffer, 0, 1, &list.partScissor);
		return buffer;
	}

	size_t VulkanRHI::takePartPool() {
		auto& pools = m_partPools[m_currentFrame];
		for (size_t i = 1; i < pools.size(); ++i) {
			if (!pools[i].taken) {
				pools[i].taken = true;
				return i;
			}
		}
		pools.resize((std::max)(pools.size(), size_t{ 1 }) + 1);
		pools.back().taken = true;
		return pools.size() - 1;
	}

	bool VulkanRHI::beginParts(const CommandListHandle cmd, const uint32_t count, CommandListHandle* parts) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || list->primary == VK_NULL_HANDLE || count == 0) {
			if (list && list->activeFramebuffer && count > 1) {
				RhiLog::error("VulkanRHI: beginParts in a render pass not begun with parts: recorded one after another");
			}
			return RenderHardwareInterface::beginParts(cmd, count, parts);
		}
		// What the list recorded so far, then the parts, then what it records after.
		vkEndCommandBuffer(list->cmd);
		list->pieces.push_back(list->cmd);
		std::vector<VkCommandBuffer> buffers(count);
		for (uint32_t i = 0; i < count; ++i) {
			buffers[i] = beginPartBuffer(takePartPool(), *list);
		}
		const auto framebuffer = list->activeFramebuffer;
		const int width = list->passWidth;
		const int height = list->passHeight;
		// Every part's list made before any is recorded: making one may move the others.
		for (uint32_t i = 0; i < count; ++i) {
			VkRecordedCommandList made{};
			made.cmd = buffers[i];
			made.type = CommandListType::Graphics;
			made.recording = true;
			made.live = true;
			made.part = true;
			made.activeFramebuffer = framebuffer;
			made.passWidth = width;
			made.passHeight = height;
			parts[i].id = storeResource(m_commandLists, std::move(made));
		}
		list = getLive(m_commandLists, cmd.id);
		list->pieces.insert(list->pieces.end(), buffers.begin(), buffers.end());
		list->parts.insert(list->parts.end(), parts, parts + count);
		list->cmd = beginPartBuffer(0, *list);
		return true;
	}

	void VulkanRHI::endPart(const CommandListHandle part) {
		auto* list = getLive(m_commandLists, part.id);
		if (!list || !list->part || !list->recording) {
			return;
		}
		vkEndCommandBuffer(list->cmd);
		list->recording = false;
	}

	void VulkanRHI::resetPartPools() {
		const auto reset = [this](PartPool& pool) {
			if (pool.pool != VK_NULL_HANDLE && pool.used > 0) {
				vkResetCommandPool(m_device, pool.pool, 0);
			}
			pool.used = 0;
			pool.taken = false;
		};
		std::for_each(m_partPools[m_currentFrame].begin(), m_partPools[m_currentFrame].end(), reset);
		std::for_each(m_stretchPools[m_currentFrame].begin(), m_stretchPools[m_currentFrame].end(), reset);
	}

	void VulkanRHI::destroyPartPools() {
		for (auto& pools : m_partPools) {
			for (auto& pool : pools) {
				if (pool.pool != VK_NULL_HANDLE) {
					vkDestroyCommandPool(m_device, pool.pool, nullptr);
				}
			}
			pools.clear();
		}
		for (auto& pools : m_stretchPools) {
			for (auto& pool : pools) {
				if (pool.pool != VK_NULL_HANDLE) {
					vkDestroyCommandPool(m_device, pool.pool, nullptr);
				}
				pool = {};
			}
		}
	}

	void VulkanRHI::cmdSetDepthBias(const CommandListHandle cmd, const float constant, const float slope, const float clamp) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording || list->cmd == VK_NULL_HANDLE) {
			return;
		}
		// The clamp only where the device has it; OpenGL 4.6 always does.
		vkCmdSetDepthBias(list->cmd, constant, m_depthBiasClamp ? clamp : 0.f, slope);
	}

	void VulkanRHI::cmdSetScissor(const CommandListHandle cmd, const int32_t x, const int32_t y, const uint32_t width, const uint32_t height) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording || list->cmd == VK_NULL_HANDLE) {
			return;
		}
		const int fbW = list->passWidth > 0 ? list->passWidth : 1;
		const int fbH = list->passHeight > 0 ? list->passHeight : 1;
		// Same Y flip as OpenGLRHI: clip is ImGui top-left, RT is +Y-up.
		int x0 = x;
		int y0 = fbH - y - static_cast<int>(height);
		int x1 = x0 + static_cast<int>(width);
		int y1 = y0 + static_cast<int>(height);
		x0 = (std::max)(0, x0);
		y0 = (std::max)(0, y0);
		x1 = (std::min)(fbW, x1);
		y1 = (std::min)(fbH, y1);
		VkRect2D scissor{};
		if (x1 > x0 && y1 > y0) {
			scissor.offset.x = x0;
			scissor.offset.y = y0;
			scissor.extent.width = static_cast<uint32_t>(x1 - x0);
			scissor.extent.height = static_cast<uint32_t>(y1 - y0);
		} else {
			// An empty rectangle rejects everything, which is what OpenGLRHI does for the same
			// input. A 1x1 fallback here used to let the origin pixel through, so a scissor the
			// caller meant as "draw nothing" drew one pixel on Vulkan and none on OpenGL.
			scissor.offset = { 0, 0 };
			scissor.extent = { 0, 0 };
		}
		vkCmdSetScissor(list->cmd, 0, 1, &scissor);
	}

	void VulkanRHI::cmdEndRenderPass(const CommandListHandle cmd) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording || !list->activeFramebuffer) {
			return;
		}
		if (list->primary != VK_NULL_HANDLE) {
			// Recorded in parts: the list's own commands and the parts', in their order, into its own buffer.
			vkEndCommandBuffer(list->cmd);
			list->pieces.push_back(list->cmd);
			for (const auto handle : list->parts) {
				auto* part = getLive(m_commandLists, handle.id);
				if (!part) {
					continue;
				}
				if (part->recording) {
					RhiLog::error("VulkanRHI: a part of a render pass not ended before the pass; ended now");
					vkEndCommandBuffer(part->cmd);
				}
				// Its sets count as bound by the list (boundInUnfinishedList).
				list->boundSets.insert(list->boundSets.end(), part->boundSets.begin(), part->boundSets.end());
				recycleResource(m_commandLists, handle.id);
			}
			list->cmd = list->primary;
			list->primary = VK_NULL_HANDLE;
			vkCmdExecuteCommands(list->cmd, static_cast<uint32_t>(list->pieces.size()), list->pieces.data());
			list->pieces.clear();
			list->parts.clear();
			for (auto& pool : m_partPools[m_currentFrame]) {
				pool.taken = false;
			}
		}
		vkCmdEndRenderPass(list->cmd);

		// Match createRenderPass finalLayout (SHADER_READ_ONLY) without extra barriers —
		// the render pass itself performed the transition.
		if (auto* fb = getLive(m_framebuffers, list->activeFramebuffer.id)) {
			for (const auto& color : fb->desc.colorAttachments) {
				if (auto* tex = getLive(m_textures, color.texture.id)) {
					tex->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				}
			}
			if (fb->desc.depthStencilAttachment.has_value()) {
				if (auto* tex = getLive(m_textures, fb->desc.depthStencilAttachment->texture.id)) {
					tex->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
				}
			}
		}
		list->activeFramebuffer = {};
		list->passWidth = 0;
		list->passHeight = 0;
	}

	void VulkanRHI::cmdBindPipeline(const CommandListHandle cmd, const PipelineHandle pipeline) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list) {
			return;
		}
		const auto* gp = pipelineToUse(pipeline);
		if (!gp || gp->pipeline == VK_NULL_HANDLE) {
			// Never the pipeline bound before it, at either point.
			RhiLog::error("VulkanRHI: cmdBindPipeline: the pipeline is not live; what is drawn or dispatched after it is dropped");
			list->pointPipeline = { BoundSets::kNone, BoundSets::kNone };
			list->boundPipeline = BoundSets::kNone;
			list->boundLayout = VK_NULL_HANDLE;
			return;
		}
		pipelineBound(cmd, gp->label);
		list->boundLayout = gp->layout;
		list->boundBindPoint = gp->isCompute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
		vkCmdBindPipeline(list->cmd, list->boundBindPoint, gp->pipeline);
		// Its first draw is checked against what is bound by then.
		list->boundPipeline = pipeline.id;
		list->pointPipeline[gp->isCompute ? 1 : 0] = pipeline.id;
		list->drawChecked[gp->isCompute ? 1 : 0] = false;
	}

	void VulkanRHI::cmdBindVertexBuffer(const CommandListHandle cmd, const uint32_t slot, const BufferHandle handle, const uint32_t offset) {
		const auto* list = getLive(m_commandLists, cmd.id);
		const auto* buffer = getLive(m_buffers, handle.id);
		if (!list || !buffer) {
			return;
		}
		const VkDeviceSize offsets[] = { offset };
		vkCmdBindVertexBuffers(list->cmd, slot, 1, &buffer->buffer, offsets);
	}

	void VulkanRHI::cmdBindIndexBuffer(const CommandListHandle cmd, const BufferHandle handle, const IndexType type, const uint32_t offset) {
		auto* list = getLive(m_commandLists, cmd.id);
		const auto* buffer = getLive(m_buffers, handle.id);
		if (!list || !buffer) {
			return;
		}
		list->indexOffset = offset;
		vkCmdBindIndexBuffer(list->cmd, buffer->buffer, offset,
			type == IndexType::Uint16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
	}

	void VulkanRHI::cmdBindDescriptorSets(const CommandListHandle cmd, const PipelineHandle pipeline, const uint32_t firstSet,
		const DescriptorSetHandle* sets, const uint32_t setCount, const uint32_t* dynamicOffsets, const uint32_t dynamicOffsetCount)
	{
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !sets || setCount == 0) {
			return;
		}

		VkPipelineLayout layout = VK_NULL_HANDLE;
		VkPipelineBindPoint bindPoint = list->boundBindPoint;
		// The pipeline whose layout the sets are bound with: the one given, else the one bound last. Written below, so
		// not const.
		auto* gp = pipelineToUse(pipeline);
		if (gp) {
			layout = gp->layout;
			bindPoint = gp->isCompute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
		}
		else {
			layout = list->boundLayout;
			gp = getLive(m_pipelines, list->boundPipeline);
		}
		if (layout == VK_NULL_HANDLE) {
			return;
		}

		std::array<VkDescriptorSet, 8> vkSets{};
		if (setCount > vkSets.size()) {
			RhiLog::error("cmdBindDescriptorSets: %u sets, at most %zu", setCount, vkSets.size());
			return;
		}
		// Sets past the pipeline layout's would be bound to nothing its shaders declare: a bind meant for another
		// pipeline, or a pipeline made without the sets its pass binds (UserFrameSet::extend).
		if (gp && firstSet + setCount > gp->setCount) {
			if (!gp->warnedSets) {
				gp->warnedSets = true;
				RhiLog::error("VulkanRHI: cmdBindDescriptorSets: sets %u..%u past the %u of %s", firstSet, firstSet + setCount - 1,
					gp->setCount, gp->label ? gp->label : "a pipeline");
			}
			return;
		}
		std::array<uint32_t, 8> setIds{};
		for (uint32_t i = 0; i < setCount; ++i) {
			const auto* set = getLive(m_descriptorSets, sets[i].id);
			if (!set) {
				// The whole bind, as every backend: none of its sets bound, what was bound before kept.
				RhiLog::error("VulkanRHI: cmdBindDescriptorSets: set %u is not live; nothing bound", firstSet + i);
				return;
			}
			vkSets[i] = set->set;
			// The handle's id, not the resource: the pool of sets can grow, and an id carries its generation.
			setIds[i] = sets[i].id;
		}
		if (layout == VK_NULL_HANDLE || list->cmd == VK_NULL_HANDLE || !list->recording) {
			return;
		}
		vkCmdBindDescriptorSets(list->cmd, bindPoint, layout, firstSet,
			setCount, vkSets.data(), dynamicOffsets ? dynamicOffsetCount : 0, dynamicOffsets);
		list->boundSets.insert(list->boundSets.end(), vkSets.begin(), vkSets.begin() + setCount);
		// The pixel cost view's set bound again before the next draw that needs it: a bind with another layout may have
		// let it go.
		list->pixelCostLayout = VK_NULL_HANDLE;
		if (gp) {
			list->bound[gp->isCompute ? 1 : 0].bind(gp->compat, firstSet, setIds.data(), setCount);
			list->drawChecked[gp->isCompute ? 1 : 0] = false;
		}
	}

	void VulkanRHI::cmdPushConstants(const CommandListHandle cmd, const PipelineHandle pipeline, const ShaderStage stages, const void* data, const uint32_t size) {
		auto* list = getLive(m_commandLists, cmd.id);
		const auto* gp = pipelineToUse(pipeline);
		if (!list || !gp || !data || size == 0 || !list->recording || gp->layout == VK_NULL_HANDLE) {
			return;
		}
		vkCmdPushConstants(list->cmd, gp->layout, toVkShaderStage(stages), 0, size, data);
	}
	VkRecordedCommandList* VulkanRHI::listInPass(const CommandListHandle cmd, const char* command) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording) {
			return nullptr;
		}
		if (!list->activeFramebuffer) {
			// A draw recorded outside a render pass faults in the driver instead of failing validation.
			RhiLog::error("VulkanRHI: %s outside a render pass, dropped", command);
			return nullptr;
		}
		if (!getLive(m_pipelines, list->pointPipeline[0])) {
			RhiLog::error("VulkanRHI: %s with no live graphics pipeline bound, dropped", command);
			return nullptr;
		}
		checkDraw(*list, false);
		bindPixelCost(*list);
		return list;
	}

	bool VulkanRHI::indexedIndirectAllowed(const VkRecordedCommandList& list, const char* command) {
		if (list.indexOffset == 0) {
			return true;
		}
		RhiLog::error("VulkanRHI: %s with the index buffer bound at offset %u, dropped: an indexed indirect draw takes indices from "
			"the buffer's start on every backend (cmdBindIndexBuffer)", command, list.indexOffset);
		return false;
	}

	void VulkanRHI::cmdDraw(const CommandListHandle cmd, const uint32_t vertexCount, const uint32_t instanceCount, const uint32_t firstVertex, const uint32_t firstInstance) {
		if (auto* list = listInPass(cmd, "cmdDraw")) {
			vkCmdDraw(list->cmd, vertexCount, instanceCount, firstVertex, firstInstance);
		}
	}
	void VulkanRHI::cmdDrawIndexed(const CommandListHandle cmd, const uint32_t indexCount, const uint32_t instanceCount,
		const uint32_t firstIndex, const int32_t vertexOffset, const uint32_t firstInstance)
	{
		if (auto* list = listInPass(cmd, "cmdDrawIndexed")) {
			vkCmdDrawIndexed(list->cmd, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
		}
	}

	void VulkanRHI::cmdDrawIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset,
		const uint32_t drawCount, const uint32_t stride)
	{
		auto* list = listInPass(cmd, "cmdDrawIndirect");
		const auto* buf = getLive(m_buffers, buffer.id);
		if (!list || !buf || drawCount == 0) {
			return;
		}
		vkCmdDrawIndirect(list->cmd, buf->buffer, offset, drawCount, stride ? stride : 16u);
	}

	void VulkanRHI::cmdDrawIndexedIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset,
		const uint32_t drawCount, const uint32_t stride)
	{
		auto* list = listInPass(cmd, "cmdDrawIndexedIndirect");
		const auto* buf = getLive(m_buffers, buffer.id);
		if (!list || !buf || drawCount == 0 || !indexedIndirectAllowed(*list, "cmdDrawIndexedIndirect")) {
			return;
		}
		vkCmdDrawIndexedIndirect(list->cmd, buf->buffer, offset, drawCount, stride ? stride : 20u);
	}

	void VulkanRHI::cmdDrawIndexedIndirectCount(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset,
		const BufferHandle countBuffer, const size_t countOffset, const uint32_t maxDrawCount, const uint32_t stride)
	{
		auto* list = listInPass(cmd, "cmdDrawIndexedIndirectCount");
		const auto* buf = getLive(m_buffers, buffer.id);
		const auto* countBuf = getLive(m_buffers, countBuffer.id);
		if (!list || !buf || !countBuf || maxDrawCount == 0 || !indexedIndirectAllowed(*list, "cmdDrawIndexedIndirectCount")) {
			return;
		}
		vkCmdDrawIndexedIndirectCount(list->cmd, buf->buffer, offset, countBuf->buffer, countOffset, maxDrawCount, stride ? stride : 20u);
	}

	void VulkanRHI::cmdDispatch(const CommandListHandle cmd, const uint32_t groupCountX, const uint32_t groupCountY, const uint32_t groupCountZ) {
		dispatchWith(cmd, "cmdDispatch", VK_NULL_HANDLE, 0, groupCountX, groupCountY, groupCountZ);
	}

	void VulkanRHI::cmdDispatchIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset) {
		const auto* buf = getLive(m_buffers, buffer.id);
		if (!buf) {
			return;
		}
		dispatchWith(cmd, "cmdDispatchIndirect", buf->buffer, offset, 0, 0, 0);
	}

	void VulkanRHI::dispatchWith(const CommandListHandle cmd, const char* name, const VkBuffer indirect, const VkDeviceSize offset,
		const uint32_t groupCountX, const uint32_t groupCountY, const uint32_t groupCountZ)
	{
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording) {
			return;
		}
		if (!getLive(m_pipelines, list->pointPipeline[1])) {
			RhiLog::error("VulkanRHI: %s with no live compute pipeline bound, dropped", name);
			return;
		}
		if (list->beside && !list->drawChecked[1]) {
			checkBeside(*list, *getLive(m_pipelines, list->pointPipeline[1]));
		}
		checkDraw(*list, true);
		// The levels of textures the bound sets let it write (StorageImage): each rests ready to be read, as every pass
		// leaves what it drew (SHADER_READ_ONLY_OPTIMAL). Taken to be written once what read it before is done, and
		// given back after, so whatever reads it next (a shader, a pass's rate image, a copy) waits for the dispatch.
		std::vector<VkImageMemoryBarrier> toWrite;
		for (uint32_t index = 0; index < BoundSets::kMaxSets; ++index) {
			const auto* set = getLive(m_descriptorSets, list->bound[1].setAt(index));
			const auto* layout = set ? getLive(m_descriptorSetLayouts, set->layoutHandle.id) : nullptr;
			if (!layout || !layout->storageImages) {
				continue;
			}
			for (const auto& binding : layout->desc.bindings) {
				if (binding.type != DescriptorType::StorageImage) {
					continue;
				}
				const auto written = std::find_if(set->written.begin(), set->written.end(),
					[&](const auto& entry) { return entry.first == binding.binding; });
				if (written == set->written.end()) {
					continue;
				}
				for (size_t i = 0; i + 1 < written->second.size(); i += 2) {
					const auto* tex = getLive(m_textures, static_cast<uint32_t>(written->second[i]));
					if (!tex) {
						continue;
					}
					VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
					barrier.srcAccessMask = 0;
					barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
					barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
					barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
					barrier.image = tex->image;
					barrier.subresourceRange.aspectMask = aspectMaskForFormat(tex->format);
					barrier.subresourceRange.baseMipLevel = static_cast<uint32_t>(written->second[i + 1]);
					barrier.subresourceRange.levelCount = 1;
					barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
					// The same level twice (bound at two bindings) is taken once.
					if (std::none_of(toWrite.begin(), toWrite.end(), [&](const VkImageMemoryBarrier& b) {
						return b.image == barrier.image && b.subresourceRange.baseMipLevel == barrier.subresourceRange.baseMipLevel; })) {
						toWrite.push_back(barrier);
					}
				}
			}
		}
		VkPipelineStageFlags readers = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
			| VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		VkAccessFlags reads = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
			| VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		if (list->beside) {
			// What its queue has of them; whatever reads it past the join waits for the whole list.
			readers = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
			reads = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
		}
		else if (m_shadingRateTexel > 0) {
			readers |= VK_PIPELINE_STAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
			reads |= VK_ACCESS_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR;
		}
		if (!toWrite.empty()) {
			vkCmdPipelineBarrier(list->cmd, readers, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
				static_cast<uint32_t>(toWrite.size()), toWrite.data());
		}
		if (indirect != VK_NULL_HANDLE) {
			vkCmdDispatchIndirect(list->cmd, indirect, offset);
		}
		else {
			vkCmdDispatch(list->cmd, groupCountX, groupCountY, groupCountZ);
		}
		if (!toWrite.empty()) {
			for (auto& barrier : toWrite) {
				barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				barrier.dstAccessMask = reads;
				std::swap(barrier.oldLayout, barrier.newLayout);
			}
			vkCmdPipelineBarrier(list->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, readers, 0, 0, nullptr, 0, nullptr,
				static_cast<uint32_t>(toWrite.size()), toWrite.data());
		}
	}

	void VulkanRHI::useUpscaler(const bool on) {
		if (!m_upscalerDevice) {
			return;
		}
		if (on) {
			m_upscaler.start(m_instance, m_physicalDevice, m_device, [this](std::function<void()> release) { retire(std::move(release)); });
		}
		else {
			m_upscaler.stop();
		}
	}

	bool VulkanRHI::cmdUpscale(const CommandListHandle cmd, const UpscaleDesc& desc) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!m_upscaler.ready() || !list || !list->recording || list->activeFramebuffer || refusedBeside(*list, "cmdUpscale")) {
			return false;
		}
		auto* color = getLive(m_textures, desc.color.id);
		auto* depth = getLive(m_textures, desc.depth.id);
		auto* motion = getLive(m_textures, desc.motion.id);
		auto* output = getLive(m_textures, desc.output.id);
		if (!color || !depth || !motion || !output || !(output->desc.usage & TextureUsage::Storage)) {
			return false;
		}
		// The inputs as every pass leaves what it drew; what drew them done before NGX's compute shaders read them, and the
		// output, read last frame, taken to be written.
		ensureTextureLayout(list->cmd, *color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		ensureTextureLayout(list->cmd, *depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		ensureTextureLayout(list->cmd, *motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		const VkPipelineStageFlags writers = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
			| VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
			| VK_PIPELINE_STAGE_TRANSFER_BIT;
		VkMemoryBarrier written{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		written.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT
			| VK_ACCESS_TRANSFER_WRITE_BIT;
		written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		VkImageMemoryBarrier toWrite{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		toWrite.srcAccessMask = 0;
		toWrite.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		toWrite.oldLayout = output->layout;
		toWrite.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		toWrite.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		toWrite.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		toWrite.image = output->image;
		toWrite.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		toWrite.subresourceRange.levelCount = 1;
		toWrite.subresourceRange.layerCount = 1;
		vkCmdPipelineBarrier(list->cmd, writers, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &written, 0, nullptr, 1, &toWrite);

		const auto image = [](const VkTextureResource& texture, const bool isDepth) {
			VulkanUpscaler::Image out;
			out.image = texture.image;
			out.view = isDepth && texture.sampledView ? texture.sampledView : texture.view;
			out.format = texture.format;
			out.aspect = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
			out.width = texture.desc.width;
			out.height = texture.desc.height;
			return out;
		};
		const bool drawn = m_upscaler.evaluate(list->cmd, m_device, desc, image(*color, false), image(*depth, true), image(*motion, false),
			image(*output, false));

		// Back to rest, read or drawn over by what comes after.
		VkImageMemoryBarrier toRead = toWrite;
		toRead.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
		toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
			| VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
		toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
		toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		vkCmdPipelineBarrier(list->cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT
			| VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &toRead);
		output->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		// NGX bound pipelines, sets and constants of its own: nothing the list thinks bound is.
		list->forgetBound();
		return drawn;
	}

	void VulkanRHI::cmdBlit(const CommandListHandle cmd, const FramebufferHandle src, const FramebufferHandle dst,
		const BlitMask mask, const BlitFilter filter)
	{
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording || refusedBeside(*list, "cmdBlit")) {
			return;
		}
		// By the rule every backend keeps: a framebuffer that is not live refused aloud; no destination, the source
		// shown in the window at present.
		const auto* srcFb = getLive(m_framebuffers, src.id);
		auto* dstFb = dst ? getLive(m_framebuffers, dst.id) : nullptr;
		if (!srcFb || (dst && !dstFb)) {
			RhiLog::error("VulkanRHI: cmdBlit: the %s framebuffer is not live; refused", !srcFb ? "source" : "destination");
			return;
		}
		if (!dstFb) {
			if ((mask & BlitMask::Color) && !srcFb->desc.colorAttachments.empty()) {
				if (auto* srcTex = getLive(m_textures, srcFb->desc.colorAttachments[0].texture.id)) {
					if (m_swapchainTransferDst) {
						blitToSwapchain(list->cmd, *srcTex);
					}
					else {
						setPresentBlitSource(srcFb->desc.colorAttachments[0].texture, m_presentBlitSampler);
					}
					m_presentBlitTexture = srcFb->desc.colorAttachments[0].texture;
				}
			}
			return;
		}

		if (list->activeFramebuffer) {
			// A copy between framebuffers is a transfer, outside any pass, on every backend.
			RhiLog::error("VulkanRHI: cmdBlit inside a render pass; refused");
			return;
		}
		const uint32_t srcW = (std::max)(1u, srcFb->desc.width);
		const uint32_t srcH = (std::max)(1u, srcFb->desc.height);
		const uint32_t dstW = (std::max)(1u, dstFb->desc.width);
		const uint32_t dstH = (std::max)(1u, dstFb->desc.height);

		// One attachment into another by the rule every backend keeps (blitKind): at the level and layer its framebuffer
		// names, a volume's layer the slice at that depth.
		const auto blitAttachment = [&](const FramebufferAttachmentDesc& from, const FramebufferAttachmentDesc& to, const bool depth) {
			auto* srcTex = getLive(m_textures, from.texture.id);
			auto* dstTex = getLive(m_textures, to.texture.id);
			if (!srcTex || !dstTex || !srcTex->image || !dstTex->image) {
				return;
			}
			const BlitKind kind = blitKind(srcTex->desc, srcW, srcH, dstTex->desc, dstW, dstH, depth);
			if (kind == BlitKind::Refused) {
				return;
			}
			const auto subresource = [](const VkTextureResource& texture, const FramebufferAttachmentDesc& at, const VkImageAspectFlags aspect) {
				VkImageSubresourceLayers layers{};
				layers.aspectMask = aspect;
				layers.mipLevel = at.mipLevel;
				layers.baseArrayLayer = texture.desc.dimension == TextureDimension::Tex3D || at.layer == UINT32_MAX ? 0u : at.layer;
				layers.layerCount = 1;
				return layers;
			};
			const auto slice = [](const VkTextureResource& texture, const FramebufferAttachmentDesc& at) {
				return texture.desc.dimension == TextureDimension::Tex3D && at.layer != UINT32_MAX ? static_cast<int32_t>(at.layer) : 0;
			};
			// A copy carries a depth's stencil with it; a scaled depth is the depth alone.
			const VkImageAspectFlags aspect = !depth ? VK_IMAGE_ASPECT_COLOR_BIT
				: kind == BlitKind::Copy ? aspectMaskForFormat(srcTex->format) : VK_IMAGE_ASPECT_DEPTH_BIT;

			ensureTextureLayout(list->cmd, *srcTex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
			ensureTextureLayout(list->cmd, *dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			if (kind == BlitKind::Copy) {
				VkImageCopy copy{};
				copy.srcSubresource = subresource(*srcTex, from, aspect);
				copy.srcOffset = { 0, 0, slice(*srcTex, from) };
				copy.dstSubresource = subresource(*dstTex, to, aspect);
				copy.dstOffset = { 0, 0, slice(*dstTex, to) };
				copy.extent = { srcW, srcH, 1 };
				vkCmdCopyImage(list->cmd, srcTex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstTex->image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
			}
			else if (kind == BlitKind::Resolve) {
				VkImageResolve resolve{};
				resolve.srcSubresource = subresource(*srcTex, from, aspect);
				resolve.srcOffset = { 0, 0, slice(*srcTex, from) };
				resolve.dstSubresource = subresource(*dstTex, to, aspect);
				resolve.dstOffset = { 0, 0, slice(*dstTex, to) };
				resolve.extent = { srcW, srcH, 1 };
				vkCmdResolveImage(list->cmd, srcTex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstTex->image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &resolve);
			}
			else {
				VkImageBlit blit{};
				blit.srcSubresource = subresource(*srcTex, from, aspect);
				blit.srcOffsets[0] = { 0, 0, slice(*srcTex, from) };
				blit.srcOffsets[1] = { static_cast<int32_t>(srcW), static_cast<int32_t>(srcH), slice(*srcTex, from) + 1 };
				blit.dstSubresource = subresource(*dstTex, to, aspect);
				blit.dstOffsets[0] = { 0, 0, slice(*dstTex, to) };
				blit.dstOffsets[1] = { static_cast<int32_t>(dstW), static_cast<int32_t>(dstH), slice(*dstTex, to) + 1 };
				const VkFilter vkFilter = !depth && filter == BlitFilter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
				vkCmdBlitImage(list->cmd, srcTex->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstTex->image,
					VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, vkFilter);
			}
			ensureTextureLayout(list->cmd, *srcTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			ensureTextureLayout(list->cmd, *dstTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		};

		if (mask & BlitMask::Color) {
			const size_t count = (std::min)(srcFb->desc.colorAttachments.size(), dstFb->desc.colorAttachments.size());
			for (size_t i = 0; i < count; ++i) {
				blitAttachment(srcFb->desc.colorAttachments[i], dstFb->desc.colorAttachments[i], false);
			}
		}
		if (((mask & BlitMask::Depth) || (mask & BlitMask::Stencil)) && srcFb->desc.depthStencilAttachment && dstFb->desc.depthStencilAttachment) {
			blitAttachment(*srcFb->desc.depthStencilAttachment, *dstFb->desc.depthStencilAttachment, true);
		}
	}
}

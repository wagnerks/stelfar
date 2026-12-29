// What shaders cost on a graphics card as its driver's compiler counts it, with no card in the machine: Mesa's RADV makes
// their pipelines for the card it is told of (RADV_FORCE_FAMILY, "navi31") on its null device and says how many instructions
// each came to, how many registers a pixel holds and how long it takes at the least. Linux only.
//
//     shader_cost <the application's content folder> <the engine's, engine/bin> <file of names>
//
// The names are as the engine loads them, one a line: "shaders/water.fs", "shaders/g_buffer.fs?SFE_NO_WORDS&SFE_ROUND=1".
// A line comes back for each: the name, then "<statistic>=<value>" as the driver names them, or "failed: ...", tabs between.
//
// By the count alone, and not by a clock: a branch is counted whole whether a frame's pixels take it or not, and a loop
// once or as the compiler guesses. What it is good for is a part against the whole, and a shader against itself as it was.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <spirv_cross.hpp>
#include <vulkan/vulkan.h>

#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/FileSystem.h"
#include "rhi/SpirvCompiler.h"

namespace {
	using SFE::Render::ShaderStage;
	using Words = std::vector<uint32_t>;

	struct Device {
		VkInstance instance = VK_NULL_HANDLE;
		VkDevice device = VK_NULL_HANDLE;
		std::string name;
		PFN_vkGetPipelineExecutablePropertiesKHR executables = nullptr;
		PFN_vkGetPipelineExecutableStatisticsKHR statistics = nullptr;
	};

	bool makeDevice(Device& out) {
		VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
		app.apiVersion = VK_API_VERSION_1_3;
		VkInstanceCreateInfo instance{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
		instance.pApplicationInfo = &app;
		if (vkCreateInstance(&instance, nullptr, &out.instance) != VK_SUCCESS) {
			return false;
		}
		uint32_t count = 1;
		VkPhysicalDevice card = VK_NULL_HANDLE;
		vkEnumeratePhysicalDevices(out.instance, &count, &card);
		if (count == 0) {
			return false;
		}
		VkPhysicalDeviceProperties properties;
		vkGetPhysicalDeviceProperties(card, &properties);
		out.name = properties.deviceName;
		// All of what the card has switched on: the engine's shaders ask for no more than it.
		VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR told{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR };
		VkPhysicalDeviceVulkan13Features v13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &told };
		VkPhysicalDeviceVulkan12Features v12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
		VkPhysicalDeviceVulkan11Features v11{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12 };
		VkPhysicalDeviceFeatures2 features{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11 };
		vkGetPhysicalDeviceFeatures2(card, &features);
		features.features.robustBufferAccess = VK_FALSE; // nor does the engine ask for it (VulkanRHI)
		const float priority = 1.f;
		VkDeviceQueueCreateInfo queue{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
		queue.queueCount = 1;
		queue.pQueuePriorities = &priority;
		const char* extension = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
		VkDeviceCreateInfo device{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features };
		device.queueCreateInfoCount = 1;
		device.pQueueCreateInfos = &queue;
		device.enabledExtensionCount = 1;
		device.ppEnabledExtensionNames = &extension;
		if (vkCreateDevice(card, &device, nullptr, &out.device) != VK_SUCCESS) {
			return false;
		}
		out.executables = reinterpret_cast<PFN_vkGetPipelineExecutablePropertiesKHR>(vkGetDeviceProcAddr(out.device, "vkGetPipelineExecutablePropertiesKHR"));
		out.statistics = reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(vkGetDeviceProcAddr(out.device, "vkGetPipelineExecutableStatisticsKHR"));
		return out.executables && out.statistics;
	}

	// What a stage hands on or takes, as GLSL writes its type -- "uvec4", "mat4", "float" --, and one number of it.
	std::string numberOf(const spirv_cross::SPIRType& type) {
		return type.basetype == spirv_cross::SPIRType::UInt ? "uint" : type.basetype == spirv_cross::SPIRType::Int ? "int" : "float";
	}
	std::string typeOf(const spirv_cross::SPIRType& type) {
		const auto number = numberOf(type);
		return type.columns > 1 ? "mat" + std::to_string(type.columns)
			: type.vecsize == 1 ? number : (number == "float" ? "" : number.substr(0, 1)) + "vec" + std::to_string(type.vecsize);
	}
	VkFormat formatOf(const spirv_cross::SPIRType& type, const VkFormat floats) {
		return type.basetype == spirv_cross::SPIRType::UInt ? VK_FORMAT_R32G32B32A32_UINT
			: type.basetype == spirv_cross::SPIRType::Int ? VK_FORMAT_R32G32B32A32_SINT : floats;
	}

	// The other half of a pipeline: a vertex shader that hands on what a pixel one takes, or a pixel one that reads all a
	// vertex shader hands on, so none of either is left out as unread. Each number handed on is one of its own: the driver
	// takes the two halves together, and of two that are the same it keeps one and works by their being the same.
	std::string otherHalf(const spirv_cross::Compiler& shader, const spirv_cross::ShaderResources& has, const bool vertex) {
		std::string head = "#version 450\n", body;
		uint32_t handed = 0;
		for (const auto& at : vertex ? has.stage_outputs : has.stage_inputs) {
			const auto& type = shader.get_type(at.type_id);
			if (type.basetype == spirv_cross::SPIRType::Struct) {
				continue;
			}
			const auto location = std::to_string(shader.get_decoration(at.id, spv::DecorationLocation));
			const auto name = "v" + location, kind = typeOf(type);
			const bool flat = shader.has_decoration(at.id, spv::DecorationFlat);
			const uint32_t many = type.array.empty() ? 1 : type.array[0];
			head += "layout(location = " + location + ") " + (flat ? "flat " : "") + (vertex ? "in " : "out ") + kind + " " + name
				+ (type.array.empty() ? "" : "[" + std::to_string(many) + "]") + ";\n";
			for (uint32_t n = 0; n < many; ++n) {
				const auto one = name + (type.array.empty() ? "" : "[" + std::to_string(n) + "]");
				for (uint32_t column = 0; column < type.columns; ++column) {
					const auto part = one + (type.columns > 1 ? "[" + std::to_string(column) + "]" : "");
					for (uint32_t row = 0; !vertex && row < type.vecsize; ++row) {
						const auto its = std::to_string(++handed);
						body += part + (type.vecsize == 1 ? "" : "[" + std::to_string(row) + "]") + " = "
							+ (numberOf(type) == "float" ? "sin(float(gl_VertexIndex) + " + its + ".0)" : numberOf(type) + "(gl_VertexIndex * " + its + ")") + ";\n";
					}
					if (!vertex) {
						continue;
					}
					const char* rest[] = { ")", ")", ", 0, 0)", ", 0)", ")" };
					body += "sum += vec4(" + part + rest[type.vecsize] + ";\n";
				}
			}
		}
		return vertex ? head + "layout(location = 0) out vec4 colour;\nvoid main() {\nvec4 sum = vec4(0);\n" + body + "colour = sum;\n}\n"
			: head + "void main() {\n" + body + "gl_Position = vec4(gl_VertexIndex);\n}\n";
	}

	// The shader's pipeline made and what the driver says of it, or why there is none.
	std::string count(const Device& on, const std::string& name) {
		const auto extension = std::filesystem::path(name.substr(0, name.find('?'))).extension().string();
		const bool vertex = extension == ".vs", compute = extension == ".cs";
		if (!vertex && !compute && extension != ".fs") {
			return "failed: neither a vertex shader, nor a pixel's, nor a compute one";
		}
		const auto stage = vertex ? ShaderStage::Vertex : compute ? ShaderStage::Compute : ShaderStage::Fragment;
		const auto flag = vertex ? VK_SHADER_STAGE_VERTEX_BIT : compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
		const Words code = SFE::Render::compileSpirv(stage, name, SFE::ShaderModule::ShaderBase::loadShaderCode(name), {});
		if (code.empty()) {
			return "failed: it does not compile";
		}
		const spirv_cross::Compiler shader(code);
		const auto has = shader.get_shader_resources();

		std::map<uint32_t, std::map<uint32_t, VkDescriptorSetLayoutBinding>> sets;
		const auto bind = [&](const auto& list, const VkDescriptorType type) {
			constexpr uint32_t kUnsized = 64; // an array with no length of its own
			for (const auto& one : list) {
				const auto& array = shader.get_type(one.type_id).array;
				const uint32_t binding = shader.get_decoration(one.id, spv::DecorationBinding);
				sets[shader.get_decoration(one.id, spv::DecorationDescriptorSet)][binding] = { binding, type, array.empty() ? 1 : array[0] == 0 ? kUnsized : array[0],
					static_cast<VkShaderStageFlags>(flag), nullptr };
			}
		};
		bind(has.uniform_buffers, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
		bind(has.storage_buffers, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
		bind(has.sampled_images, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
		bind(has.storage_images, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
		bind(has.separate_images, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
		bind(has.separate_samplers, VK_DESCRIPTOR_TYPE_SAMPLER);
		std::vector<VkDescriptorSetLayout> laid(sets.empty() ? 0 : sets.rbegin()->first + 1);
		for (uint32_t set = 0; set < laid.size(); ++set) {
			std::vector<VkDescriptorSetLayoutBinding> bindings;
			for (const auto& [_, binding] : sets[set]) {
				bindings.push_back(binding);
			}
			VkDescriptorSetLayoutCreateInfo desc{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
			desc.bindingCount = static_cast<uint32_t>(bindings.size());
			desc.pBindings = bindings.data();
			vkCreateDescriptorSetLayout(on.device, &desc, nullptr, &laid[set]);
		}
		const VkPushConstantRange push{ static_cast<VkShaderStageFlags>(flag), 0, 128 };
		VkPipelineLayoutCreateInfo layoutDesc{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		layoutDesc.setLayoutCount = static_cast<uint32_t>(laid.size());
		layoutDesc.pSetLayouts = laid.data();
		layoutDesc.pushConstantRangeCount = has.push_constant_buffers.empty() ? 0 : 1;
		layoutDesc.pPushConstantRanges = &push;
		VkPipelineLayout layout = VK_NULL_HANDLE;
		vkCreatePipelineLayout(on.device, &layoutDesc, nullptr, &layout);

		const auto stageOf = [&](const Words& words, const VkShaderStageFlagBits at) {
			VkShaderModuleCreateInfo desc{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
			desc.codeSize = words.size() * sizeof(uint32_t);
			desc.pCode = words.data();
			VkPipelineShaderStageCreateInfo made{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
			vkCreateShaderModule(on.device, &desc, nullptr, &made.module);
			made.stage = at;
			made.pName = "main";
			return made;
		};
		VkPipeline pipeline = VK_NULL_HANDLE;
		if (compute) {
			VkComputePipelineCreateInfo desc{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
			desc.flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
			desc.layout = layout;
			desc.stage = stageOf(code, VK_SHADER_STAGE_COMPUTE_BIT);
			vkCreateComputePipelines(on.device, VK_NULL_HANDLE, 1, &desc, nullptr, &pipeline);
		}
		else {
			const Words other = SFE::Render::compileSpirv(vertex ? ShaderStage::Fragment : ShaderStage::Vertex, "the other half of " + name, otherHalf(shader, has, vertex), {});
			if (other.empty()) {
				return "failed: no other half to a pipeline of it";
			}
			const VkPipelineShaderStageCreateInfo stages[] = { stageOf(vertex ? code : other, VK_SHADER_STAGE_VERTEX_BIT), stageOf(vertex ? other : code, VK_SHADER_STAGE_FRAGMENT_BIT) };
			std::vector<VkVertexInputAttributeDescription> attributes;
			std::vector<VkFormat> formats(vertex ? 1 : has.stage_outputs.size(), VK_FORMAT_R16G16B16A16_SFLOAT);
			for (const auto& at : vertex ? has.stage_inputs : has.stage_outputs) {
				const uint32_t location = shader.get_decoration(at.id, spv::DecorationLocation);
				const auto& type = shader.get_type(at.type_id);
				if (vertex) {
					attributes.push_back({ location, 0, formatOf(type, VK_FORMAT_R32G32B32A32_SFLOAT), location * 16 });
				}
				else if (location < formats.size()) {
					formats[location] = formatOf(type, VK_FORMAT_R16G16B16A16_SFLOAT);
				}
			}
			const VkVertexInputBindingDescription stream{ 0, 256, VK_VERTEX_INPUT_RATE_VERTEX };
			VkPipelineVertexInputStateCreateInfo input{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
			input.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
			input.pVertexAttributeDescriptions = attributes.data();
			input.vertexBindingDescriptionCount = attributes.empty() ? 0 : 1;
			input.pVertexBindingDescriptions = &stream;
			VkPipelineInputAssemblyStateCreateInfo assembly{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
			assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
			const VkViewport view{ 0, 0, 64, 64, 0, 1 };
			const VkRect2D scissor{ {}, { 64, 64 } };
			VkPipelineViewportStateCreateInfo viewport{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
			viewport.viewportCount = viewport.scissorCount = 1;
			viewport.pViewports = &view;
			viewport.pScissors = &scissor;
			VkPipelineRasterizationStateCreateInfo raster{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
			raster.lineWidth = 1.f;
			VkPipelineMultisampleStateCreateInfo samples{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
			samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
			std::vector<VkPipelineColorBlendAttachmentState> targets(formats.size());
			for (auto& target : targets) {
				target.colorWriteMask = 0xf;
			}
			VkPipelineColorBlendStateCreateInfo blend{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
			blend.attachmentCount = static_cast<uint32_t>(targets.size());
			blend.pAttachments = targets.data();
			VkPipelineDepthStencilStateCreateInfo depth{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
			VkPipelineRenderingCreateInfo rendering{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
			rendering.colorAttachmentCount = static_cast<uint32_t>(formats.size());
			rendering.pColorAttachmentFormats = formats.data();
			VkGraphicsPipelineCreateInfo desc{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering };
			desc.flags = VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
			desc.stageCount = 2;
			desc.pStages = stages;
			desc.pVertexInputState = &input;
			desc.pInputAssemblyState = &assembly;
			desc.pViewportState = &viewport;
			desc.pRasterizationState = &raster;
			desc.pMultisampleState = &samples;
			desc.pDepthStencilState = &depth;
			desc.pColorBlendState = &blend;
			desc.layout = layout;
			vkCreateGraphicsPipelines(on.device, VK_NULL_HANDLE, 1, &desc, nullptr, &pipeline);
		}
		if (!pipeline) {
			return "failed: the driver makes no pipeline of it";
		}

		const VkPipelineInfoKHR of{ VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, nullptr, pipeline };
		uint32_t many = 0;
		on.executables(on.device, &of, &many, nullptr);
		std::vector<VkPipelineExecutablePropertiesKHR> made(many, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR });
		on.executables(on.device, &of, &many, made.data());
		for (uint32_t n = 0; n < many; ++n) {
			if ((made[n].stages & flag) == 0) {
				continue;
			}
			const VkPipelineExecutableInfoKHR which{ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, nullptr, pipeline, n };
			uint32_t told = 0;
			on.statistics(on.device, &which, &told, nullptr);
			std::vector<VkPipelineExecutableStatisticKHR> statistics(told, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR });
			on.statistics(on.device, &which, &told, statistics.data());
			std::string line;
			for (const auto& one : statistics) {
				line += (line.empty() ? "" : "\t") + std::string(one.name) + "="
					+ std::to_string(one.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR ? static_cast<uint64_t>(one.value.f64) : one.value.u64);
			}
			return line;
		}
		return "failed: the driver tells nothing of it";
	}
}

int main(const int argc, char** argv) {
	Device device;
	if (argc != 4 || !makeDevice(device)) {
		std::printf(argc != 4 ? "shader_cost <content folder> <engine's folder> <file of names>\n" : "no driver that counts: Mesa's RADV with RADV_FORCE_FAMILY\n");
		return 1;
	}
	SFE::FileSystem::setRoot(argv[1]);
	SFE::FileSystem::setEngineRoot(argv[2]);
	std::vector<std::string> names;
	std::ifstream asked(argv[3]);
	for (std::string line; std::getline(asked, line);) {
		if (!line.empty()) {
			names.push_back(line);
		}
	}
	std::printf("%s\n", device.name.c_str());
	// The driver compiles on whichever thread asks it.
	std::atomic<size_t> next = 0;
	std::mutex saying;
	std::vector<std::jthread> hands;
	for (unsigned n = 0; n < (std::max)(1u, std::thread::hardware_concurrency()); ++n) {
		hands.emplace_back([&] {
			for (size_t at = next++; at < names.size(); at = next++) {
				const auto told = count(device, names[at]);
				std::lock_guard lock(saying);
				std::printf("%s\t%s\n", names[at].c_str(), told.c_str());
				std::fflush(stdout);
			}
		});
	}
	return 0; // the hands are waited for as they go
}

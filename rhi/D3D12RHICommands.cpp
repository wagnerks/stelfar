#ifdef _WIN32
#include "rhi/D3D12RHIImpl.h"

#include <algorithm>
#include <utility>
#include <cstring>

#include "rhi/SpirvCompiler.h"

namespace SFE::Render {
	using d12::ComPtr;
	using D3DCommon::live;

	namespace {
		// Direct3D's SV_VertexID counts from neither a draw's first vertex nor an indexed draw's base vertex, where Vulkan's
		// gl_VertexIndex counts from both: SPIRV-Cross adds SPIRV_Cross_BaseVertex, the one or the other a draw gives
		// (RhiDrawTests' AVertexNumberCountsFromTheDrawsFirstVertex). With the first vertex taken as counted in it, the
		// second part of the scene's lists of voxels and impostors (scene_args.cs) read the first part's entries and those
		// past them, left from frames before: far trees' shadows where none stood.

		constexpr D3D12_RESOURCE_STATES kTextureRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
		constexpr D3D12_RESOURCE_STATES kWrites = D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS
			| D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_STREAM_OUT;

		// A buffer read any way the compute queue has.
		constexpr D3D12_RESOURCE_STATES kBesideBufferRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
			| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_SOURCE;

		bool readOnly(const D3D12_RESOURCE_STATES state) {
			return (state & kWrites) == 0;
		}

		// Already there: the same state, or reads that hold the ones wanted.
		bool holds(const D3D12_RESOURCE_STATES current, const D3D12_RESOURCE_STATES wanted) {
			if (current == wanted) {
				return true;
			}
			return wanted != D3D12_RESOURCE_STATE_COMMON && current != D3D12_RESOURCE_STATE_COMMON && readOnly(wanted) && readOnly(current)
				&& (current & wanted) == wanted;
		}

		void topologyOf(const PrimitiveTopology topology, D3D12_PRIMITIVE_TOPOLOGY_TYPE& type, D3D_PRIMITIVE_TOPOLOGY& list) {
			switch (topology) {
			case PrimitiveTopology::Triangles: type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; list = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; return;
			case PrimitiveTopology::TriangleStrip: type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; list = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; return;
			case PrimitiveTopology::Lines: type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; list = D3D_PRIMITIVE_TOPOLOGY_LINELIST; return;
			case PrimitiveTopology::LineStrip: type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; list = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; return;
			case PrimitiveTopology::Points: type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT; list = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; return;
			case PrimitiveTopology::Patches: break;
			}
			type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			list = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
		}

		const char* stageName(const ShaderStage stage) {
			switch (stage) {
			case ShaderStage::Geometry: return "geometry";
			case ShaderStage::TessControl: return "tessellation control";
			case ShaderStage::TessEval: return "tessellation evaluation";
			default: return "this";
			}
		}

		// Integer targets are not blended: Direct3D refuses a pipeline that would.
		bool integerFormat(const DXGI_FORMAT format) {
			switch (format) {
			case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT:
			case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT:
			case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
			case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16B16A16_UINT:
			case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
			case DXGI_FORMAT_R10G10B10A2_UINT:
				return true;
			default:
				return false;
			}
		}
	}

	// ---- Shader modules ----

	ShaderModuleHandle D3D12RHI::createShaderModule(const ShaderModuleDesc& desc) {
		if (desc.stage == ShaderStage::Geometry || desc.stage == ShaderStage::TessControl || desc.stage == ShaderStage::TessEval) {
			RhiLog::warning("D3D12RHI: %s: no %s shaders on Direct3D here; the engine draws without", desc.name.c_str(), stageName(desc.stage));
			return {};
		}
		std::shared_lock shaders(m->shaders);
		const RhiHost* h = host();
		auto code = compileSpirv(desc.stage, desc.name, desc.source, m->cacheDir, [&] {
			if (h) {
				h->onShaderCompile(desc.name, false);
			}
		});
		if (h) {
			h->onShaderCompile(desc.name, true);
		}
		if (code.empty()) {
			RhiLog::fatal("D3D12RHI: shader %s did not compile", desc.name.c_str());
			return {};
		}
		d12::ShaderModule module;
		module.desc = { desc.stage, desc.name, {} };
		module.text = shaderTextKey(desc.source);
		module.reflection = D3DShader::reflect(code);
		if (!module.reflection.ok) {
			RhiLog::error("D3D12RHI: cannot read the bindings of %s: %s", desc.name.c_str(), module.reflection.error.c_str());
			return {};
		}
		module.spirv = std::move(code);
		ShaderModuleHandle handle;
		handle.id = m->modules.store(std::move(module));
		return handle;
	}

	void D3D12RHI::destroyShaderModule(const ShaderModuleHandle handle) {
		m->onDevice([impl = m.get(), id = handle.id] { impl->modules.recycle(id); });
	}

	// ---- Pipelines ----

	bool D3D12RHI::Impl::buildPipeline(d12::Pipeline& p) {
		const d12::ShaderModule* stages[2] = {};
		ShaderStage kinds[2] = { ShaderStage::Vertex, ShaderStage::Fragment };
		uint32_t stageCount = 1;
		if (p.compute) {
			stages[0] = live(modules, p.computeDesc.compute.id);
			kinds[0] = ShaderStage::Compute;
			if (!stages[0]) {
				RhiLog::error("D3D12RHI: a compute pipeline without its shader");
				return false;
			}
		}
		else {
			const auto& shaders = p.desc.shaders;
			if (shaders.geometry || shaders.tessControl || shaders.tessEval || p.desc.topology == PrimitiveTopology::Patches) {
				RhiLog::error("D3D12RHI: no geometry or tessellation stages on Direct3D here");
				return false;
			}
			stages[0] = live(modules, shaders.vertex.id);
			stages[1] = live(modules, shaders.fragment.id);
			// Both, as on the other backends: one that did not compile has no module, and nothing is drawn without it.
			if (!stages[0] || !stages[1]) {
				RhiLog::error("D3D12RHI: a graphics pipeline without its vertex or fragment shader");
				return false;
			}
			stageCount = 2;
		}
		const char* name = stages[0]->desc.name.c_str();

		// One table for the pipeline: its uniform buffers, what it reads, what it writes, each class's registers from 0 in
		// (set, binding) order and the same in every stage; the samplers in a table of their own.
		p.binds.clear();
		const auto bindOf = [&](const uint32_t set, const uint32_t binding) -> d12::PipelineBind& {
			for (auto& bind : p.binds) {
				if (bind.set == set && bind.binding == binding) {
					return bind;
				}
			}
			auto& made = p.binds.emplace_back();
			made.set = set;
			made.binding = binding;
			return made;
		};
		for (uint32_t s = 0; s < stageCount; ++s) {
			for (const auto& res : stages[s]->reflection.resources) {
				if (res.set >= d12::kMaxSets) {
					RhiLog::error("D3D12RHI: %s uses set %u; at most %u", stages[s]->desc.name.c_str(), res.set, d12::kMaxSets);
					return false;
				}
				if (res.count == 0) {
					RhiLog::error("D3D12RHI: %s has an array without a length at set %u binding %u", stages[s]->desc.name.c_str(), res.set, res.binding);
					return false;
				}
				auto& bind = bindOf(res.set, res.binding);
				bind.kind = res.kind;
				bind.count = (std::max)(bind.count, res.count);
				bind.stages[s] = true;
				// A storage buffer some stage writes is a uav in every stage, one view for the draw.
				if ((res.kind == D3DShader::ResourceKind::StorageBuffer && res.writable) || res.kind == D3DShader::ResourceKind::StorageImage) {
					bind.writable = true;
				}
			}
		}
		std::sort(p.binds.begin(), p.binds.end(), [](const auto& a, const auto& b) {
			return a.set != b.set ? a.set < b.set : a.binding < b.binding;
		});
		p.cbvCount = p.srvCount = p.uavCount = p.samplerCount = 0;
		for (auto& bind : p.binds) {
			switch (bind.kind) {
			case D3DShader::ResourceKind::UniformBuffer:
				bind.reg = p.cbvCount;
				p.cbvCount += bind.count;
				break;
			case D3DShader::ResourceKind::Texture:
				bind.reg = p.srvCount;
				p.srvCount += bind.count;
				bind.sampler = p.samplerCount;
				p.samplerCount += bind.count;
				break;
			case D3DShader::ResourceKind::StorageBuffer:
			case D3DShader::ResourceKind::StorageImage:
				if (bind.writable) {
					bind.reg = p.uavCount;
					p.uavCount += bind.count;
				}
				else {
					bind.reg = p.srvCount;
					p.srvCount += bind.count;
				}
				break;
			}
		}
		if (p.samplerCount > d12::kGpuSamplers - d12::kFixedSamplers) {
			RhiLog::error("D3D12RHI: %s samples %u textures; at most %u", name, p.samplerCount, d12::kGpuSamplers - d12::kFixedSamplers);
			return false;
		}

		// The pass's clip range for depth, as the other backends take it.
		const auto* pass = p.compute ? nullptr : rec.pass(p.desc.renderPass);
		const bool clipZeroToOne = pass && pass->desc.hasDepthStencil && pass->desc.depthAttachment.clipZeroToOne;

		std::vector<uint8_t> codes[2];
		p.usesVertexInfo = false;
		bool usesWorkgroups = false;
		p.pushSize = p.compute ? p.computeDesc.pushConstantSize : p.desc.pushConstantSize;
		for (uint32_t s = 0; s < stageCount; ++s) {
			const auto& module = *stages[s];
			p.pushSize = (std::max)(p.pushSize, module.reflection.pushConstantSize);
			D3DShader::HlslOptions options;
			options.shaderModel = 60;
			options.lastBeforeRaster = !p.compute && s == 0;
			options.halveClipZ = !p.compute && s == 0 && !clipZeroToOne;
			options.pushRegister = d12::kPushRegister;
			options.pushSpace = D3DCommon::kReservedSpace;
			options.vertexInfoRegister = d12::kVertexInfoRegister;
			options.vertexInfoSpace = D3DCommon::kReservedSpace;
			options.workgroupsRegister = d12::kWorkgroupsRegister;
			options.workgroupsSpace = D3DCommon::kReservedSpace;
			for (const auto& bind : p.binds) {
				if (bind.stages[s]) {
					options.slots.push_back({ bind.set, bind.binding, bind.reg, bind.reg, bind.reg, bind.sampler, 0,
						bind.kind == D3DShader::ResourceKind::StorageBuffer && bind.writable });
				}
			}
			if (!p.compute && s == 0 && stages[1]) {
				const auto& read = stages[1]->reflection.inputLocations;
				for (const uint32_t location : module.reflection.outputLocations) {
					if (std::find(read.begin(), read.end(), location) == read.end()) {
						options.unreadOutputs.push_back(location);
					}
				}
			}
			const auto hlsl = D3DShader::toHlsl(module.spirv, kinds[s], options);
			if (hlsl.text.empty()) {
				RhiLog::error("D3D12RHI: %s cannot be written as HLSL: %s", module.desc.name.c_str(), hlsl.error.c_str());
				return false;
			}
			if (!p.compute && s == 0) {
				p.usesVertexInfo = hlsl.usesVertexInfo;
			}
			usesWorkgroups = usesWorkgroups || hlsl.usesWorkgroups;
			std::string error;
			codes[s] = D3DShader::compile(hlsl.text, kinds[s], 60, module.desc.name, cacheDir, error);
			if (codes[s].empty()) {
				RhiLog::error("D3D12RHI: %s does not compile as HLSL:\n%s", module.desc.name.c_str(), error.c_str());
				return false;
			}
		}
		if (p.pushSize > d12::kPushBytes) {
			RhiLog::error("D3D12RHI: %s pushes %u bytes; at most %u", name, p.pushSize, d12::kPushBytes);
			return false;
		}

		// The root signature: the table, the samplers' table, the push constants, the draw's base vertex and instance, a
		// dispatch's group counts.
		std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
		const auto range = [&](const D3D12_DESCRIPTOR_RANGE_TYPE type, const uint32_t count) {
			if (count > 0) {
				ranges.push_back({ type, count, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND });
			}
		};
		range(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, p.cbvCount);
		range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, p.srvCount);
		range(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, p.uavCount);
		const D3D12_DESCRIPTOR_RANGE samplerRange{ D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, p.samplerCount, 0, 0, 0 };
		std::vector<D3D12_ROOT_PARAMETER> params;
		p.tableParam = p.samplerParam = p.pushParam = p.vertexInfoParam = p.workgroupsParam = -1;
		if (!ranges.empty()) {
			p.tableParam = static_cast<int>(params.size());
			auto& param = params.emplace_back();
			param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			param.DescriptorTable = { static_cast<UINT>(ranges.size()), ranges.data() };
			param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		}
		if (p.samplerCount > 0) {
			p.samplerParam = static_cast<int>(params.size());
			auto& param = params.emplace_back();
			param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			param.DescriptorTable = { 1, &samplerRange };
			param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		}
		if (p.pushSize > 0) {
			p.pushParam = static_cast<int>(params.size());
			auto& param = params.emplace_back();
			param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
			param.Descriptor = { d12::kPushRegister, D3DCommon::kReservedSpace };
			param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		}
		if (p.usesVertexInfo) {
			p.vertexInfoParam = static_cast<int>(params.size());
			auto& param = params.emplace_back();
			param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			param.Constants = { d12::kVertexInfoRegister, D3DCommon::kReservedSpace, 2 };
			param.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		}
		if (usesWorkgroups) {
			p.workgroupsParam = static_cast<int>(params.size());
			auto& param = params.emplace_back();
			param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			param.Constants = { d12::kWorkgroupsRegister, D3DCommon::kReservedSpace, 3 };
			param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		}
		const D3D12_ROOT_SIGNATURE_DESC rootDesc{ static_cast<UINT>(params.size()), params.data(), 0, nullptr,
			p.compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE : D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
		p.root = d12::makeRootSignature(device.Get(), rootDesc, name);
		if (!p.root) {
			return false;
		}
		p.psos.clear();
		p.infoSignatures = {};
		p.computePso.Reset();

		if (p.compute) {
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
			desc.pRootSignature = p.root.Get();
			desc.CS = { codes[0].data(), codes[0].size() };
			const HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&p.computePso));
			if (FAILED(hr)) {
				RhiLog::error("D3D12RHI: %s could not be made a compute pipeline (0x%08lX)", name, static_cast<unsigned long>(hr));
				drainMessages();
				return false;
			}
			p.label = pipelineLabel(stages[0]->desc.name);
			return true;
		}
		const auto& desc = p.desc;
		p.label = pipelineLabel(stages[0]->desc.name, stages[1] ? std::string_view(stages[1]->desc.name) : std::string_view{});
		p.vs = std::move(codes[0]);
		p.ps = std::move(codes[1]);

		p.elements.clear();
		if (!stages[0]->reflection.inputLocations.empty()) {
			for (const auto& attribute : desc.layout.attributes) {
				bool instanced = false;
				for (const auto& binding : desc.layout.bindings) {
					if (binding.binding == attribute.binding) {
						instanced = binding.inputRate == VertexInputRate::PerInstance;
					}
				}
				D3D12_INPUT_ELEMENT_DESC element{};
				element.SemanticName = "TEXCOORD";
				element.SemanticIndex = attribute.location;
				element.Format = D3DCommon::vertexFormat(attribute.format);
				element.InputSlot = attribute.binding;
				element.AlignedByteOffset = attribute.offset;
				element.InputSlotClass = instanced ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
				element.InstanceDataStepRate = instanced ? 1u : 0u;
				p.elements.push_back(element);
			}
		}
		p.strides = {};
		for (const auto& binding : desc.layout.bindings) {
			if (binding.binding < d12::kMaxVertexBuffers) {
				p.strides[binding.binding] = binding.stride;
			}
		}

		auto& ds = p.depth;
		ds = {};
		// As on OpenGL and Vulkan, depth is written only where it is tested.
		// By the rule every backend keeps (depthRule): a depth written with no test is a test that always passes.
		const DepthRule depth = depthRule(desc.depthStencilState);
		ds.DepthEnable = depth.test ? TRUE : FALSE;
		ds.DepthWriteMask = depth.write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
		ds.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(D3DCommon::compareFunc(depth.compare));
		const auto& stencil = desc.depthStencilState.stencil;
		ds.StencilEnable = stencil.enabled ? TRUE : FALSE;
		ds.StencilReadMask = stencil.compareMask;
		ds.StencilWriteMask = stencil.writeMask;
		D3D12_DEPTH_STENCILOP_DESC face{};
		face.StencilFailOp = static_cast<D3D12_STENCIL_OP>(D3DCommon::stencilOp(stencil.failOp));
		face.StencilDepthFailOp = static_cast<D3D12_STENCIL_OP>(D3DCommon::stencilOp(stencil.depthFailOp));
		face.StencilPassOp = static_cast<D3D12_STENCIL_OP>(D3DCommon::stencilOp(stencil.passOp));
		face.StencilFunc = static_cast<D3D12_COMPARISON_FUNC>(D3DCommon::compareFunc(stencil.compareOp));
		ds.FrontFace = face;
		ds.BackFace = face;
		p.stencilRef = stencil.reference;

		p.blend = {};
		auto& rt = p.blend.RenderTarget[0];
		rt.BlendEnable = desc.blend.enabled ? TRUE : FALSE;
		rt.LogicOpEnable = FALSE;
		rt.SrcBlend = static_cast<D3D12_BLEND>(D3DCommon::blendFactor(desc.blend.srcColor));
		rt.DestBlend = static_cast<D3D12_BLEND>(D3DCommon::blendFactor(desc.blend.dstColor));
		rt.BlendOp = D3D12_BLEND_OP_ADD;
		rt.SrcBlendAlpha = static_cast<D3D12_BLEND>(D3DCommon::blendFactor(desc.blend.srcAlpha.value_or(desc.blend.srcColor)));
		rt.DestBlendAlpha = static_cast<D3D12_BLEND>(D3DCommon::blendFactor(desc.blend.dstAlpha.value_or(desc.blend.dstColor)));
		rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
		rt.LogicOp = D3D12_LOGIC_OP_NOOP;
		rt.RenderTargetWriteMask = desc.colorWrite ? D3D12_COLOR_WRITE_ENABLE_ALL : 0;

		p.raster = {};
		p.raster.FillMode = desc.fillMode == PolygonFillMode::Line ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
		p.raster.CullMode = desc.cullMode == CullMode::None ? D3D12_CULL_MODE_NONE
			: desc.cullMode == CullMode::Front ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK;
		// The picture is turned over on its way to Direct3D (HlslOptions::lastBeforeRaster), and its windings with it.
		p.raster.FrontCounterClockwise = desc.frontFace == FrontFace::ClockWise ? TRUE : FALSE;
		p.raster.DepthClipEnable = TRUE;
		p.raster.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
		topologyOf(desc.topology, p.topologyType, p.topology);
		return true;
	}

	ID3D12PipelineState* D3D12RHI::Impl::psoFor(d12::Pipeline& p) {
		d12::PsoKey key = r.target;
		key.bias = p.desc.depthBias && !dynamicDepthBias ? r.bias : std::array<float, 3>{};
		for (const auto& [made, pso] : p.psos) {
			if (made == key) {
				return pso.Get();
			}
		}
		// A bias in the state object: one that moves every frame (a shadow cascade's, by its depth range) makes one a
		// frame, so only the latest few are kept, the oldest retired once the GPU is past it.
		constexpr size_t kBiasedKept = 8;
		if (key.bias != std::array<float, 3>{}) {
			size_t biased = 0;
			for (const auto& [made, pso] : p.psos) {
				biased += made.bias != std::array<float, 3>{} ? 1u : 0u;
			}
			if (biased >= kBiasedKept) {
				const auto oldest = std::find_if(p.psos.begin(), p.psos.end(), [](const auto& entry) {
					return entry.first.bias != std::array<float, 3>{};
				});
				if (oldest->second.Get() == r.pso) {
					r.pso = nullptr;
				}
				retire(oldest->second);
				p.psos.erase(oldest);
			}
		}
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = p.root.Get();
		desc.VS = { p.vs.data(), p.vs.size() };
		if (!p.ps.empty()) {
			desc.PS = { p.ps.data(), p.ps.size() };
		}
		desc.BlendState.IndependentBlendEnable = TRUE;
		for (uint32_t i = 0; i < 8; ++i) {
			auto& target = desc.BlendState.RenderTarget[i];
			target = p.blend.RenderTarget[0];
			if (i >= key.rtvCount || integerFormat(key.rtv[i])) {
				target.BlendEnable = FALSE;
			}
		}
		desc.SampleMask = UINT_MAX;
		desc.RasterizerState = p.raster;
		desc.RasterizerState.DepthBias = static_cast<INT>(key.bias[0] >= 0.f ? key.bias[0] + 0.5f : key.bias[0] - 0.5f);
		desc.RasterizerState.SlopeScaledDepthBias = key.bias[1];
		desc.RasterizerState.DepthBiasClamp = key.bias[2];
		desc.DepthStencilState = p.depth;
		if (key.dsv == DXGI_FORMAT_UNKNOWN) {
			desc.DepthStencilState.DepthEnable = FALSE;
			desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
			desc.DepthStencilState.StencilEnable = FALSE;
		}
		desc.InputLayout = { p.elements.empty() ? nullptr : p.elements.data(), static_cast<UINT>(p.elements.size()) };
		desc.PrimitiveTopologyType = p.topologyType;
		desc.NumRenderTargets = key.rtvCount;
		for (uint32_t i = 0; i < key.rtvCount; ++i) {
			desc.RTVFormats[i] = key.rtv[i];
		}
		desc.DSVFormat = key.dsv;
		desc.SampleDesc.Count = (std::max)(1u, key.samples);
		if (p.desc.depthBias && dynamicDepthBias) {
			desc.Flags = D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS;
		}
		ComPtr<ID3D12PipelineState> pso;
		const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
		if (FAILED(hr)) {
			// Remembered as it is: tried once for these targets, not every draw.
			RhiLog::error("D3D12RHI: %s could not be made for its pass's targets (0x%08lX)", p.label ? p.label : "a pipeline",
				static_cast<unsigned long>(hr));
			drainMessages();
		}
		p.psos.emplace_back(key, pso);
		return pso.Get();
	}

	PipelineHandle D3D12RHI::createGraphicsPipeline(const GraphicsPipelineDesc& desc) {
		if (!m->device) {
			return {};
		}
		d12::Pipeline pipeline;
		pipeline.desc = desc;
		std::shared_lock shaders(m->shaders);
		if (!m->buildPipeline(pipeline)) {
			return {};
		}
		PipelineHandle handle;
		handle.id = m->pipelines.store(std::move(pipeline));
		return handle;
	}

	PipelineHandle D3D12RHI::createComputePipeline(const ComputePipelineDesc& desc) {
		if (!m->device) {
			return {};
		}
		d12::Pipeline pipeline;
		pipeline.compute = true;
		pipeline.computeDesc = desc;
		std::shared_lock shaders(m->shaders);
		if (!m->buildPipeline(pipeline)) {
			return {};
		}
		PipelineHandle handle;
		handle.id = m->pipelines.store(std::move(pipeline));
		return handle;
	}

	void D3D12RHI::destroyGraphicsPipeline(const PipelineHandle pipeline) {
		m->onDevice([impl = m.get(), id = pipeline.id] {
			if (auto* p = impl->pipelines.get(id)) {
				impl->retire(p->root);
				impl->retire(p->computePso);
				for (auto& [key, pso] : p->psos) {
					impl->retire(pso);
				}
				for (auto& signature : p->infoSignatures) {
					impl->retire(signature);
				}
				impl->pipelines.recycle(id);
			}
		});
	}

	size_t D3D12RHI::reloadShaders() {
		const RhiHost* h = host();
		if (!h || !m->device) {
			return 0;
		}
		m->mailbox.drain();
		std::unique_lock shaders(m->shaders);
		std::vector<uint32_t> remade;
		m->modules.forEachLive([&](const uint32_t id, d12::ShaderModule& module) {
			if (module.desc.name.empty()) {
				return;
			}
			auto source = h->loadShaderSource(module.desc.name);
			if (source.empty() || shaderTextKey(source) == module.text) {
				return;
			}
			auto code = compileSpirv(module.desc.stage, module.desc.name, source, m->cacheDir);
			if (code.empty()) {
				RhiLog::error("D3D12RHI: %s does not compile; the old one stays", module.desc.name.c_str());
				return;
			}
			auto reflection = D3DShader::reflect(code);
			if (!reflection.ok) {
				RhiLog::error("D3D12RHI: cannot read the bindings of %s; the old one stays", module.desc.name.c_str());
				return;
			}
			module.text = shaderTextKey(source);
			module.spirv = std::move(code);
			module.reflection = std::move(reflection);
			remade.push_back(id);
		});
		if (remade.empty()) {
			return 0;
		}
		const auto uses = [&](const ShaderModuleHandle handle) {
			return handle.id != UINT32_MAX && std::find(remade.begin(), remade.end(), handle.id) != remade.end();
		};
		m->pipelines.forEachLive([&](uint32_t, d12::Pipeline& pipeline) {
			const bool affected = pipeline.compute ? uses(pipeline.computeDesc.compute)
				: uses(pipeline.desc.shaders.vertex) || uses(pipeline.desc.shaders.fragment);
			if (!affected) {
				return;
			}
			d12::Pipeline rebuilt = pipeline;
			if (m->buildPipeline(rebuilt)) {
				m->retire(pipeline.root);
				m->retire(pipeline.computePso);
				for (auto& [key, pso] : pipeline.psos) {
					m->retire(pso);
				}
				for (auto& signature : pipeline.infoSignatures) {
					m->retire(signature);
				}
				pipeline = std::move(rebuilt);
			}
		});
		return remade.size();
	}

	// ---- Recording ----

	CommandListHandle D3D12RHI::beginCommandList(const CommandListType type) {
		m->mailbox.drain();
		return m->rec.begin(type);
	}

	void D3D12RHI::endCommandList(const CommandListHandle cmd) {
		m->rec.end(cmd);
	}

	CommandListHandle D3D12RHI::cmdFork(const CommandListHandle cmd) {
		return worksBeside() && !gpuSerial() ? m->rec.fork(cmd) : cmd;
	}

	void D3D12RHI::cmdJoin(const CommandListHandle cmd, const CommandListHandle forked) {
		m->rec.join(cmd, forked);
	}

	bool D3D12RHI::worksBeside() const {
		return m && m->besideQueue;
	}

	void D3D12RHI::cmdBeginRenderPass(const CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) {
		m->rec.beginPass(cmd, beginInfo);
	}

	void D3D12RHI::cmdEndRenderPass(const CommandListHandle cmd) {
		m->rec.endPass(cmd);
	}

	void D3D12RHI::cmdBindPipeline(const CommandListHandle cmd, const PipelineHandle pipeline) {
		if (!m->rec.recording(cmd)) {
			return;
		}
		m->rec.bindPipeline(cmd, pipeline);
		if (const auto* bound = live(m->pipelines, pipeline.id)) {
			pipelineBound(cmd, bound->label);
		}
	}

	void D3D12RHI::cmdBindVertexBuffer(const CommandListHandle cmd, const uint32_t slot, const BufferHandle handle, const uint32_t offset) {
		m->rec.bindVertexBuffer(cmd, slot, handle, offset);
	}

	void D3D12RHI::cmdBindIndexBuffer(const CommandListHandle cmd, const BufferHandle handle, const IndexType type, const uint32_t offset) {
		m->rec.bindIndexBuffer(cmd, handle, type, offset);
	}

	void D3D12RHI::cmdBindDescriptorSets(const CommandListHandle cmd, const PipelineHandle layout, const uint32_t firstSet,
		const DescriptorSetHandle* sets, const uint32_t setCount, const uint32_t* dynamicOffsets, const uint32_t dynamicOffsetCount)
	{
		if (!m->rec.recording(cmd)) {
			return;
		}
		// At the point of the pipeline whose layout they are bound with: the one given, else the one bound last.
		const auto* pipeline = live(m->pipelines, layout.id);
		if (!pipeline) {
			pipeline = live(m->pipelines, m->rec.lastPipeline(cmd).id);
		}
		if (!pipeline) {
			RhiLog::error("D3D12RHI: cmdBindDescriptorSets with no pipeline to take the layout of; nothing bound");
			return;
		}
		m->rec.bindSets(cmd, pipeline->compute, firstSet, sets, setCount, dynamicOffsets, dynamicOffsetCount);
	}

	void D3D12RHI::cmdPushConstants(const CommandListHandle cmd, PipelineHandle, ShaderStage, const void* data, const uint32_t size) {
		m->rec.push(cmd, data, size);
	}

	void D3D12RHI::cmdDraw(const CommandListHandle cmd, const uint32_t vertexCount, const uint32_t instanceCount, const uint32_t firstVertex,
		const uint32_t firstInstance)
	{
		m->rec.draw(cmd, vertexCount, instanceCount, firstVertex, firstInstance);
	}

	void D3D12RHI::cmdDrawIndexed(const CommandListHandle cmd, const uint32_t indexCount, const uint32_t instanceCount, const uint32_t firstIndex,
		const int32_t vertexOffset, const uint32_t firstInstance)
	{
		m->rec.drawIndexed(cmd, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
	}

	void D3D12RHI::cmdDrawIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride)
	{
		D3DCommon::CmdDrawIndirect draw;
		draw.buffer = buffer;
		draw.offset = offset;
		draw.drawCount = drawCount;
		draw.stride = stride ? stride : 16u;
		m->rec.drawIndirect(cmd, draw);
	}

	void D3D12RHI::cmdDrawIndexedIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride)
	{
		D3DCommon::CmdDrawIndirect draw;
		draw.buffer = buffer;
		draw.offset = offset;
		draw.drawCount = drawCount;
		draw.stride = stride ? stride : 20u;
		draw.indexed = true;
		m->rec.drawIndirect(cmd, draw);
	}

	void D3D12RHI::cmdDrawIndexedIndirectCount(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset,
		const BufferHandle countBuffer, const size_t countOffset, const uint32_t maxDrawCount, const uint32_t stride)
	{
		D3DCommon::CmdDrawIndirect draw;
		draw.buffer = buffer;
		draw.offset = offset;
		draw.drawCount = maxDrawCount;
		draw.stride = stride ? stride : 20u;
		draw.indexed = true;
		draw.countBuffer = countBuffer;
		draw.countOffset = countOffset;
		m->rec.drawIndirect(cmd, draw);
	}

	void D3D12RHI::cmdDispatch(const CommandListHandle cmd, const uint32_t groupCountX, const uint32_t groupCountY, const uint32_t groupCountZ) {
		m->rec.dispatch(cmd, groupCountX, groupCountY, groupCountZ);
	}

	void D3D12RHI::cmdDispatchIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset) {
		m->rec.dispatchIndirect(cmd, buffer, offset);
	}

	void D3D12RHI::cmdBlit(const CommandListHandle cmd, const FramebufferHandle src, const FramebufferHandle dst, const BlitMask mask,
		const BlitFilter filter)
	{
		m->rec.blit(cmd, src, dst, mask, filter);
	}

	void D3D12RHI::cmdSetScissor(const CommandListHandle cmd, const int32_t x, const int32_t y, const uint32_t width, const uint32_t height) {
		m->rec.scissor(cmd, x, y, width, height);
	}

	void D3D12RHI::cmdSetDepthBias(const CommandListHandle cmd, const float constant, const float slope, const float clamp) {
		m->rec.depthBias(cmd, constant, slope, clamp);
	}

	void D3D12RHI::cmdPipelineBarrier(CommandListHandle, const PipelineBarrier&) {
		// The replay knows each resource's state and puts the barriers between its uses itself.
	}

	void D3D12RHI::cmdUpdateBuffer(const CommandListHandle cmd, const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		if (!m->rec.recording(cmd)) {
			return;
		}
		// At the call, ahead of every command of the list, which runs at its submit.
		m->mailbox.drain();
		if (auto* buffer = live(m->buffers, handle.id)) {
			m->writeBuffer(*buffer, offset, size, data);
		}
	}

	void D3D12RHI::cmdCopyBuffer(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst, const size_t srcOffset,
		const size_t dstOffset, const size_t size)
	{
		if (!m->rec.recording(cmd) || size == 0) {
			return;
		}
		const auto* source = live(m->buffers, src.id);
		const auto* destination = live(m->buffers, dst.id);
		if (!source || !destination || srcOffset + size > source->desc.size || dstOffset + size > destination->desc.size) {
			RhiLog::error("D3D12RHI: cmdCopyBuffer out of range src=%zu dst=%zu size=%zu", srcOffset, dstOffset, size);
			return;
		}
		m->rec.copyBuffer(cmd, { src, dst, srcOffset, dstOffset, size });
	}

	void D3D12RHI::cmdCopyTexture(const CommandListHandle cmd, const TextureHandle src, const TextureHandle dst, const TextureCopy* copies,
		const size_t count)
	{
		const auto* source = live(m->textures, src.id);
		const auto* destination = live(m->textures, dst.id);
		if (source && destination) {
			m->rec.copyTexture(cmd, src, source->desc, dst, destination->desc, copies, count);
		}
	}

	void D3D12RHI::cmdBeginRegion(const CommandListHandle cmd, const char* name) {
		m->rec.region(cmd, name);
	}

	void D3D12RHI::cmdEndRegion(const CommandListHandle cmd) {
		m->rec.endRegion(cmd);
	}

	// ---- States ----

	void D3D12RHI::Impl::rawState(ID3D12Resource* resource, D3D12_RESOURCE_STATES& current, const D3D12_RESOURCE_STATES wanted) {
		if (!resource || holds(current, wanted)) {
			return;
		}
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = resource;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		barrier.Transition.StateBefore = current;
		barrier.Transition.StateAfter = wanted;
		barriers.push_back(barrier);
		current = wanted;
	}

	void D3D12RHI::Impl::bufferState(d12::Buffer& buffer, D3D12_RESOURCE_STATES state) {
		if (buffer.upload || !buffer.resource) {
			return; // upload memory: read where it is, in the one state it has
		}
		const bool writes = !readOnly(state);
		if (onBeside) {
			if (buffer.beside == d12::BesideUse::None) {
				besideBuffers.push_back(&buffer);
			}
			buffer.beside = (std::max)(buffer.beside, writes ? d12::BesideUse::Written : d12::BesideUse::Read);
			rawState(buffer.resource.Get(), buffer.besideState, writes ? state : kBesideBufferRead);
			return;
		}
		if (besideOpen) {
			noticeBeside(buffer.beside, writes, buffer.warnedBeside, buffer.desc.debugName);
		}
		// Every read at once, so a buffer read as vertices, constants and arguments is not moved between them.
		if (state != D3D12_RESOURCE_STATE_COMMON && !writes) {
			state = D3D12_RESOURCE_STATE_GENERIC_READ;
		}
		rawState(buffer.resource.Get(), buffer.state, state);
	}

	void D3D12RHI::Impl::textureState(d12::Texture& texture, const D3D12_RESOURCE_STATES state, const uint32_t firstLevel, uint32_t levelCount,
		const uint32_t firstLayer, uint32_t layerCount)
	{
		if (!texture.resource || firstLevel >= texture.levels || firstLayer >= texture.layers) {
			return;
		}
		levelCount = (std::min)(levelCount, texture.levels - firstLevel);
		layerCount = (std::min)(layerCount, texture.layers - firstLayer);
		const auto eachSub = [&](auto&& call) {
			for (uint32_t plane = 0; plane < texture.planes; ++plane) {
				for (uint32_t layer = firstLayer; layer < firstLayer + layerCount; ++layer) {
					for (uint32_t level = firstLevel; level < firstLevel + levelCount; ++level) {
						call(subresource(texture, level, layer, plane));
					}
				}
			}
		};
		if (onBeside) {
			eachSub([&](const UINT sub) { besideState(texture, state, sub); });
			return;
		}
		if (besideOpen && !texture.beside.empty()) {
			eachSub([&](const UINT sub) {
				noticeBeside(texture.beside[sub], !holds(texture.states[sub], state), texture.warnedBeside, texture.desc.debugName);
			});
		}
		const auto transition = [&](const UINT sub, const D3D12_RESOURCE_STATES before) {
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = texture.resource.Get();
			barrier.Transition.Subresource = sub;
			barrier.Transition.StateBefore = before;
			barrier.Transition.StateAfter = state;
			barriers.push_back(barrier);
		};
		if (levelCount == texture.levels && layerCount == texture.layers) {
			// The whole texture in one state: one barrier.
			const auto first = texture.states.front();
			if (std::all_of(texture.states.begin(), texture.states.end(), [&](const auto s) { return s == first; })) {
				if (!holds(first, state)) {
					transition(D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, first);
					std::fill(texture.states.begin(), texture.states.end(), state);
				}
				return;
			}
		}
		eachSub([&](const UINT sub) {
			auto& current = texture.states[sub];
			if (!holds(current, state)) {
				transition(sub, current);
				current = state;
			}
		});
	}

	void D3D12RHI::Impl::besideState(d12::Texture& texture, const D3D12_RESOURCE_STATES state, const UINT sub) {
		if (texture.beside.empty()) {
			texture.beside.assign(texture.states.size(), d12::BesideUse::None);
			besideTextures.push_back(&texture);
		}
		auto& use = texture.beside[sub];
		auto& current = texture.states[sub];
		const auto transition = [&](std::vector<D3D12_RESOURCE_BARRIER>& where, const D3D12_RESOURCE_STATES to) {
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = texture.resource.Get();
			barrier.Transition.Subresource = sub;
			barrier.Transition.StateBefore = current;
			barrier.Transition.StateAfter = to;
			where.push_back(barrier);
			current = to;
		};
		constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; // all its queue knows of being sampled
		if (use == d12::BesideUse::Written) {
			// Its own by now, moved on its own list.
			const auto wanted = readOnly(state) ? kRead : state;
			if (!holds(current, wanted)) {
				transition(barriers, wanted);
			}
			return;
		}
		if (readOnly(state)) {
			// For the drawing's shaders too: both read it at once.
			if (!holds(current, kTextureRead)) {
				transition(aheadBarriers, kTextureRead);
			}
			use = d12::BesideUse::Read;
			return;
		}
		if (use == d12::BesideUse::Read) {
			// Read there before: handed over as its queue reads it, then moved to be written on its own list.
			if (current != kRead) {
				flushAhead();
				transition(aheadBarriers, kRead);
			}
			transition(barriers, state);
		}
		else if (current != state) {
			transition(aheadBarriers, state);
		}
		use = d12::BesideUse::Written;
	}

	void D3D12RHI::Impl::flushAhead() {
		if (!aheadBarriers.empty()) {
			besideList->ResourceBarrier(static_cast<UINT>(aheadBarriers.size()), aheadBarriers.data());
			aheadBarriers.clear();
		}
	}

	void D3D12RHI::Impl::noticeBeside(const d12::BesideUse use, const bool alone, bool& warned, const char* name) {
		if (use == d12::BesideUse::None || (use == d12::BesideUse::Read && !alone) || warned) {
			return;
		}
		warned = true;
		RhiLog::error("D3D12RHI: the drawing %s '%s' while the work beside it (cmdFork) %s it: join them first", alone ? "takes" : "reads",
			name ? name : "a resource", use == d12::BesideUse::Written ? "writes" : "reads");
	}

	// A command's arguments read from a buffer the same command writes (the counts of a walk's next step, kept in the
	// buffer its shader counts into): no state of Direct3D 12's is both read as arguments and written, and the buffer as
	// the shader wrote it left the arguments read as it was not. Those are copied first, the buffer read as it stands
	// before the command, into one of the RHI's own the command reads them from. Called with the command's uses applied.
	void D3D12RHI::Impl::argumentsApart(const bool compute, ArgumentsRead* reads, const size_t count) {
		const auto& uses = r.point[compute ? 1 : 0].uses;
		const auto writes = [&](const uint32_t id) {
			return std::any_of(uses.begin(), uses.end(), [&](const auto& use) { return !use.texture && use.uav && use.id == id; });
		};
		bool apart[2] = {};
		uint64_t need = 0;
		for (size_t i = 0; i < count && i < 2; ++i) {
			auto& read = reads[i];
			read.from = read.buffer->resource.Get();
			read.at = read.offset;
			apart[i] = read.bytes > 0 && writes(read.id);
			if (apart[i]) {
				read.at = need;
				need = d12::roundUp(need + read.bytes, 16u);
			}
		}
		if (need > scratch.argumentsBytes) {
			uint64_t capacity = 4096;
			while (capacity < need) {
				capacity *= 2;
			}
			retire(scratch.arguments);
			scratch.arguments.Reset();
			scratch.argumentsBytes = 0;
			const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = capacity;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			checkHr(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
				IID_PPV_ARGS(&scratch.arguments)), "the arguments copied apart");
			scratch.argumentsState = D3D12_RESOURCE_STATE_COMMON;
			scratch.argumentsBytes = scratch.arguments ? capacity : 0;
		}
		if (need > 0 && scratch.arguments) {
			// The command's own states first; then each buffer copied from read as it stands, and put back as the command
			// writes it.
			flushBarriers();
			for (size_t i = 0; i < count && i < 2; ++i) {
				if (apart[i]) {
					bufferState(*reads[i].buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
				}
			}
			rawState(scratch.arguments.Get(), scratch.argumentsState, D3D12_RESOURCE_STATE_COPY_DEST);
			flushBarriers();
			for (size_t i = 0; i < count && i < 2; ++i) {
				if (apart[i]) {
					list->CopyBufferRegion(scratch.arguments.Get(), reads[i].at, reads[i].from, reads[i].offset, reads[i].bytes);
					reads[i].from = scratch.arguments.Get();
					bufferState(*reads[i].buffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}
			}
			rawState(scratch.arguments.Get(), scratch.argumentsState, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		}
		for (size_t i = 0; i < count && i < 2; ++i) {
			if (!apart[i] || !scratch.arguments) {
				reads[i].from = reads[i].buffer->resource.Get();
				reads[i].at = reads[i].offset;
				bufferState(*reads[i].buffer, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
			}
		}
	}

	void D3D12RHI::Impl::uavBarrier() {
		D3D12_RESOURCE_BARRIER barrier{};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		barrier.UAV.pResource = nullptr;
		barriers.push_back(barrier);
		uavPending = false;
	}

	void D3D12RHI::Impl::flushBarriers() {
		if (barriers.empty()) {
			return;
		}
		if (!listOpen) {
			beginList();
		}
		list->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
		barriers.clear();
	}

	// ---- Replay ----

	d12::Pipeline* D3D12RHI::Impl::bound(const bool compute) {
		auto* pipeline = live(pipelines, r.point[compute ? 1 : 0].pipeline);
		return pipeline && pipeline->compute == compute ? pipeline : nullptr;
	}

	void D3D12RHI::Impl::resetReplayState() {
		r.pso = nullptr;
		r.biasSetValid = false;
		r.topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
		r.stencilRef = UINT32_MAX;
		r.baseVertex = INT_MIN;
		r.baseInstance = 0;
		for (auto& point : r.point) {
			point.root = nullptr;
			point.bindsDirty = true;
			point.pushDirty = true;
		}
		r.vertexDirty = true;
	}

	void D3D12RHI::Impl::endPass() {
		if (r.inPass) {
			discardAttachments(true);
		}
		r.inPass = false;
		r.attachments.clear();
		r.framebuffer = UINT32_MAX;
	}

	bool D3D12RHI::Impl::drawReady(const char* command) {
		if (!bound(false)) {
			RhiLog::error("D3D12RHI: %s with no live graphics pipeline bound, dropped", command);
			return false;
		}
		if (!r.inPass) {
			RhiLog::error("D3D12RHI: %s outside a render pass, dropped", command);
			return false;
		}
		return true;
	}

	bool D3D12RHI::Impl::indexedIndirectAllowed(const char* command) const {
		if (r.indexOffset == 0) {
			return true;
		}
		RhiLog::error("D3D12RHI: %s with the index buffer bound at offset %u, dropped: an indexed indirect draw takes indices from "
			"the buffer's start on every backend (cmdBindIndexBuffer)", command, r.indexOffset);
		return false;
	}

	void D3D12RHI::Impl::discardAttachments(const bool atEnd) {
		const auto* pass = rec.pass(r.renderPass);
		auto* fb = live(framebuffers, r.framebuffer);
		if (!pass || !fb) {
			return;
		}
		// Each subresource the pass draws into, as it put them in their states (execBeginPass); a depth's depth plane.
		const auto discard = [&](const FramebufferAttachmentDesc& attachment, const bool depth) {
			auto* texture = live(textures, attachment.texture.id);
			// A depth is let go of whole or not at all.
			if (!texture || !texture->resource || (depth && !r.passWhole)) {
				return;
			}
			const bool all = attachment.layer == UINT32_MAX || texture->desc.dimension == TextureDimension::Tex3D;
			const uint32_t firstLayer = all ? 0u : attachment.layer;
			const uint32_t layerCount = all ? texture->layers : 1u;
			for (uint32_t layer = firstLayer; layer < firstLayer + layerCount && layer < texture->layers; ++layer) {
				const D3D12_DISCARD_REGION region{ r.passWhole ? 0u : 1u, r.passWhole ? nullptr : &r.passArea,
					subresource(*texture, attachment.mipLevel, layer), 1 };
				list->DiscardResource(texture->resource.Get(), &region);
			}
		};
		for (uint32_t i = 0; i < pass->desc.colorAttachmentCount && i < fb->desc.colorAttachments.size(); ++i) {
			const auto& attachment = pass->desc.colorAttachments[i];
			if (atEnd ? attachment.storeOp == AttachmentStoreOp::DontCare : attachment.loadOp == AttachmentLoadOp::DontCare) {
				discard(fb->desc.colorAttachments[i], false);
			}
		}
		if (pass->desc.hasDepthStencil && fb->hasDsv && fb->desc.depthStencilAttachment) {
			const auto& attachment = pass->desc.depthAttachment;
			if (atEnd ? attachment.storeOp == AttachmentStoreOp::DontCare : attachment.loadOp == AttachmentLoadOp::DontCare) {
				discard(*fb->desc.depthStencilAttachment, true);
			}
		}
	}

	bool D3D12RHI::Impl::applyBinds(const bool compute) {
		auto& point = r.point[compute ? 1 : 0];
		auto* p = bound(compute);
		if (!p) {
			return false;
		}
		if (!point.bindsDirty) {
			return true;
		}
		point.bindsDirty = false;
		point.uses.clear();
		point.writes = false;

		const uint32_t total = p->cbvCount + p->srvCount + p->uavCount;
		size_t table = 0;
		if (total > 0) {
			table = allocViews(total);
			if (table == SIZE_MAX) {
				return false;
			}
		}
		const auto copy = [&](const size_t at, const D3D12_CPU_DESCRIPTOR_HANDLE from) {
			device->CopyDescriptorsSimple(1, gpuViewCpu(table + at), from, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		};
		std::vector<uint32_t> serials(p->samplerCount, 0);
		std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> samplerCpu(p->samplerCount, defaultSampler);
		const auto dynamicOffset = [&](const uint32_t set, const uint32_t binding, const uint32_t element) -> size_t {
			for (const auto& entry : point.dynamic[set]) {
				if (entry.binding == binding && entry.element == element) {
					return entry.offset;
				}
			}
			return 0;
		};

		for (const auto& bind : p->binds) {
			const D3DCommon::BindingData* data = nullptr;
			if (const auto& set = point.sets[bind.set]) {
				for (const auto& binding : *set) {
					if (binding.binding == bind.binding) {
						data = &binding;
						break;
					}
				}
			}
			for (uint32_t e = 0; e < bind.count; ++e) {
				switch (bind.kind) {
				case D3DShader::ResourceKind::UniformBuffer: {
					const size_t at = bind.reg + e;
					const auto* info = data && e < data->buffers.size() ? &data->buffers[e] : nullptr;
					auto* buffer = info ? live(buffers, info->buffer.id) : nullptr;
					const size_t offset = info ? info->offset + dynamicOffset(bind.set, bind.binding, e) : 0;
					if (!buffer || offset >= buffer->desc.size) {
						copy(at, nullConstants);
						break;
					}
					size_t range = info->range ? info->range : buffer->desc.size - offset;
					range = (std::min)((std::max)(range, size_t{ 16 }), size_t{ 65536 });
					size_t bytes = d12::roundUp(range, d12::kConstantAlign);
					D3D12_GPU_VIRTUAL_ADDRESS address = 0;
					if (offset % d12::kConstantAlign == 0) {
						address = buffer->address + offset;
						bytes = (std::min)(bytes, buffer->bytes - offset);
						point.uses.push_back({ false, false, info->buffer.id, 0 });
					}
					else {
						// A window a view cannot start at: copied where one can.
						if (scratch.constantsAt + bytes > d12::kConstantScratch) {
							scratch.constantsAt = 0;
						}
						bufferState(*buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
						rawState(scratch.constants.Get(), scratch.constantsState, D3D12_RESOURCE_STATE_COPY_DEST);
						flushBarriers();
						list->CopyBufferRegion(scratch.constants.Get(), scratch.constantsAt, buffer->resource.Get(), offset,
							(std::min)(range, buffer->bytes - offset));
						rawState(scratch.constants.Get(), scratch.constantsState, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
						address = scratch.constants->GetGPUVirtualAddress() + scratch.constantsAt;
						scratch.constantsAt += bytes;
					}
					const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{ address, static_cast<UINT>(bytes) };
					device->CreateConstantBufferView(&cbv, gpuViewCpu(table + at));
					break;
				}
				case D3DShader::ResourceKind::StorageBuffer: {
					const size_t at = (bind.writable ? p->cbvCount + p->srvCount : p->cbvCount) + bind.reg + e;
					const auto* info = data && e < data->buffers.size() ? &data->buffers[e] : nullptr;
					auto* buffer = info ? live(buffers, info->buffer.id) : nullptr;
					if (!buffer) {
						copy(at, bind.writable ? nullBufferUav : nullBuffer);
						break;
					}
					const size_t offset = info->offset + dynamicOffset(bind.set, bind.binding, e);
					const size_t range = info->range ? info->range : buffer->desc.size - (std::min)(offset, buffer->desc.size);
					if (bind.writable) {
						writeBufferUav(gpuViewCpu(table + at), *buffer, offset, range);
						if (!buffer->upload) {
							point.uses.push_back({ false, true, info->buffer.id, 0 });
							point.writes = true;
							gpuWrote(info->buffer.id);
						}
					}
					else {
						writeBufferSrv(gpuViewCpu(table + at), *buffer, offset, range);
						point.uses.push_back({ false, false, info->buffer.id, 0 });
					}
					break;
				}
				case D3DShader::ResourceKind::Texture: {
					const size_t at = p->cbvCount + bind.reg + e;
					const auto* image = data && e < data->images.size() ? &data->images[e] : nullptr;
					auto* texture = image ? live(textures, image->texture.id) : nullptr;
					const auto* sampler = image ? live(samplers, image->sampler.id) : nullptr;
					copy(at, texture ? texture->srv : nullTexture);
					if (texture) {
						point.uses.push_back({ true, false, image->texture.id, 0 });
					}
					serials[bind.sampler + e] = sampler ? sampler->serial : 0u;
					samplerCpu[bind.sampler + e] = sampler ? sampler->cpu : defaultSampler;
					break;
				}
				case D3DShader::ResourceKind::StorageImage: {
					const size_t at = p->cbvCount + p->srvCount + bind.reg + e;
					const auto* image = data && e < data->images.size() ? &data->images[e] : nullptr;
					auto* texture = image ? live(textures, image->texture.id) : nullptr;
					const auto view = texture ? textureUav(*texture, image->mipLevel) : D3D12_CPU_DESCRIPTOR_HANDLE{};
					copy(at, view.ptr ? view : nullBufferUav);
					if (view.ptr) {
						point.uses.push_back({ true, true, image->texture.id, image->mipLevel });
						point.writes = true;
					}
					break;
				}
				}
			}
		}

		if (p->tableParam >= 0) {
			if (compute) {
				list->SetComputeRootDescriptorTable(static_cast<UINT>(p->tableParam), gpuView(table));
			}
			else {
				list->SetGraphicsRootDescriptorTable(static_cast<UINT>(p->tableParam), gpuView(table));
			}
		}
		if (p->samplerParam >= 0) {
			const uint32_t first = samplerTable(serials, samplerCpu);
			if (first == UINT32_MAX) {
				return false;
			}
			if (compute) {
				list->SetComputeRootDescriptorTable(static_cast<UINT>(p->samplerParam), gpuSampler(first));
			}
			else {
				list->SetGraphicsRootDescriptorTable(static_cast<UINT>(p->samplerParam), gpuSampler(first));
			}
		}
		return true;
	}

	void D3D12RHI::Impl::applyUses(const bool compute) {
		auto& point = r.point[compute ? 1 : 0];
		bool storage = false;
		for (const auto& use : point.uses) {
			storage = storage || use.uav;
			if (use.texture) {
				if (use.uav) {
					if (auto* texture = live(textures, use.id)) {
						textureState(*texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, use.level, 1);
					}
				}
				continue;
			}
			// A buffer in one state for the whole draw, whichever of its bindings come first: written where any of them
			// writes it, a binding that reads it then reading it there. One barrier for it, where a state for each
			// binding in turn moved it read, written, read again within one batch, and left it as the last binding read it.
			const auto same = [&](const auto& other) { return !other.texture && other.id == use.id; };
			if (std::find_if(std::as_const(point.uses).data(), &use, same) != &use) {
				continue;
			}
			const bool written = std::any_of(point.uses.begin(), point.uses.end(), [&](const auto& other) { return same(other) && other.uav; });
			if (auto* buffer = live(buffers, use.id)) {
				bufferState(*buffer, written ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_GENERIC_READ);
			}
		}
		// What is sampled: all of it but the pass's targets and the levels written here, which stay as they are.
		for (const auto& use : point.uses) {
			if (!use.texture || use.uav) {
				continue;
			}
			auto* texture = live(textures, use.id);
			if (!texture) {
				continue;
			}
			const bool attached = std::any_of(r.attachments.begin(), r.attachments.end(), [&](const auto& a) { return a.first == use.id; });
			const bool written = std::any_of(point.uses.begin(), point.uses.end(), [&](const auto& u) { return u.texture && u.uav && u.id == use.id; });
			if (!attached && !written) {
				textureState(*texture, kTextureRead);
				continue;
			}
			for (uint32_t layer = 0; layer < texture->layers; ++layer) {
				for (uint32_t level = 0; level < texture->levels; ++level) {
					const UINT sub = subresource(*texture, level, layer);
					const bool kept = std::any_of(r.attachments.begin(), r.attachments.end(), [&](const auto& a) { return a.first == use.id && a.second == sub; })
						|| std::any_of(point.uses.begin(), point.uses.end(), [&](const auto& u) { return u.texture && u.uav && u.id == use.id && u.level == level; });
					if (!kept) {
						textureState(*texture, kTextureRead, level, 1, layer, 1);
					}
				}
			}
		}
		if (storage && uavPending) {
			uavBarrier();
		}
	}

	bool D3D12RHI::Impl::prepareDraw() {
		auto* p = bound(false);
		if (!p || !r.inPass) {
			return false;
		}
		auto& point = r.point[0];
		if (point.root != p->root.Get()) {
			list->SetGraphicsRootSignature(p->root.Get());
			point.root = p->root.Get();
			point.bindsDirty = true;
			point.pushDirty = true;
			r.baseVertex = INT_MIN;
		}
		auto* pso = psoFor(*p);
		if (!pso) {
			return false;
		}
		const bool psoChanged = pso != r.pso;
		if (psoChanged) {
			list->SetPipelineState(pso);
			r.pso = pso;
		}
		if (p->desc.depthBias && dynamicDepthBias && (psoChanged || !r.biasSetValid || r.biasSet != r.bias)) {
			list9->RSSetDepthBias(r.bias[0], r.bias[2], r.bias[1]);
			r.biasSet = r.bias;
			r.biasSetValid = true;
		}
		if (r.topology != p->topology) {
			list->IASetPrimitiveTopology(p->topology);
			r.topology = p->topology;
		}
		if (r.stencilRef != p->stencilRef) {
			list->OMSetStencilRef(p->stencilRef);
			r.stencilRef = p->stencilRef;
		}
		if (!applyBinds(false)) {
			return false;
		}
		applyUses(false);
		if (point.pushDirty && p->pushParam >= 0) {
			const auto staged = stage(d12::kPushBytes, d12::kConstantAlign, true);
			if (staged) {
				std::memcpy(staged.data, r.push.data(), d12::kPushBytes);
				list->SetGraphicsRootConstantBufferView(static_cast<UINT>(p->pushParam), staged.address);
			}
		}
		point.pushDirty = false;

		for (const auto& vertex : r.vertex) {
			if (auto* buffer = live(buffers, vertex.buffer.id)) {
				bufferState(*buffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			}
		}
		auto* index = live(buffers, r.index.id);
		if (index) {
			bufferState(*index, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		}
		if (r.vertexDirty) {
			r.vertexDirty = false;
			std::array<D3D12_VERTEX_BUFFER_VIEW, d12::kMaxVertexBuffers> views{};
			uint32_t count = 0;
			for (uint32_t slot = 0; slot < d12::kMaxVertexBuffers; ++slot) {
				const auto* buffer = live(buffers, r.vertex[slot].buffer.id);
				if (!buffer || r.vertex[slot].offset >= buffer->bytes) {
					continue;
				}
				views[slot].BufferLocation = buffer->address + r.vertex[slot].offset;
				views[slot].SizeInBytes = static_cast<UINT>(buffer->bytes - r.vertex[slot].offset);
				views[slot].StrideInBytes = p->strides[slot];
				count = slot + 1;
			}
			if (count > 0) {
				list->IASetVertexBuffers(0, count, views.data());
			}
			if (index && r.indexOffset < index->bytes) {
				const D3D12_INDEX_BUFFER_VIEW view{ index->address + r.indexOffset, static_cast<UINT>(index->bytes - r.indexOffset),
					r.indexType == IndexType::Uint32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT };
				list->IASetIndexBuffer(&view);
			}
		}
		flushBarriers();
		return true;
	}

	void D3D12RHI::Impl::applyVertexInfo(const int32_t baseVertex, const uint32_t baseInstance) {
		auto* p = bound(false);
		if (!p || p->vertexInfoParam < 0 || (baseVertex == r.baseVertex && baseInstance == r.baseInstance)) {
			return;
		}
		const int32_t values[2] = { baseVertex, static_cast<int32_t>(baseInstance) };
		list->SetGraphicsRoot32BitConstants(static_cast<UINT>(p->vertexInfoParam), 2, values, 0);
		r.baseVertex = baseVertex;
		r.baseInstance = baseInstance;
	}

	void D3D12RHI::Impl::execBeginPass(const D3DCommon::CmdBeginPass& cmd) {
		endPass();
		const auto* pass = rec.pass(cmd.info.renderPass);
		auto* fb = live(framebuffers, cmd.info.framebuffer.id);
		if (!pass || !fb) {
			// The window is never a pass's target: a pass draws into a framebuffer made for it, blitted to the window.
			RhiLog::error("D3D12RHI: cmdBeginRenderPass: %s is not live; refused", !pass ? "the render pass" : "the framebuffer");
			return;
		}
		d12::PsoKey target{};
		uint32_t samples = 1;
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, 8> rtvs{};
		const auto count = static_cast<uint32_t>((std::min)(fb->rtvs.size(), rtvs.size()));
		// The targets in their states for the pass, and kept so while it lasts.
		const auto attach = [&](d12::Texture& texture, const uint32_t id, const FramebufferAttachmentDesc& attachment, const D3D12_RESOURCE_STATES state) {
			const bool volume = texture.desc.dimension == TextureDimension::Tex3D;
			const bool all = attachment.layer == UINT32_MAX || volume;
			const uint32_t firstLayer = all ? 0u : attachment.layer;
			const uint32_t layerCount = all ? texture.layers : 1u;
			textureState(texture, state, attachment.mipLevel, 1, firstLayer, layerCount);
			for (uint32_t layer = firstLayer; layer < firstLayer + layerCount && layer < texture.layers; ++layer) {
				r.attachments.emplace_back(id, subresource(texture, attachment.mipLevel, layer));
			}
			samples = (std::max)(1u, texture.desc.sampleCount);
		};
		for (uint32_t i = 0; i < count; ++i) {
			const auto& attachment = fb->desc.colorAttachments[i];
			auto* texture = live(textures, attachment.texture.id);
			if (!texture) {
				continue;
			}
			attach(*texture, attachment.texture.id, attachment, D3D12_RESOURCE_STATE_RENDER_TARGET);
			rtvs[i] = fb->rtvs[i];
			target.rtv[i] = texture->info.view;
		}
		target.rtvCount = count;
		const D3D12_CPU_DESCRIPTOR_HANDLE* dsv = nullptr;
		if (pass->desc.hasDepthStencil && fb->hasDsv && fb->desc.depthStencilAttachment) {
			const auto& attachment = *fb->desc.depthStencilAttachment;
			if (auto* texture = live(textures, attachment.texture.id)) {
				attach(*texture, attachment.texture.id, attachment, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				dsv = &fb->dsv;
				target.dsv = texture->info.depthView;
			}
		}
		target.samples = samples;
		flushBarriers();
		list->OMSetRenderTargets(count, count > 0 ? rtvs.data() : nullptr, FALSE, dsv);

		// The area every backend gives the pass (passViewport, passArea): a width or height of 0 reaches the framebuffer's
		// edge; the clears cover, and the draws are cut to, what of it lies inside the framebuffer.
		const RhiRect view = passViewport(cmd.info, fb->desc.width, fb->desc.height);
		const RhiRect inside = passArea(cmd.info, fb->desc.width, fb->desc.height);
		const int width = view.width;
		const int height = view.height;
		const bool whole = inside.x == 0 && inside.y == 0 && inside.width >= static_cast<int>(fb->desc.width)
			&& inside.height >= static_cast<int>(fb->desc.height);
		const D3D12_RECT area{ inside.x, inside.y, inside.x + inside.width, inside.y + inside.height };
		for (uint32_t i = 0; i < count && i < pass->desc.colorAttachmentCount; ++i) {
			if (pass->desc.colorAttachments[i].loadOp != AttachmentLoadOp::Clear || !rtvs[i].ptr) {
				continue;
			}
			const RhiVec4 c = i < cmd.overrideColorCount ? cmd.clearColors[i] : pass->desc.colorAttachments[i].clearColor;
			const float color[4] = { c.x, c.y, c.z, c.w };
			list->ClearRenderTargetView(rtvs[i], color, whole ? 0u : 1u, whole ? nullptr : &area);
		}
		if (dsv && pass->desc.depthAttachment.loadOp == AttachmentLoadOp::Clear) {
			const float depth = cmd.overrideDepth ? cmd.clearDepth : pass->desc.depthAttachment.clearDepth;
			const uint8_t stencil = cmd.overrideStencil ? cmd.clearStencil : pass->desc.depthAttachment.clearStencil;
			const bool withStencil = pass->desc.depthAttachment.hasStencil
				&& (target.dsv == DXGI_FORMAT_D24_UNORM_S8_UINT || target.dsv == DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
			list->ClearDepthStencilView(*dsv, D3D12_CLEAR_FLAG_DEPTH | (withStencil ? D3D12_CLEAR_FLAG_STENCIL : D3D12_CLEAR_FLAGS(0)), depth, stencil,
				whole ? 0u : 1u, whole ? nullptr : &area);
		}
		const D3D12_VIEWPORT viewport{ static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(width),
			static_cast<float>(height), 0.f, 1.f };
		list->RSSetViewports(1, &viewport);
		r.scissor = area;
		list->RSSetScissorRects(1, &r.scissor);
		r.passWidth = width;
		r.passHeight = height;
		r.target = target;
		r.framebuffer = cmd.info.framebuffer.id;
		r.renderPass = cmd.info.renderPass;
		r.passArea = area;
		r.passWhole = whole;
		r.inPass = true;
		discardAttachments(false);
	}

	void D3D12RHI::Impl::execBlit(const D3DCommon::CmdBlit& cmd) {
		// By the rule every backend keeps: a framebuffer that is not live refused aloud; no destination, the source shown in
		// the window at present; a copy between framebuffers outside any pass.
		auto* src = live(framebuffers, cmd.src.id);
		auto* dst = cmd.dst ? live(framebuffers, cmd.dst.id) : nullptr;
		if (!src || (cmd.dst && !dst)) {
			RhiLog::error("D3D12RHI: cmdBlit: the %s framebuffer is not live; refused", !src ? "source" : "destination");
			return;
		}
		if (!dst) {
			if ((cmd.mask & BlitMask::Color) && !src->desc.colorAttachments.empty()) {
				rhi.m_presentSource = src->desc.colorAttachments[0].texture;
			}
			return;
		}
		if (r.inPass) {
			RhiLog::error("D3D12RHI: cmdBlit inside a render pass; refused");
			return;
		}
		const uint32_t srcW = (std::max)(1u, src->desc.width);
		const uint32_t srcH = (std::max)(1u, src->desc.height);
		const uint32_t dstW = (std::max)(1u, dst->desc.width);
		const uint32_t dstH = (std::max)(1u, dst->desc.height);

		// One attachment into another by the rule every backend keeps (blitKind), at the level and layer each framebuffer
		// names; `index` the colour attachment's.
		const auto blitOne = [&](const FramebufferAttachmentDesc& from, const FramebufferAttachmentDesc& to, const bool depth, const size_t index) {
			auto* s = live(textures, from.texture.id);
			auto* d = live(textures, to.texture.id);
			if (!s || !d) {
				return;
			}
			const BlitKind kind = blitKind(s->desc, srcW, srcH, d->desc, dstW, dstH, depth);
			if (kind == BlitKind::Refused) {
				return;
			}
			const bool srcVolume = s->desc.dimension == TextureDimension::Tex3D;
			const bool dstVolume = d->desc.dimension == TextureDimension::Tex3D;
			const uint32_t srcLayer = from.layer == UINT32_MAX ? 0u : from.layer;
			const uint32_t dstLayer = to.layer == UINT32_MAX ? 0u : to.layer;
			const UINT srcSub = srcVolume ? from.mipLevel : subresource(*s, from.mipLevel, srcLayer);
			const UINT dstSub = dstVolume ? to.mipLevel : subresource(*d, to.mipLevel, dstLayer);
			const auto put = [&](d12::Texture& texture, const FramebufferAttachmentDesc& at, const uint32_t layer, const bool volume,
				const D3D12_RESOURCE_STATES state) {
				if (volume) {
					textureState(texture, state, at.mipLevel, 1);
				}
				else {
					textureState(texture, state, at.mipLevel, 1, layer, 1);
				}
			};
			if (kind == BlitKind::Resolve) {
				put(*s, from, srcLayer, srcVolume, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
				put(*d, to, dstLayer, dstVolume, D3D12_RESOURCE_STATE_RESOLVE_DEST);
				flushBarriers();
				list->ResolveSubresource(d->resource.Get(), dstSub, s->resource.Get(), srcSub, s->info.view);
				return;
			}
			const bool wholeLevel = (std::max)(1u, s->desc.width >> from.mipLevel) == srcW && (std::max)(1u, s->desc.height >> from.mipLevel) == srcH
				&& (std::max)(1u, d->desc.width >> to.mipLevel) == dstW && (std::max)(1u, d->desc.height >> to.mipLevel) == dstH;
			// A depth is copied only as a whole subresource; part of a level is drawn, as a scaled one.
			if (kind == BlitKind::Copy && (wholeLevel || !depth)) {
				put(*s, from, srcLayer, srcVolume, D3D12_RESOURCE_STATE_COPY_SOURCE);
				put(*d, to, dstLayer, dstVolume, D3D12_RESOURCE_STATE_COPY_DEST);
				flushBarriers();
				// A depth's planes each, depth and stencil.
				const uint32_t planes = depth ? (std::min)(s->planes, d->planes) : 1u;
				for (uint32_t plane = 0; plane < planes; ++plane) {
					D3D12_TEXTURE_COPY_LOCATION dl{};
					dl.pResource = d->resource.Get();
					dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					dl.SubresourceIndex = dstSub + plane * d->levels * d->layers;
					D3D12_TEXTURE_COPY_LOCATION sl{};
					sl.pResource = s->resource.Get();
					sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					sl.SubresourceIndex = srcSub + plane * s->levels * s->layers;
					if (depth || s->desc.sampleCount > 1) {
						list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
					}
					else {
						const UINT srcZ = srcVolume ? srcLayer : 0u;
						const D3D12_BOX box{ 0, 0, srcZ, srcW, srcH, srcZ + 1 };
						list->CopyTextureRegion(&dl, 0, 0, dstVolume ? dstLayer : 0u, &sl, &box);
					}
				}
				return;
			}
			if (s->desc.dimension != TextureDimension::Tex2D || s->desc.sampleCount > 1) {
				RhiLog::error("D3D12RHI: part of a depth level is copied from a plain 2D texture only");
				return;
			}
			// Drawn: the source's level sampled over the whole target.
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = s->info.view;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Texture2D.MostDetailedMip = from.mipLevel;
			view.Texture2D.MipLevels = 1;
			const auto source = cpuViews.alloc();
			device->CreateShaderResourceView(s->resource.Get(), &view, source);
			put(*s, from, 0, false, kTextureRead);
			if (depth) {
				put(*d, to, dstLayer, dstVolume, D3D12_RESOURCE_STATE_DEPTH_WRITE);
				flushBarriers();
				list->OMSetRenderTargets(0, nullptr, FALSE, &dst->dsv);
				drawFullscreen(source, 2, d->info.depthView, false, false, dstW, dstH);
			}
			else if (index < dst->rtvs.size()) {
				put(*d, to, dstLayer, dstVolume, D3D12_RESOURCE_STATE_RENDER_TARGET);
				flushBarriers();
				list->OMSetRenderTargets(1, &dst->rtvs[index], FALSE, nullptr);
				drawFullscreen(source, 0, d->info.view, false, cmd.filter == BlitFilter::Linear, dstW, dstH);
			}
			cpuViews.free(source);
		};
		if (cmd.mask & BlitMask::Color) {
			const size_t count = (std::min)(src->desc.colorAttachments.size(), dst->desc.colorAttachments.size());
			for (size_t i = 0; i < count; ++i) {
				blitOne(src->desc.colorAttachments[i], dst->desc.colorAttachments[i], false, i);
			}
		}
		if (((cmd.mask & BlitMask::Depth) || (cmd.mask & BlitMask::Stencil)) && src->desc.depthStencilAttachment && dst->desc.depthStencilAttachment
			&& dst->hasDsv) {
			blitOne(*src->desc.depthStencilAttachment, *dst->desc.depthStencilAttachment, true, 0);
		}
	}

	void D3D12RHI::Impl::execDrawIndirect(const D3DCommon::CmdDrawIndirect& cmd) {
		const char* name = !cmd.indexed ? "cmdDrawIndirect" : cmd.countBuffer ? "cmdDrawIndexedIndirectCount" : "cmdDrawIndexedIndirect";
		if (!drawReady(name) || (cmd.indexed && !indexedIndirectAllowed(name))) {
			return;
		}
		auto* p = bound(false);
		auto* args = live(buffers, cmd.buffer.id);
		if (!p || !args || !args->resource) {
			return;
		}
		auto* countBuffer = cmd.countBuffer ? live(buffers, cmd.countBuffer.id) : nullptr;
		if (cmd.countBuffer && !countBuffer) {
			return;
		}
		const uint32_t argBytes = cmd.indexed ? 20u : 16u;
		if (!p->usesVertexInfo) {
			// Direct3D's own: the records as they are, the count where the caller keeps it.
			if (cmd.stride < argBytes || cmd.stride % 4 != 0) {
				RhiLog::error("D3D12RHI: indirect records %u bytes apart; at least %u, by fours", cmd.stride, argBytes);
				return;
			}
			const uint64_t key = (static_cast<uint64_t>(cmd.stride) << 1) | (cmd.indexed ? 1u : 0u);
			auto& signature = plainSignatures[key];
			if (!signature) {
				D3D12_INDIRECT_ARGUMENT_DESC argument{};
				argument.Type = cmd.indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
				const D3D12_COMMAND_SIGNATURE_DESC desc{ cmd.stride, 1, &argument, 0 };
				checkHr(device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&signature)), "an indirect draw's signature");
				if (!signature) {
					return;
				}
			}
			if (!prepareDraw()) {
				return;
			}
			ArgumentsRead reads[2];
			reads[0] = { cmd.buffer.id, args, cmd.offset, cmd.drawCount ? uint64_t{ cmd.drawCount - 1u } * cmd.stride + argBytes : 0u };
			if (countBuffer) {
				reads[1] = { cmd.countBuffer.id, countBuffer, cmd.countOffset, sizeof(uint32_t) };
			}
			argumentsApart(false, reads, countBuffer ? 2 : 1);
			flushBarriers();
			list->ExecuteIndirect(signature.Get(), cmd.drawCount, reads[0].from, reads[0].at, countBuffer ? reads[1].from : nullptr, reads[1].at);
			if (r.point[0].writes) {
				uavPending = true;
			}
			return;
		}

		// The records copied by a compute shader, each after its draw's base vertex and instance, which the signature puts
		// in the root constants the vertex shader reads them from; those past the count drawn with no instances.
		const uint32_t records = cmd.drawCount;
		const uint32_t outStride = argBytes + 8u;
		const size_t need = static_cast<size_t>(records) * outStride;
		if (need > indirectScratchBytes) {
			size_t capacity = 64u * 28u;
			while (capacity < need) {
				capacity *= 2;
			}
			retire(indirectScratch);
			indirectScratch.Reset();
			const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = capacity;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			checkHr(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
				IID_PPV_ARGS(&indirectScratch)), "the indirect records");
			indirectScratchBytes = indirectScratch ? capacity : 0;
			indirectScratchState = D3D12_RESOURCE_STATE_COMMON;
			if (!indirectScratch) {
				return;
			}
		}
		auto& signature = p->infoSignatures[cmd.indexed ? 1 : 0];
		if (!signature) {
			D3D12_INDIRECT_ARGUMENT_DESC arguments[2]{};
			arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
			arguments[0].Constant = { static_cast<UINT>(p->vertexInfoParam), 0, 2 };
			arguments[1].Type = cmd.indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
			const D3D12_COMMAND_SIGNATURE_DESC desc{ outStride, 2, arguments, 0 };
			checkHr(device->CreateCommandSignature(&desc, p->root.Get(), IID_PPV_ARGS(&signature)), "an indirect draw's signature");
			if (!signature) {
				return;
			}
		}
		if (!prepRoot || !prepPso) {
			return;
		}
		auto* counts = countBuffer ? countBuffer : args;
		bufferState(*args, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		bufferState(*counts, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		rawState(indirectScratch.Get(), indirectScratchState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		flushBarriers();
		list->SetComputeRootSignature(prepRoot.Get());
		list->SetPipelineState(prepPso.Get());
		const uint32_t params[8] = { static_cast<uint32_t>(cmd.offset), cmd.stride, static_cast<uint32_t>(cmd.countOffset), records,
			cmd.indexed ? 1u : 0u, countBuffer ? 1u : 0u, 0u, outStride };
		list->SetComputeRoot32BitConstants(0, 8, params, 0);
		list->SetComputeRootShaderResourceView(1, args->address);
		list->SetComputeRootShaderResourceView(2, counts->address);
		list->SetComputeRootUnorderedAccessView(3, indirectScratch->GetGPUVirtualAddress());
		list->Dispatch((records + 63u) / 64u, 1, 1);
		// The compute point's root and the list's pipeline are the copy's now: set again by what comes next.
		r.pso = prepPso.Get();
		r.point[1].root = prepRoot.Get();
		r.point[1].bindsDirty = true;
		r.point[1].pushDirty = true;
		rawState(indirectScratch.Get(), indirectScratchState, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
		if (!prepareDraw()) {
			return;
		}
		list->ExecuteIndirect(signature.Get(), records, indirectScratch.Get(), 0, nullptr, 0);
		r.baseVertex = INT_MIN;
		if (r.point[0].writes) {
			uavPending = true;
		}
	}

	void D3D12RHI::Impl::execDispatch(const D3DCommon::CmdDispatch& cmd) {
		auto* p = bound(true);
		if (!p || !p->computePso) {
			RhiLog::error("D3D12RHI: cmdDispatch with no live compute pipeline bound, dropped");
			return;
		}
		auto& point = r.point[1];
		if (point.root != p->root.Get()) {
			list->SetComputeRootSignature(p->root.Get());
			point.root = p->root.Get();
			point.bindsDirty = true;
			point.pushDirty = true;
		}
		if (r.pso != p->computePso.Get()) {
			list->SetPipelineState(p->computePso.Get());
			r.pso = p->computePso.Get();
		}
		if (!applyBinds(true)) {
			return;
		}
		applyUses(true);
		if (point.pushDirty && p->pushParam >= 0) {
			const auto staged = stage(d12::kPushBytes, d12::kConstantAlign, true);
			if (staged) {
				std::memcpy(staged.data, r.push.data(), d12::kPushBytes);
				list->SetComputeRootConstantBufferView(static_cast<UINT>(p->pushParam), staged.address);
			}
		}
		point.pushDirty = false;
		if (cmd.indirect) {
			// Its counts read on the GPU (cmdDispatchIndirect), by Direct3D's own signature for a dispatch.
			auto* args = live(buffers, cmd.indirect.id);
			if (!args || !args->resource) {
				return;
			}
			if (p->workgroupsParam >= 0) {
				RhiLog::error("D3D12RHI: cmdDispatchIndirect of a shader that reads gl_NumWorkGroups, dropped");
				return;
			}
			auto& signature = plainSignatures[(uint64_t{ 1 } << 63) | sizeof(D3D12_DISPATCH_ARGUMENTS)];
			if (!signature) {
				D3D12_INDIRECT_ARGUMENT_DESC argument{};
				argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
				const D3D12_COMMAND_SIGNATURE_DESC desc{ sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &argument, 0 };
				checkHr(device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&signature)), "an indirect dispatch's signature");
				if (!signature) {
					return;
				}
			}
			ArgumentsRead read{ cmd.indirect.id, args, cmd.offset, sizeof(D3D12_DISPATCH_ARGUMENTS) };
			argumentsApart(true, &read, 1);
			flushBarriers();
			list->ExecuteIndirect(signature.Get(), 1, read.from, read.at, nullptr, 0);
			if (point.writes) {
				uavPending = true;
			}
			return;
		}
		if (p->workgroupsParam >= 0) {
			const UINT counts[3] = { cmd.x, cmd.y, cmd.z };
			list->SetComputeRoot32BitConstants(static_cast<UINT>(p->workgroupsParam), 3, counts, 0);
		}
		flushBarriers();
		list->Dispatch(cmd.x, cmd.y, cmd.z);
		if (point.writes) {
			uavPending = true;
		}
	}

	void D3D12RHI::Impl::execCopyBuffer(const D3DCommon::CmdCopyBuffer& cmd) {
		auto* source = live(buffers, cmd.src.id);
		auto* destination = live(buffers, cmd.dst.id);
		if (!source || !destination || !source->resource || !destination->resource) {
			return;
		}
		if (destination->upload) {
			RhiLog::error("D3D12RHI: a copy into transient memory, which the GPU only reads");
			return;
		}
		if (source == destination) {
			// One buffer to itself: through a buffer of the backend's own, kept and made larger as a copy asks (the one
			// before let go of with the list that read it); the states between the copies keep each from the one before.
			if (!scratch.between || scratch.betweenBytes < cmd.size) {
				if (scratch.between) {
					retireWithNext.push_back(std::move(scratch.between));
				}
				const uint64_t size = d12::roundUp((std::max)(uint64_t{ cmd.size }, scratch.betweenBytes * 2), d12::kConstantAlign);
				const D3D12_HEAP_PROPERTIES props{ D3D12_HEAP_TYPE_DEFAULT };
				D3D12_RESOURCE_DESC desc{};
				desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				desc.Width = size;
				desc.Height = 1;
				desc.DepthOrArraySize = 1;
				desc.MipLevels = 1;
				desc.SampleDesc.Count = 1;
				desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (FAILED(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
					IID_PPV_ARGS(&scratch.between)))) {
					scratch.between.Reset();
					scratch.betweenBytes = 0;
					return;
				}
				scratch.between->SetName(L"D3D12RHI copy within a buffer");
				scratch.betweenBytes = size;
				scratch.betweenState = D3D12_RESOURCE_STATE_COMMON;
			}
			bufferState(*source, D3D12_RESOURCE_STATE_COPY_SOURCE);
			rawState(scratch.between.Get(), scratch.betweenState, D3D12_RESOURCE_STATE_COPY_DEST);
			flushBarriers();
			list->CopyBufferRegion(scratch.between.Get(), 0, source->resource.Get(), cmd.srcOffset, cmd.size);
			rawState(scratch.between.Get(), scratch.betweenState, D3D12_RESOURCE_STATE_COPY_SOURCE);
			bufferState(*destination, D3D12_RESOURCE_STATE_COPY_DEST);
			flushBarriers();
			list->CopyBufferRegion(destination->resource.Get(), cmd.dstOffset, scratch.between.Get(), 0, cmd.size);
		}
		else {
			bufferState(*source, D3D12_RESOURCE_STATE_COPY_SOURCE);
			bufferState(*destination, D3D12_RESOURCE_STATE_COPY_DEST);
			flushBarriers();
			list->CopyBufferRegion(destination->resource.Get(), cmd.dstOffset, source->resource.Get(), cmd.srcOffset, cmd.size);
		}
		gpuWrote(cmd.dst.id);
	}

	void D3D12RHI::Impl::execCopyTexture(const D3DCommon::CmdCopyTexture& cmd) {
		auto* source = live(textures, cmd.src.id);
		auto* destination = live(textures, cmd.dst.id);
		if (!source || !destination) {
			return;
		}
		for (const auto& copy : cmd.copies) {
			textureState(*source, D3D12_RESOURCE_STATE_COPY_SOURCE, copy.srcLevel, 1, copy.srcLayer, 1);
			textureState(*destination, D3D12_RESOURCE_STATE_COPY_DEST, copy.dstLevel, 1, copy.dstLayer, 1);
		}
		flushBarriers();
		for (const auto& copy : cmd.copies) {
			D3D12_TEXTURE_COPY_LOCATION to{};
			to.pResource = destination->resource.Get();
			to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			to.SubresourceIndex = subresource(*destination, copy.dstLevel, copy.dstLayer);
			D3D12_TEXTURE_COPY_LOCATION from{};
			from.pResource = source->resource.Get();
			from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			from.SubresourceIndex = subresource(*source, copy.srcLevel, copy.srcLayer);
			const D3D12_BOX box{ copy.srcX, copy.srcY, 0, copy.srcX + copy.width, copy.srcY + copy.height, 1 };
			list->CopyTextureRegion(&to, copy.dstX, copy.dstY, 0, &from, &box);
		}
	}

	void D3D12RHI::Impl::replay(D3DCommon::CommandList& commands) {
		replayCommands(commands);
		joinBeside();
	}

	void D3D12RHI::Impl::replayBeside(D3DCommon::CommandList& commands) {
		ComPtr<ID3D12CommandAllocator> allocator;
		flushBarriers();
		if (besideOpen || !besideQueue || !openList(D3D12_COMMAND_LIST_TYPE_COMPUTE, besideAllocators, besideFence.Get(), besideList, allocator)) {
			replayCommands(commands);
			return;
		}
		// Recorded while the drawing's list is still open, which ends with the states the textures are wanted in.
		const auto changePlaces = [this] {
			list.Swap(besideList);
			std::swap(scratch, besideScratch);
			onBeside = !onBeside;
		};
		besideOpen = true;
		changePlaces();
		const bool pending = std::exchange(uavPending, false);
		const uint32_t regions = std::exchange(regionDepth, 0u);
		markGpu(nullptr, false);
		replayCommands(commands);
		flushBarriers();
		for (; regionDepth > 0; --regionDepth) {
			list->EndEvent();
		}
		flushAhead();
		regionDepth = regions;
		uavPending = pending;
		changePlaces();
		besideScratch.executed();
		for (auto* buffer : besideBuffers) {
			buffer->besideState = D3D12_RESOURCE_STATE_COMMON;
		}
		executeList();
		const HRESULT closed = besideList->Close();
		checkHr(closed, "closing a list beside the drawing");
		checkHr(besideQueue->Wait(fence.Get(), fenceValue), "the compute queue's wait");
		if (SUCCEEDED(closed)) {
			ID3D12CommandList* lists[] = { besideList.Get() };
			besideQueue->ExecuteCommandLists(1, lists);
		}
		checkHr(besideQueue->Signal(besideFence.Get(), ++besideValue), "the compute queue's signal");
		besideAllocators.push_back({ allocator, besideValue });
		beginList();
	}

	void D3D12RHI::Impl::joinBeside() {
		if (!besideOpen) {
			return;
		}
		executeList();
		besideOpen = false;
		checkHr(queue->Wait(besideFence.Get(), besideValue), "the wait for the compute queue");
		for (auto* texture : besideTextures) {
			texture->beside.clear();
		}
		for (auto* buffer : besideBuffers) {
			buffer->beside = d12::BesideUse::None;
		}
		besideTextures.clear();
		besideBuffers.clear();
		beginList();
	}

	void D3D12RHI::Impl::startReplay() {
		// Nothing is bound when a list begins, as on Vulkan.
		for (auto& point : r.point) {
			point = {};
		}
		r.vertex = {};
		r.index = {};
		r.indexType = IndexType::Uint16;
		r.indexOffset = 0;
		r.bias = {};
		endPass();
		resetReplayState();
	}

	void D3D12RHI::Impl::replayCommands(D3DCommon::CommandList& commands) {
		startReplay();
		for (const auto& command : commands.commands) {
			if (const auto* c = std::get_if<D3DCommon::CmdDraw>(&command)) {
				if (!drawReady("cmdDraw") || !prepareDraw()) {
					continue;
				}
				applyVertexInfo(static_cast<int32_t>(c->firstVertex), c->firstInstance);
				list->DrawInstanced(c->vertexCount, c->instanceCount, c->firstVertex, c->firstInstance);
				if (r.point[0].writes) {
					uavPending = true;
				}
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdDrawIndexed>(&command)) {
				if (!drawReady("cmdDrawIndexed") || !prepareDraw()) {
					continue;
				}
				applyVertexInfo(c->vertexOffset, c->firstInstance);
				list->DrawIndexedInstanced(c->indexCount, c->instanceCount, c->firstIndex, c->vertexOffset, c->firstInstance);
				if (r.point[0].writes) {
					uavPending = true;
				}
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdBindSets>(&command)) {
				auto& point = r.point[c->compute ? 1 : 0];
				for (uint32_t i = 0; i < c->count; ++i) {
					point.sets[c->firstSet + i] = c->sets[i];
					point.dynamic[c->firstSet + i] = c->dynamic[i];
				}
				point.bindsDirty = true;
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdPush>(&command)) {
				std::memcpy(r.push.data(), commands.pushData.data() + c->offset, c->size);
				r.point[0].pushDirty = true;
				r.point[1].pushDirty = true;
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdBindPipeline>(&command)) {
				const auto* pipeline = live(pipelines, c->pipeline.id);
				if (!pipeline) {
					// Never the pipeline bound before it, at either point.
					RhiLog::error("D3D12RHI: cmdBindPipeline: the pipeline is not live; what is drawn or dispatched after it is dropped");
					for (auto& point : r.point) {
						point.pipeline = UINT32_MAX;
					}
					continue;
				}
				auto& point = r.point[pipeline->compute ? 1 : 0];
				if (point.pipeline != c->pipeline.id) {
					point.pipeline = c->pipeline.id;
					point.bindsDirty = true;
					point.pushDirty = true;
					if (!pipeline->compute) {
						r.vertexDirty = true;
					}
				}
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdBindVertex>(&command)) {
				r.vertex[c->slot] = { c->buffer, c->offset };
				r.vertexDirty = true;
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdBindIndex>(&command)) {
				r.index = c->buffer;
				r.indexType = c->type;
				r.indexOffset = c->offset;
				r.vertexDirty = true;
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdBeginPass>(&command)) {
				execBeginPass(*c);
			}
			else if (std::get_if<D3DCommon::CmdEndPass>(&command)) {
				endPass();
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdDrawIndirect>(&command)) {
				execDrawIndirect(*c);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdDispatch>(&command)) {
				execDispatch(*c);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdBlit>(&command)) {
				execBlit(*c);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdScissor>(&command)) {
				const auto rect = D3DCommon::scissorRect(*c, r.passWidth, r.passHeight);
				r.scissor = { rect.left, rect.top, rect.right, rect.bottom };
				list->RSSetScissorRects(1, &r.scissor);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdDepthBias>(&command)) {
				r.bias = { c->constant, c->slope, c->clamp };
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdCopyBuffer>(&command)) {
				execCopyBuffer(*c);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdCopyTexture>(&command)) {
				execCopyTexture(*c);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdRegion>(&command)) {
				if (c->begin) {
					list->BeginEvent(0, c->name.c_str(), static_cast<UINT>((c->name.size() + 1) * sizeof(wchar_t)));
					++regionDepth;
				}
				else if (regionDepth > 0) {
					list->EndEvent();
					--regionDepth;
				}
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdMark>(&command)) {
				markGpu(c->label, c->endsPass);
			}
			else if (const auto* c = std::get_if<D3DCommon::CmdFork>(&command)) {
				if (auto* forked = rec.list(c->list)) {
					replayBeside(*forked);
				}
				startReplay();
			}
			else if (std::get_if<D3DCommon::CmdJoin>(&command)) {
				joinBeside();
				startReplay();
			}
		}
		endPass();
	}

	void D3D12RHI::submit(const CommandListHandle handle) {
		m->mailbox.drain();
		auto* commands = m->rec.list(handle);
		if (!commands || !m->device) {
			return;
		}
		commands->recording = false;
		m->beginList();
		m->beginFrameTiming();
		m->replay(*commands);
		// What the CPU reads, copied out after the writes this list queued.
		for (const uint32_t id : std::exchange(m->stageAfter, {})) {
			auto* buffer = live(m->buffers, id);
			if (!buffer || buffer->upload || !m->ensureReadback(*buffer)) {
				continue;
			}
			m->bufferState(*buffer, D3D12_RESOURCE_STATE_COPY_SOURCE);
			m->flushBarriers();
			m->list->CopyBufferRegion(buffer->readback.Get(), 0, buffer->resource.Get(), 0, buffer->bytes);
			buffer->readbackStale = false;
			buffer->readbackFence = m->fenceValue + 1;
		}
		if (m->rec.finish(handle)) {
			for (const auto id : std::exchange(m->pendingBufferDestroys, {})) {
				m->destroyBufferNow(id);
			}
			for (const auto id : std::exchange(m->pendingTextureDestroys, {})) {
				m->destroyTextureNow(id);
			}
		}
		m->executeList();
		m->drainMessages();
	}
}
#endif

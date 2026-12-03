#ifdef _WIN32
#include "rhi/D3D11RHIImpl.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#include <d3d11shader.h>
#include <d3dcompiler.h>

#include "rhi/SpirvCompiler.h"

namespace SFE::Render {
	using d11::ComPtr;
	using D3DCommon::live;

	namespace {
		// Direct3D's SV_VertexID counts from a non-indexed draw's first vertex but not from an indexed draw's base vertex,
		// where Vulkan's gl_VertexIndex counts from both: SPIRV-Cross adds SPIRV_Cross_BaseVertex, so it is the base
		// vertex of an indexed draw and nothing for the rest.
		constexpr bool kVertexIdHasFirstVertex = true;

		// The sampler registers stage `s` of `p` was compiled with (HlslOptions::samplersByCompiler): each texture's from
		// the "_<name>_sampler" SPIRV-Cross declares beside it, none for a texture the stage only fetches from. More than
		// a stage's 16 sampled textures is the compiler's error, before this.
		bool readSamplers(d11::Pipeline& p, const uint32_t s, const std::vector<uint8_t>& code, const char* name) {
			ComPtr<ID3D11ShaderReflection> reflector;
			const HRESULT hr = D3DReflect(code.data(), code.size(), IID_PPV_ARGS(&reflector));
			if (FAILED(hr)) {
				RhiLog::error("D3D11RHI: cannot read the registers of %s (0x%08lX)", name, static_cast<unsigned long>(hr));
				return false;
			}
			D3D11_SHADER_DESC shader{};
			reflector->GetDesc(&shader);
			p.samplerCount[s] = 0;
			for (auto& bind : p.binds) {
				auto& st = bind.stages[s];
				st.sampler = 0;
				st.samplers = 0;
				if (!st.used || bind.kind != D3DShader::ResourceKind::Texture) {
					continue;
				}
				for (UINT i = 0; i < shader.BoundResources; ++i) {
					D3D11_SHADER_INPUT_BIND_DESC texture{};
					if (FAILED(reflector->GetResourceBindingDesc(i, &texture)) || texture.Type != D3D_SIT_TEXTURE || texture.BindPoint != st.srv) {
						continue;
					}
					const std::string samplerName = std::string("_") + texture.Name + "_sampler";
					D3D11_SHADER_INPUT_BIND_DESC sampler{};
					if (SUCCEEDED(reflector->GetResourceBindingDescByName(samplerName.c_str(), &sampler)) && sampler.Type == D3D_SIT_SAMPLER) {
						st.sampler = sampler.BindPoint;
						st.samplers = (std::min)(sampler.BindCount, bind.count);
						p.samplerCount[s] = (std::max)(p.samplerCount[s], sampler.BindPoint + sampler.BindCount);
					}
					break;
				}
			}
			return true;
		}

		// Whether `name` stands in `text` as a word of its own at `at`.
		bool wordAt(const std::string& text, const size_t at, const std::string& name) {
			const auto part = [](const char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
			return (at == 0 || !part(text[at - 1])) && (at + name.size() >= text.size() || !part(text[at + name.size()]));
		}

		// The samplers stage `s`'s HLSL samples with, as SPIRV-Cross declares them beside its textures without
		// registers (HlslOptions::samplersByCompiler): each texture's "_<name>_sampler", its texture found by the srv
		// register its bind has, taken where the text names it past its declaration.
		std::vector<d11::SharedSamplers::Sampler> sampledWith(const std::string& hlsl, const std::vector<d11::PipelineBind>& binds,
			const uint32_t s) {
			std::vector<d11::SharedSamplers::Sampler> out;
			for (size_t b = 0; b < binds.size(); ++b) {
				const auto& bind = binds[b];
				if (!bind.stages[s].used || bind.kind != D3DShader::ResourceKind::Texture) {
					continue;
				}
				// "<name> : register(tN);" or "<name>[k] : register(tN);" at a declaration's end.
				const std::string reg = " : register(t" + std::to_string(bind.stages[s].srv) + ");";
				const size_t at = hlsl.find(reg);
				if (at == std::string::npos) {
					continue;
				}
				size_t end = at;
				if (end > 0 && hlsl[end - 1] == ']') {
					end = hlsl.rfind('[', end);
				}
				size_t begin = end;
				while (begin > 0 && (std::isalnum(static_cast<unsigned char>(hlsl[begin - 1])) || hlsl[begin - 1] == '_')) {
					--begin;
				}
				d11::SharedSamplers::Sampler sampler;
				sampler.bind = b;
				sampler.name = hlsl.substr(begin, end - begin);
				sampler.count = bind.count;
				const std::string samplerName = "_" + sampler.name + "_sampler";
				for (const std::string type : { "SamplerComparisonState ", "SamplerState " }) {
					const size_t declared = hlsl.find("\n" + type + samplerName);
					if (declared == std::string::npos || !wordAt(hlsl, declared + 1 + type.size(), samplerName)) {
						continue;
					}
					const size_t lineEnd = hlsl.find('\n', declared + 1);
					sampler.declaration = hlsl.substr(declared + 1, lineEnd - declared - 1);
					sampler.comparison = type[7] == 'C';
					// Named again past its declaration: sampled with (FXC gives no register to one that is not).
					for (size_t use = hlsl.find(samplerName, lineEnd); use != std::string::npos; use = hlsl.find(samplerName, use + 1)) {
						if (wordAt(hlsl, use, samplerName)) {
							out.push_back(sampler);
							break;
						}
					}
					break;
				}
			}
			return out;
		}

		D3D11_PRIMITIVE_TOPOLOGY topologyOf(const PrimitiveTopology topology) {
			switch (topology) {
			case PrimitiveTopology::Triangles: return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
			case PrimitiveTopology::TriangleStrip: return D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
			case PrimitiveTopology::Lines: return D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
			case PrimitiveTopology::LineStrip: return D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP;
			case PrimitiveTopology::Points: return D3D11_PRIMITIVE_TOPOLOGY_POINTLIST;
			case PrimitiveTopology::Patches: break;
			}
			return D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		}

		const char* stageName(const ShaderStage stage) {
			switch (stage) {
			case ShaderStage::Geometry: return "geometry";
			case ShaderStage::TessControl: return "tessellation control";
			case ShaderStage::TessEval: return "tessellation evaluation";
			default: return "this";
			}
		}

		d11::CommandList* recordingList(std::vector<d11::CommandList>& lists, const CommandListHandle cmd) {
			auto* list = live(lists, cmd.id);
			return list && list->recording ? list : nullptr;
		}

		std::wstring widen(const char* text) {
			if (!text) {
				return {};
			}
			const int chars = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
			if (chars <= 1) {
				return {};
			}
			std::wstring out(static_cast<size_t>(chars - 1), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), chars);
			return out;
		}
	}

	// ---- Shader modules ----

	ShaderModuleHandle D3D11RHI::createShaderModule(const ShaderModuleDesc& desc) {
		std::lock_guard lock(m->mutex);
		if (desc.stage == ShaderStage::Geometry || desc.stage == ShaderStage::TessControl || desc.stage == ShaderStage::TessEval) {
			RhiLog::warning("D3D11RHI: %s: no %s shaders on Direct3D here; the engine draws without", desc.name.c_str(), stageName(desc.stage));
			return {};
		}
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
			RhiLog::fatal("D3D11RHI: shader %s did not compile", desc.name.c_str());
			return {};
		}
		d11::ShaderModule module;
		module.desc = desc;
		module.reflection = D3DShader::reflect(code);
		if (!module.reflection.ok) {
			RhiLog::error("D3D11RHI: cannot read the bindings of %s: %s", desc.name.c_str(), module.reflection.error.c_str());
			return {};
		}
		module.spirv = std::move(code);
		ShaderModuleHandle handle;
		handle.id = D3DCommon::store(m->modules, m->freeModules, std::move(module));
		return handle;
	}

	void D3D11RHI::destroyShaderModule(const ShaderModuleHandle handle) {
		std::lock_guard lock(m->mutex);
		D3DCommon::recycle(m->modules, m->freeModules, handle.id);
	}

	// ---- Pipelines ----

	bool D3D11RHI::Impl::buildPipeline(d11::Pipeline& p) {
		const d11::ShaderModule* stages[2] = {};
		ShaderStage kinds[2] = { ShaderStage::Vertex, ShaderStage::Fragment };
		uint32_t stageCount = 1;
		if (p.compute) {
			stages[0] = live(modules, p.computeDesc.compute.id);
			kinds[0] = ShaderStage::Compute;
			if (!stages[0]) {
				RhiLog::error("D3D11RHI: a compute pipeline without its shader");
				return false;
			}
		}
		else {
			const auto& shaders = p.desc.shaders;
			if (shaders.geometry || shaders.tessControl || shaders.tessEval || p.desc.topology == PrimitiveTopology::Patches) {
				RhiLog::error("D3D11RHI: no geometry or tessellation stages on Direct3D here");
				return false;
			}
			stages[0] = live(modules, shaders.vertex.id);
			stages[1] = live(modules, shaders.fragment.id);
			if (!stages[0]) {
				RhiLog::error("D3D11RHI: a graphics pipeline without its vertex shader");
				return false;
			}
			stageCount = stages[1] ? 2u : 1u;
		}
		const char* name = stages[0]->desc.name.c_str();

		// Registers: each stage its own constant buffers, textures and samplers, from 0 in (set, binding) order; the
		// storage written anywhere one uav register for all stages, as Direct3D 11 binds uavs for the whole draw.
		p.binds.clear();
		const auto bindOf = [&](const uint32_t set, const uint32_t binding) -> d11::PipelineBind& {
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
		p.constantCount = {};
		p.resourceCount = {};
		p.samplerCount = {};
		p.shared = {};
		// The storage buffers some stage writes: a uav in every stage that reaches them, one view for the draw.
		std::vector<std::pair<uint32_t, uint32_t>> written;
		for (uint32_t s = 0; s < stageCount; ++s) {
			for (const auto& res : stages[s]->reflection.resources) {
				if (res.kind == D3DShader::ResourceKind::StorageBuffer && res.writable) {
					written.emplace_back(res.set, res.binding);
				}
			}
		}
		const auto isWritten = [&](const uint32_t set, const uint32_t binding) {
			return std::find(written.begin(), written.end(), std::pair{ set, binding }) != written.end();
		};
		for (uint32_t s = 0; s < stageCount; ++s) {
			auto resources = stages[s]->reflection.resources;
			std::sort(resources.begin(), resources.end(), [](const auto& a, const auto& b) {
				return a.set != b.set ? a.set < b.set : a.binding < b.binding;
			});
			for (const auto& res : resources) {
				if (res.set >= d11::kMaxSets) {
					RhiLog::error("D3D11RHI: %s uses set %u; at most %u", stages[s]->desc.name.c_str(), res.set, d11::kMaxSets);
					return false;
				}
				if (res.count == 0) {
					RhiLog::error("D3D11RHI: %s has an array without a length at set %u binding %u", stages[s]->desc.name.c_str(), res.set, res.binding);
					return false;
				}
				auto& bind = bindOf(res.set, res.binding);
				bind.kind = res.kind;
				bind.count = (std::max)(bind.count, res.count);
				auto& st = bind.stages[s];
				st.used = true;
				switch (res.kind) {
				case D3DShader::ResourceKind::UniformBuffer:
					st.cbv = p.constantCount[s];
					p.constantCount[s] += res.count;
					break;
				case D3DShader::ResourceKind::Texture:
					// Its sampler's register comes from the compiled shader (samplersByCompiler, below).
					st.srv = p.resourceCount[s];
					p.resourceCount[s] += res.count;
					break;
				case D3DShader::ResourceKind::StorageBuffer:
					if (isWritten(res.set, res.binding)) {
						st.uav = true;
					}
					else {
						st.srv = p.resourceCount[s];
						p.resourceCount[s] += res.count;
					}
					break;
				case D3DShader::ResourceKind::StorageImage:
					st.uav = true;
					break;
				}
			}
			if (p.constantCount[s] > d11::kSetConstantBuffers || p.resourceCount[s] > d11::kShaderResources) {
				RhiLog::error("D3D11RHI: %s reads %u uniform buffers and %u resources; Direct3D 11 has %u and %u a stage",
					stages[s]->desc.name.c_str(), p.constantCount[s], p.resourceCount[s], d11::kSetConstantBuffers, d11::kShaderResources);
				return false;
			}
		}
		const uint32_t uavBase = p.compute ? 0u : d11::kGraphicsUavBase;
		p.uavCount = 0;
		for (auto& bind : p.binds) {
			if (bind.stages[0].uav || bind.stages[1].uav) {
				bind.uav = uavBase + p.uavCount;
				p.uavCount += bind.count;
			}
		}
		if (uavBase + p.uavCount > d11::kUavs) {
			RhiLog::error("D3D11RHI: %s writes %u storage resources; Direct3D 11 has %u", name, p.uavCount, d11::kUavs - uavBase);
			return false;
		}

		// The pass's clip range for depth, as the other backends take it.
		const auto* pass = p.compute ? nullptr : live(passes, p.desc.renderPass.id);
		const bool clipZeroToOne = pass && pass->desc.hasDepthStencil && pass->desc.depthAttachment.clipZeroToOne;

		std::vector<uint8_t> vertexCode;
		p.usesVertexInfo = false;
		p.usesWorkgroups = false;
		p.pushSize = p.compute ? p.computeDesc.pushConstantSize : p.desc.pushConstantSize;
		for (uint32_t s = 0; s < stageCount; ++s) {
			const auto& module = *stages[s];
			p.pushSize = (std::max)(p.pushSize, module.reflection.pushConstantSize);
			D3DShader::HlslOptions options;
			options.shaderModel = 50;
			options.lastBeforeRaster = !p.compute && s == 0;
			options.halveClipZ = !p.compute && s == 0 && !clipZeroToOne;
			options.pushRegister = d11::kPushRegister;
			options.vertexInfoRegister = d11::kVertexInfoRegister;
			options.workgroupsRegister = d11::kWorkgroupsRegister;
			options.samplersByCompiler = true;
			for (const auto& bind : p.binds) {
				const auto& st = bind.stages[s];
				if (st.used) {
					options.slots.push_back({ bind.set, bind.binding, st.cbv, st.srv, bind.uav, st.sampler, 0,
						bind.kind == D3DShader::ResourceKind::StorageBuffer && isWritten(bind.set, bind.binding) });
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
				RhiLog::error("D3D11RHI: %s cannot be written as HLSL: %s", module.desc.name.c_str(), hlsl.error.c_str());
				return false;
			}
			if (!p.compute && s == 0) {
				p.usesVertexInfo = hlsl.usesVertexInfo;
			}
			p.usesWorkgroups = p.usesWorkgroups || hlsl.usesWorkgroups;
			// A fragment or compute shader that samples with more than a stage's samplers: compiled at its draws, for the
			// states bound then (shareSamplers).
			if (p.compute || s == 1) {
				auto sampled = sampledWith(hlsl.text, p.binds, s);
				uint32_t registers = 0;
				for (const auto& sampler : sampled) {
					registers += sampler.count;
				}
				if (registers > d11::kSamplers) {
					auto shared = std::make_shared<d11::SharedSamplers>();
					shared->name = module.desc.name;
					shared->hlsl = hlsl.text;
					shared->samplers = std::move(sampled);
					p.shared[s] = std::move(shared);
					p.ps.Reset();
					p.cs.Reset();
					continue;
				}
			}
			std::string error;
			const auto code = D3DShader::compile(hlsl.text, kinds[s], 50, module.desc.name, cacheDir, error);
			if (code.empty()) {
				RhiLog::error("D3D11RHI: %s does not compile as HLSL:\n%s", module.desc.name.c_str(), error.c_str());
				return false;
			}
			if (!readSamplers(p, s, code, module.desc.name.c_str())) {
				return false;
			}
			HRESULT hr = S_OK;
			if (p.compute) {
				p.cs.Reset();
				hr = device->CreateComputeShader(code.data(), code.size(), nullptr, &p.cs);
			}
			else if (s == 0) {
				p.vs.Reset();
				hr = device->CreateVertexShader(code.data(), code.size(), nullptr, &p.vs);
				vertexCode = code;
			}
			else {
				p.ps.Reset();
				hr = device->CreatePixelShader(code.data(), code.size(), nullptr, &p.ps);
			}
			if (FAILED(hr)) {
				checkHr(hr, module.desc.name.c_str());
				return false;
			}
		}
		if (p.pushSize > d11::kPushBytes) {
			RhiLog::error("D3D11RHI: %s pushes %u bytes; at most %u", name, p.pushSize, d11::kPushBytes);
			return false;
		}

		if (p.compute) {
			p.label = pipelineLabel(stages[0]->desc.name);
			return true;
		}
		const auto& desc = p.desc;
		p.label = pipelineLabel(stages[0]->desc.name, stages[1] ? std::string_view(stages[1]->desc.name) : std::string_view{});

		p.inputLayout.Reset();
		if (!stages[0]->reflection.inputLocations.empty()) {
			std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
			for (const auto& attribute : desc.layout.attributes) {
				bool instanced = false;
				for (const auto& binding : desc.layout.bindings) {
					if (binding.binding == attribute.binding) {
						instanced = binding.inputRate == VertexInputRate::PerInstance;
					}
				}
				D3D11_INPUT_ELEMENT_DESC element{};
				element.SemanticName = "TEXCOORD";
				element.SemanticIndex = attribute.location;
				element.Format = D3DCommon::vertexFormat(attribute.format);
				element.InputSlot = attribute.binding;
				element.AlignedByteOffset = attribute.offset;
				element.InputSlotClass = instanced ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA;
				element.InstanceDataStepRate = instanced ? 1u : 0u;
				elements.push_back(element);
			}
			const HRESULT hr = device->CreateInputLayout(elements.data(), static_cast<UINT>(elements.size()), vertexCode.data(), vertexCode.size(),
				&p.inputLayout);
			if (FAILED(hr)) {
				RhiLog::error("D3D11RHI: %s reads attributes its vertex layout does not give", name);
				return false;
			}
		}
		p.strides = {};
		for (const auto& binding : desc.layout.bindings) {
			if (binding.binding < d11::kMaxVertexBuffers) {
				p.strides[binding.binding] = binding.stride;
			}
		}

		D3D11_DEPTH_STENCIL_DESC ds{};
		// As on OpenGL and Vulkan, depth is written only where it is tested.
		ds.DepthEnable = desc.depthStencilState.depthTest ? TRUE : FALSE;
		ds.DepthWriteMask = desc.depthStencilState.depthWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
		ds.DepthFunc = static_cast<D3D11_COMPARISON_FUNC>(D3DCommon::compareFunc(desc.depthStencilState.depthCompareOp));
		const auto& stencil = desc.depthStencilState.stencil;
		ds.StencilEnable = stencil.enabled ? TRUE : FALSE;
		ds.StencilReadMask = stencil.compareMask;
		ds.StencilWriteMask = stencil.writeMask;
		D3D11_DEPTH_STENCILOP_DESC face{};
		face.StencilFailOp = static_cast<D3D11_STENCIL_OP>(D3DCommon::stencilOp(stencil.failOp));
		face.StencilDepthFailOp = static_cast<D3D11_STENCIL_OP>(D3DCommon::stencilOp(stencil.depthFailOp));
		face.StencilPassOp = static_cast<D3D11_STENCIL_OP>(D3DCommon::stencilOp(stencil.passOp));
		face.StencilFunc = static_cast<D3D11_COMPARISON_FUNC>(D3DCommon::compareFunc(stencil.compareOp));
		ds.FrontFace = face;
		ds.BackFace = face;
		p.stencilRef = stencil.reference;
		p.depthState.Reset();
		checkHr(device->CreateDepthStencilState(&ds, &p.depthState), "CreateDepthStencilState");

		D3D11_BLEND_DESC bd{};
		auto& rt = bd.RenderTarget[0];
		rt.BlendEnable = desc.blend.enabled ? TRUE : FALSE;
		rt.SrcBlend = static_cast<D3D11_BLEND>(D3DCommon::blendFactor(desc.blend.srcColor));
		rt.DestBlend = static_cast<D3D11_BLEND>(D3DCommon::blendFactor(desc.blend.dstColor));
		rt.BlendOp = D3D11_BLEND_OP_ADD;
		rt.SrcBlendAlpha = static_cast<D3D11_BLEND>(D3DCommon::blendFactor(desc.blend.srcAlpha.value_or(desc.blend.srcColor)));
		rt.DestBlendAlpha = static_cast<D3D11_BLEND>(D3DCommon::blendFactor(desc.blend.dstAlpha.value_or(desc.blend.dstColor)));
		rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		rt.RenderTargetWriteMask = desc.colorWrite ? D3D11_COLOR_WRITE_ENABLE_ALL : 0;
		p.blendState.Reset();
		checkHr(device->CreateBlendState(&bd, &p.blendState), "CreateBlendState");

		p.raster = {};
		p.raster.FillMode = desc.fillMode == PolygonFillMode::Line ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
		p.raster.CullMode = desc.cullMode == CullMode::None ? D3D11_CULL_NONE : desc.cullMode == CullMode::Front ? D3D11_CULL_FRONT : D3D11_CULL_BACK;
		// The picture is turned over on its way to Direct3D (HlslOptions::lastBeforeRaster), and its windings with it.
		p.raster.FrontCounterClockwise = desc.frontFace == FrontFace::ClockWise ? TRUE : FALSE;
		p.raster.DepthClipEnable = TRUE;
		p.raster.ScissorEnable = TRUE;
		p.topology = topologyOf(desc.topology);
		return true;
	}

	PipelineHandle D3D11RHI::createGraphicsPipeline(const GraphicsPipelineDesc& desc) {
		std::lock_guard lock(m->mutex);
		if (!m->device) {
			return {};
		}
		d11::Pipeline pipeline;
		pipeline.desc = desc;
		if (!m->buildPipeline(pipeline)) {
			return {};
		}
		PipelineHandle handle;
		handle.id = D3DCommon::store(m->pipelines, m->freePipelines, std::move(pipeline));
		return handle;
	}

	PipelineHandle D3D11RHI::createComputePipeline(const ComputePipelineDesc& desc) {
		std::lock_guard lock(m->mutex);
		if (!m->device) {
			return {};
		}
		d11::Pipeline pipeline;
		pipeline.compute = true;
		pipeline.computeDesc = desc;
		if (!m->buildPipeline(pipeline)) {
			return {};
		}
		PipelineHandle handle;
		handle.id = D3DCommon::store(m->pipelines, m->freePipelines, std::move(pipeline));
		return handle;
	}

	void D3D11RHI::destroyGraphicsPipeline(const PipelineHandle pipeline) {
		std::lock_guard lock(m->mutex);
		D3DCommon::recycle(m->pipelines, m->freePipelines, pipeline.id);
	}

	size_t D3D11RHI::reloadShaders() {
		std::lock_guard lock(m->mutex);
		const RhiHost* h = host();
		if (!h || !m->device) {
			return 0;
		}
		std::vector<uint32_t> remade;
		for (uint32_t slot = 0; slot < m->modules.size(); ++slot) {
			auto& module = m->modules[slot];
			if (!module.live || module.desc.name.empty()) {
				continue;
			}
			auto source = h->loadShaderSource(module.desc.name);
			if (source.empty() || source == module.desc.source) {
				continue;
			}
			auto code = compileSpirv(module.desc.stage, module.desc.name, source, m->cacheDir);
			if (code.empty()) {
				RhiLog::error("D3D11RHI: %s does not compile; the old one stays", module.desc.name.c_str());
				continue;
			}
			auto reflection = D3DShader::reflect(code);
			if (!reflection.ok) {
				RhiLog::error("D3D11RHI: cannot read the bindings of %s; the old one stays", module.desc.name.c_str());
				continue;
			}
			module.desc.source = std::move(source);
			module.spirv = std::move(code);
			module.reflection = std::move(reflection);
			remade.push_back(slot | (module.generation << kHandleSlotBits));
		}
		if (remade.empty()) {
			return 0;
		}
		const auto uses = [&](const ShaderModuleHandle handle) {
			return handle.id != UINT32_MAX && std::find(remade.begin(), remade.end(), handle.id) != remade.end();
		};
		for (auto& pipeline : m->pipelines) {
			if (!pipeline.live) {
				continue;
			}
			const bool affected = pipeline.compute ? uses(pipeline.computeDesc.compute)
				: uses(pipeline.desc.shaders.vertex) || uses(pipeline.desc.shaders.fragment);
			if (!affected) {
				continue;
			}
			d11::Pipeline rebuilt = pipeline;
			if (m->buildPipeline(rebuilt)) {
				pipeline = std::move(rebuilt);
			}
		}
		m->r.point[0].pipeline = UINT32_MAX;
		m->r.point[1].pipeline = UINT32_MAX;
		return remade.size();
	}

	// ---- Recording ----

	CommandListHandle D3D11RHI::beginCommandList(const CommandListType type) {
		std::lock_guard lock(m->mutex);
		d11::CommandList list;
		list.type = type;
		list.recording = true;
		list.commands.swap(m->spareCommands);
		list.commands.clear();
		CommandListHandle handle;
		handle.id = D3DCommon::store(m->lists, m->freeLists, std::move(list));
		if (handle) {
			++m->openLists;
		}
		return handle;
	}

	void D3D11RHI::endCommandList(const CommandListHandle cmd) {
		std::lock_guard lock(m->mutex);
		if (auto* list = live(m->lists, cmd.id)) {
			list->recording = false;
		}
	}

	void D3D11RHI::cmdBeginRenderPass(const CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) {
		std::lock_guard lock(m->mutex);
		auto* list = recordingList(m->lists, cmd);
		if (!list) {
			return;
		}
		d11::CmdBeginPass rec;
		rec.info = beginInfo;
		rec.info.overrideClearColors = nullptr;
		rec.info.overrideClearDepth = nullptr;
		rec.info.overrideClearStencil = nullptr;
		if (beginInfo.overrideClearColors) {
			const auto* pass = live(m->passes, beginInfo.renderPass.id);
			const uint32_t count = pass ? (std::min)(pass->desc.colorAttachmentCount, 8u) : 0u;
			for (uint32_t i = 0; i < count; ++i) {
				rec.clearColors[i] = beginInfo.overrideClearColors[i];
			}
			rec.overrideColors = true;
		}
		if (beginInfo.overrideClearDepth) {
			rec.clearDepth = *beginInfo.overrideClearDepth;
			rec.overrideDepth = true;
		}
		if (beginInfo.overrideClearStencil) {
			rec.clearStencil = *beginInfo.overrideClearStencil;
			rec.overrideStencil = true;
		}
		list->commands.emplace_back(rec);
	}

	void D3D11RHI::cmdEndRenderPass(const CommandListHandle cmd) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdEndPass{});
		}
	}

	void D3D11RHI::cmdBindPipeline(const CommandListHandle cmd, const PipelineHandle pipeline) {
		std::lock_guard lock(m->mutex);
		auto* list = recordingList(m->lists, cmd);
		if (!list) {
			return;
		}
		list->commands.emplace_back(d11::CmdBindPipeline{ pipeline });
		if (const auto* bound = live(m->pipelines, pipeline.id)) {
			pipelineBound(cmd, bound->label);
		}
	}

	void D3D11RHI::cmdBindVertexBuffer(const CommandListHandle cmd, const uint32_t slot, const BufferHandle handle, const uint32_t offset) {
		std::lock_guard lock(m->mutex);
		auto* list = recordingList(m->lists, cmd);
		if (!list || slot >= d11::kMaxVertexBuffers) {
			return;
		}
		list->commands.emplace_back(d11::CmdBindVertex{ slot, handle, offset });
	}

	void D3D11RHI::cmdBindIndexBuffer(const CommandListHandle cmd, const BufferHandle handle, const IndexType type, const uint32_t offset) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdBindIndex{ handle, type, offset });
		}
	}

	void D3D11RHI::cmdBindDescriptorSets(const CommandListHandle cmd, const PipelineHandle layout, const uint32_t firstSet,
		const DescriptorSetHandle* sets, const uint32_t setCount, const uint32_t* dynamicOffsets, const uint32_t dynamicOffsetCount)
	{
		std::lock_guard lock(m->mutex);
		auto* list = recordingList(m->lists, cmd);
		if (!list || !sets || setCount == 0) {
			return;
		}
		if (firstSet + setCount > d11::kMaxSets) {
			RhiLog::error("cmdBindDescriptorSets: sets %u..%u, at most %u", firstSet, firstSet + setCount - 1, d11::kMaxSets);
			return;
		}
		d11::CmdBindSets rec;
		const auto* pipeline = live(m->pipelines, layout.id);
		rec.compute = pipeline && pipeline->compute;
		rec.firstSet = firstSet;
		rec.count = setCount;
		uint32_t nextOffset = 0;
		for (uint32_t i = 0; i < setCount; ++i) {
			const auto* set = live(m->sets, sets[i].id);
			if (!set) {
				continue;
			}
			rec.sets[i] = set->bindings;
			// As Vulkan takes them: the set's dynamic descriptors in ascending binding number, one offset an element.
			std::vector<const d11::BindingData*> dynamic;
			for (const auto& binding : *set->bindings) {
				if (isDynamicDescriptor(binding.type)) {
					dynamic.push_back(&binding);
				}
			}
			std::sort(dynamic.begin(), dynamic.end(), [](const auto* a, const auto* b) { return a->binding < b->binding; });
			for (const auto* binding : dynamic) {
				for (uint32_t element = 0; element < binding->buffers.size(); ++element) {
					if (dynamicOffsets && nextOffset < dynamicOffsetCount) {
						rec.dynamic[i].push_back({ binding->binding, element, dynamicOffsets[nextOffset] });
					}
					++nextOffset;
				}
			}
		}
		if (nextOffset != (dynamicOffsets ? dynamicOffsetCount : 0)) {
			RhiLog::error("cmdBindDescriptorSets: %u dynamic offsets for %u dynamic descriptors", dynamicOffsets ? dynamicOffsetCount : 0, nextOffset);
		}
		list->commands.emplace_back(std::move(rec));
	}

	void D3D11RHI::cmdPushConstants(const CommandListHandle cmd, PipelineHandle, ShaderStage, const void* data, const uint32_t size) {
		std::lock_guard lock(m->mutex);
		auto* list = recordingList(m->lists, cmd);
		if (!list || !data || size == 0) {
			return;
		}
		if (size > d11::kPushBytes) {
			RhiLog::error("D3D11RHI: %u bytes of push constants; at most %u", size, d11::kPushBytes);
			return;
		}
		const auto offset = static_cast<uint32_t>(list->pushData.size());
		list->pushData.insert(list->pushData.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
		list->commands.emplace_back(d11::CmdPush{ offset, size });
	}

	void D3D11RHI::cmdDraw(const CommandListHandle cmd, const uint32_t vertexCount, const uint32_t instanceCount, const uint32_t firstVertex,
		const uint32_t firstInstance)
	{
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd); list && vertexCount > 0 && instanceCount > 0) {
			list->commands.emplace_back(d11::CmdDraw{ vertexCount, instanceCount, firstVertex, firstInstance });
		}
	}

	void D3D11RHI::cmdDrawIndexed(const CommandListHandle cmd, const uint32_t indexCount, const uint32_t instanceCount, const uint32_t firstIndex,
		const int32_t vertexOffset, const uint32_t firstInstance)
	{
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd); list && indexCount > 0 && instanceCount > 0) {
			list->commands.emplace_back(d11::CmdDrawIndexed{ indexCount, instanceCount, firstIndex, vertexOffset, firstInstance });
		}
	}

	void D3D11RHI::cmdDrawIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride)
	{
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd); list && drawCount > 0) {
			d11::CmdDrawIndirect rec;
			rec.buffer = buffer;
			rec.offset = offset;
			rec.drawCount = drawCount;
			rec.stride = stride ? stride : 16u;
			list->commands.emplace_back(rec);
		}
	}

	void D3D11RHI::cmdDrawIndexedIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride)
	{
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd); list && drawCount > 0) {
			d11::CmdDrawIndirect rec;
			rec.buffer = buffer;
			rec.offset = offset;
			rec.drawCount = drawCount;
			rec.stride = stride ? stride : 20u;
			rec.indexed = true;
			list->commands.emplace_back(rec);
		}
	}

	void D3D11RHI::cmdDrawIndexedIndirectCount(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset,
		const BufferHandle countBuffer, const size_t countOffset, const uint32_t maxDrawCount, const uint32_t stride)
	{
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd); list && maxDrawCount > 0) {
			d11::CmdDrawIndirect rec;
			rec.buffer = buffer;
			rec.offset = offset;
			rec.drawCount = maxDrawCount;
			rec.stride = stride ? stride : 20u;
			rec.indexed = true;
			rec.countBuffer = countBuffer;
			rec.countOffset = countOffset;
			list->commands.emplace_back(rec);
		}
	}

	void D3D11RHI::cmdDispatch(const CommandListHandle cmd, const uint32_t groupCountX, const uint32_t groupCountY, const uint32_t groupCountZ) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd); list && groupCountX > 0 && groupCountY > 0 && groupCountZ > 0) {
			list->commands.emplace_back(d11::CmdDispatch{ groupCountX, groupCountY, groupCountZ });
		}
	}

	void D3D11RHI::cmdBlit(const CommandListHandle cmd, const FramebufferHandle src, const FramebufferHandle dst, const BlitMask mask,
		const BlitFilter filter)
	{
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdBlit{ src, dst, mask, filter });
		}
	}

	void D3D11RHI::cmdSetScissor(const CommandListHandle cmd, const int32_t x, const int32_t y, const uint32_t width, const uint32_t height) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdScissor{ x, y, width, height });
		}
	}

	void D3D11RHI::cmdSetDepthBias(const CommandListHandle cmd, const float constant, const float slope, const float clamp) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdDepthBias{ constant, slope, clamp });
		}
	}

	void D3D11RHI::cmdPipelineBarrier(CommandListHandle, const PipelineBarrier&) {
		// Direct3D 11 orders every read after the writes before it.
	}

	void D3D11RHI::cmdUpdateBuffer(const CommandListHandle cmd, const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		std::lock_guard lock(m->mutex);
		if (!recordingList(m->lists, cmd)) {
			return;
		}
		// At the call, ahead of every command of the list, which runs at its submit.
		if (auto* buffer = live(m->buffers, handle.id)) {
			m->writeBuffer(*buffer, offset, size, data);
		}
	}

	void D3D11RHI::cmdCopyBuffer(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst, const size_t srcOffset,
		const size_t dstOffset, const size_t size)
	{
		std::lock_guard lock(m->mutex);
		auto* list = recordingList(m->lists, cmd);
		if (!list || size == 0) {
			return;
		}
		const auto* source = live(m->buffers, src.id);
		const auto* destination = live(m->buffers, dst.id);
		if (!source || !destination || srcOffset + size > source->desc.size || dstOffset + size > destination->desc.size) {
			RhiLog::error("D3D11RHI: cmdCopyBuffer out of range src=%zu dst=%zu size=%zu", srcOffset, dstOffset, size);
			return;
		}
		list->commands.emplace_back(d11::CmdCopyBuffer{ src, dst, srcOffset, dstOffset, size });
	}

	void D3D11RHI::cmdBeginRegion(const CommandListHandle cmd, const char* name) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdRegion{ widen(name), true });
		}
	}

	void D3D11RHI::cmdEndRegion(const CommandListHandle cmd) {
		std::lock_guard lock(m->mutex);
		if (auto* list = recordingList(m->lists, cmd)) {
			list->commands.emplace_back(d11::CmdRegion{ {}, false });
		}
	}

	// ---- Replay ----

	d11::Pipeline* D3D11RHI::Impl::bound(const bool compute) {
		auto* pipeline = live(pipelines, r.point[compute ? 1 : 0].pipeline);
		return pipeline && pipeline->compute == compute ? pipeline : nullptr;
	}

	void D3D11RHI::Impl::unbindResources(const bool graphics, const bool compute) {
		static ID3D11ShaderResourceView* const noResources[d11::kShaderResources] = {};
		static ID3D11UnorderedAccessView* const noUavs[d11::kUavs] = {};
		if (graphics) {
			if (r.resources[0] > 0) {
				ctx->VSSetShaderResources(0, r.resources[0], noResources);
				r.resources[0] = 0;
			}
			if (r.resources[1] > 0) {
				ctx->PSSetShaderResources(0, r.resources[1], noResources);
				r.resources[1] = 0;
			}
			r.point[0].bindsDirty = true;
		}
		if (compute) {
			if (r.resources[2] > 0) {
				ctx->CSSetShaderResources(0, r.resources[2], noResources);
				r.resources[2] = 0;
			}
			if (r.computeUavs > 0) {
				ctx->CSSetUnorderedAccessViews(0, r.computeUavs, noUavs, nullptr);
				r.computeUavs = 0;
			}
			r.point[1].bindsDirty = true;
		}
	}

	void D3D11RHI::Impl::endPass() {
		if (!r.inPass) {
			return;
		}
		ctx->OMSetRenderTargets(0, nullptr, nullptr);
		if (r.graphicsUavs > 0) {
			static ID3D11UnorderedAccessView* const noUavs[d11::kUavs] = {};
			ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, d11::kGraphicsUavBase, r.graphicsUavs, noUavs, nullptr);
			r.graphicsUavs = 0;
		}
		r.inPass = false;
		r.point[0].bindsDirty = true;
	}

	ID3D11RasterizerState* D3D11RHI::Impl::rasterState(const D3D11_RASTERIZER_DESC& base, const float bias[3], const bool biased) {
		D3D11_RASTERIZER_DESC desc = base;
		if (biased) {
			desc.DepthBias = static_cast<INT>(bias[0] >= 0.f ? bias[0] + 0.5f : bias[0] - 0.5f);
			desc.SlopeScaledDepthBias = bias[1];
			desc.DepthBiasClamp = bias[2];
		}
		// Keyed by the whole description. A bias that moves every frame (a shadow cascade's, by its depth range) makes a
		// state a frame, and Direct3D 11 holds at most 4096 at once: past kRasterStates the half least lately used go (a
		// context keeps one it still has bound alive for as long as it needs it).
		uint64_t key = 14695981039346656037ull;
		const auto* bytes = reinterpret_cast<const uint8_t*>(&desc);
		for (size_t i = 0; i < sizeof(desc); ++i) {
			key ^= bytes[i];
			key *= 1099511628211ull;
		}
		++rasterUse;
		if (const auto it = rasterStates.find(key); it != rasterStates.end() && std::memcmp(&it->second.desc, &desc, sizeof(desc)) == 0) {
			it->second.used = rasterUse;
			return it->second.state.Get();
		}
		constexpr size_t kRasterStates = 1024;
		if (rasterStates.size() >= kRasterStates) {
			std::vector<uint64_t> uses;
			uses.reserve(rasterStates.size());
			for (const auto& [hash, entry] : rasterStates) {
				uses.push_back(entry.used);
			}
			std::nth_element(uses.begin(), uses.begin() + uses.size() / 2, uses.end());
			const uint64_t cut = uses[uses.size() / 2];
			std::erase_if(rasterStates, [cut](const auto& item) { return item.second.used < cut; });
		}
		d11::ComPtr<ID3D11RasterizerState> state;
		const HRESULT hr = device->CreateRasterizerState(&desc, &state);
		if (FAILED(hr)) {
			checkHr(hr, "CreateRasterizerState");
			return nullptr;
		}
		rasterStates[key] = { desc, state, rasterUse };
		return state.Get();
	}

	void D3D11RHI::Impl::applyGraphicsState() {
		auto* p = bound(false);
		if (!p || !r.stateDirty) {
			return;
		}
		ctx->IASetInputLayout(p->inputLayout.Get());
		ctx->IASetPrimitiveTopology(p->topology);
		ctx->VSSetShader(p->vs.Get(), nullptr, 0);
		ctx->PSSetShader(p->ps.Get(), nullptr, 0);
		ctx->OMSetBlendState(p->blendState.Get(), nullptr, 0xFFFFFFFFu);
		ctx->OMSetDepthStencilState(p->depthState.Get(), p->stencilRef);
		ctx->RSSetState(rasterState(p->raster, r.bias, p->desc.depthBias));
		ctx->RSSetScissorRects(1, &r.scissor);
		r.stateDirty = false;
	}

	// A stage that samples with more textures than registers (d11::SharedSamplers), for the sampler states bound now:
	// the textures whose states are one share a register, a comparison sampler apart from the rest (HLSL types them
	// apart), an array a run of its own after them. Its variant for that is compiled once and set, and the binds given
	// the registers, for applyBinds to fill.
	bool D3D11RHI::Impl::shareSamplers(d11::Pipeline& p, const uint32_t s) {
		auto& shared = *p.shared[s];
		const auto& point = r.point[p.compute ? 1 : 0];
		const auto stateOf = [&](const d11::PipelineBind& bind) -> ID3D11SamplerState* {
			if (const auto& sets = point.sets[bind.set]) {
				for (const auto& binding : *sets) {
					if (binding.binding == bind.binding && !binding.images.empty()) {
						const auto* sampler = live(samplers, binding.images[0].sampler.id);
						return sampler ? sampler->state.Get() : linearSampler.Get();
					}
				}
			}
			return linearSampler.Get();
		};
		std::vector<std::pair<ID3D11SamplerState*, bool>> states;
		std::vector<uint32_t> registers(shared.samplers.size());
		for (size_t i = 0; i < shared.samplers.size(); ++i) {
			const auto& sampler = shared.samplers[i];
			if (sampler.count > 1) {
				continue;
			}
			const std::pair state{ stateOf(p.binds[sampler.bind]), sampler.comparison };
			const auto it = std::find(states.begin(), states.end(), state);
			registers[i] = static_cast<uint32_t>(it - states.begin());
			if (it == states.end()) {
				states.push_back(state);
			}
		}
		uint32_t count = static_cast<uint32_t>(states.size());
		for (size_t i = 0; i < shared.samplers.size(); ++i) {
			if (shared.samplers[i].count > 1) {
				registers[i] = count;
				count += shared.samplers[i].count;
			}
		}
		if (count > d11::kSamplers) {
			RhiLog::error("D3D11RHI: %s samples with %u sampler states; Direct3D 11 has %u a stage", shared.name.c_str(), count, d11::kSamplers);
			return false;
		}
		std::string key;
		for (const uint32_t at : registers) {
			key.push_back(static_cast<char>(at));
		}
		auto& variant = shared.variants[key];
		if (!variant.ps && !variant.cs) {
			std::string text = shared.hlsl;
			std::vector<bool> declared(count);
			for (size_t i = 0; i < shared.samplers.size(); ++i) {
				const auto& sampler = shared.samplers[i];
				const std::string type = sampler.comparison ? "SamplerComparisonState " : "SamplerState ";
				const std::string at = " : register(s" + std::to_string(registers[i]) + ");";
				std::string now;
				if (sampler.count > 1) {
					now = sampler.declaration.substr(0, sampler.declaration.rfind(';')) + at;
				}
				else {
					const std::string name = "sfeSharedSampler" + std::to_string(registers[i]);
					if (!declared[registers[i]]) {
						declared[registers[i]] = true;
						now = type + name + at + "\n";
					}
					now += "#define _" + sampler.name + "_sampler " + name;
				}
				if (const size_t where = text.find(sampler.declaration); where != std::string::npos) {
					text.replace(where, sampler.declaration.size(), now);
				}
			}
			std::string error;
			const auto stage = p.compute ? ShaderStage::Compute : ShaderStage::Fragment;
			const auto code = D3DShader::compile(text, stage, 50, shared.name + ".shared", cacheDir, error);
			HRESULT hr = E_FAIL;
			if (!code.empty()) {
				hr = p.compute ? device->CreateComputeShader(code.data(), code.size(), nullptr, &variant.cs)
					: device->CreatePixelShader(code.data(), code.size(), nullptr, &variant.ps);
			}
			if (FAILED(hr)) {
				RhiLog::error("D3D11RHI: %s with its samplers shared does not compile as HLSL:\n%s", shared.name.c_str(), error.c_str());
				shared.variants.erase(key);
				return false;
			}
			variant.registers = registers;
			variant.count = count;
		}
		for (auto& bind : p.binds) {
			bind.stages[s].sampler = 0;
			bind.stages[s].samplers = 0;
		}
		for (size_t i = 0; i < shared.samplers.size(); ++i) {
			auto& st = p.binds[shared.samplers[i].bind].stages[s];
			st.sampler = variant.registers[i];
			st.samplers = shared.samplers[i].count;
		}
		p.samplerCount[s] = variant.count;
		if (p.compute) {
			p.cs = variant.cs;
			ctx->CSSetShader(p.cs.Get(), nullptr, 0);
		}
		else {
			p.ps = variant.ps;
			ctx->PSSetShader(p.ps.Get(), nullptr, 0);
		}
		return true;
	}

	void D3D11RHI::Impl::applyBinds(const bool compute) {
		auto& point = r.point[compute ? 1 : 0];
		auto* p = bound(compute);
		if (!p || !point.bindsDirty) {
			return;
		}
		point.bindsDirty = false;
		for (uint32_t s = 0; s < 2; ++s) {
			if (p->shared[s]) {
				shareSamplers(*p, s);
			}
		}

		struct Stage {
			std::array<ID3D11Buffer*, d11::kConstantSlots> cb{};
			std::array<UINT, d11::kConstantSlots> first{};
			std::array<UINT, d11::kConstantSlots> num{};
			std::array<ID3D11ShaderResourceView*, d11::kShaderResources> srv{};
			std::array<ID3D11SamplerState*, d11::kSamplers> sampler{};
		};
		Stage stages[2];
		std::array<ID3D11UnorderedAccessView*, d11::kUavs> uavs{};
		for (auto& stage : stages) {
			stage.num.fill(16);
		}

		const auto dynamicOffset = [&](const uint32_t set, const uint32_t binding, const uint32_t element) -> size_t {
			for (const auto& entry : point.dynamic[set]) {
				if (entry.binding == binding && entry.element == element) {
					return entry.offset;
				}
			}
			return 0;
		};

		for (const auto& bind : p->binds) {
			const auto& sets = point.sets[bind.set];
			const d11::BindingData* data = nullptr;
			if (sets) {
				for (const auto& binding : *sets) {
					if (binding.binding == bind.binding) {
						data = &binding;
						break;
					}
				}
			}
			if (!data) {
				continue;
			}
			for (uint32_t e = 0; e < bind.count; ++e) {
				switch (bind.kind) {
				case D3DShader::ResourceKind::UniformBuffer: {
					if (e >= data->buffers.size()) {
						break;
					}
					const auto& info = data->buffers[e];
					auto* buffer = live(buffers, info.buffer.id);
					if (!buffer) {
						break;
					}
					ID3D11Buffer* cb = constantsOf(*buffer);
					if (!cb) {
						break;
					}
					size_t offset = info.offset + dynamicOffset(bind.set, bind.binding, e);
					if (offset >= buffer->bytes) {
						break;
					}
					size_t range = info.range ? info.range : buffer->desc.size - (std::min)(offset, buffer->desc.size);
					range = (std::min)((std::max)(range, size_t{ 16 }), size_t{ 65536 });
					UINT first = 0;
					UINT num = 0;
					if (offset % d11::kConstantAlign == 0) {
						first = static_cast<UINT>(offset / 16);
						num = static_cast<UINT>((std::min)(d11::roundUp(range, d11::kConstantAlign), buffer->bytes - offset) / 16);
					}
					else {
						// A window Direct3D cannot start there: copied where it can.
						const size_t bytes = d11::roundUp(range, d11::kConstantAlign);
						if (constantScratchAt + bytes > (size_t{ 1 } << 20)) {
							constantScratchAt = 0;
						}
						const D3D11_BOX box{ static_cast<UINT>(offset), 0, 0, static_cast<UINT>((std::min)(offset + range, buffer->bytes)), 1, 1 };
						ctx->CopySubresourceRegion(constantScratch.Get(), 0, static_cast<UINT>(constantScratchAt), 0, 0, cb, 0, &box);
						cb = constantScratch.Get();
						first = static_cast<UINT>(constantScratchAt / 16);
						num = static_cast<UINT>(bytes / 16);
						constantScratchAt += bytes;
					}
					for (uint32_t s = 0; s < 2; ++s) {
						if (bind.stages[s].used) {
							stages[s].cb[bind.stages[s].cbv + e] = cb;
							stages[s].first[bind.stages[s].cbv + e] = first;
							stages[s].num[bind.stages[s].cbv + e] = num;
						}
					}
					break;
				}
				case D3DShader::ResourceKind::StorageBuffer: {
					if (e >= data->buffers.size()) {
						break;
					}
					const auto& info = data->buffers[e];
					auto* buffer = live(buffers, info.buffer.id);
					if (!buffer) {
						break;
					}
					const size_t offset = info.offset + dynamicOffset(bind.set, bind.binding, e);
					const size_t range = info.range ? info.range : buffer->desc.size - (std::min)(offset, buffer->desc.size);
					if (bind.stages[0].uav || bind.stages[1].uav) {
						uavs[bind.uav + e] = bufferUav(*buffer, offset, range);
						gpuWrote(info.buffer.id);
					}
					for (uint32_t s = 0; s < 2; ++s) {
						if (bind.stages[s].used && !bind.stages[s].uav) {
							stages[s].srv[bind.stages[s].srv + e] = bufferSrv(*buffer, offset, range);
						}
					}
					break;
				}
				case D3DShader::ResourceKind::Texture: {
					if (e >= data->images.size()) {
						break;
					}
					const auto& image = data->images[e];
					auto* texture = live(textures, image.texture.id);
					const auto* sampler = live(samplers, image.sampler.id);
					for (uint32_t s = 0; s < 2; ++s) {
						if (bind.stages[s].used) {
							stages[s].srv[bind.stages[s].srv + e] = texture ? texture->srv.Get() : nullptr;
							if (e < bind.stages[s].samplers) {
								stages[s].sampler[bind.stages[s].sampler + e] = sampler ? sampler->state.Get() : linearSampler.Get();
							}
						}
					}
					break;
				}
				case D3DShader::ResourceKind::StorageImage: {
					if (e >= data->images.size()) {
						break;
					}
					const auto& image = data->images[e];
					if (auto* texture = live(textures, image.texture.id)) {
						uavs[bind.uav + e] = textureUav(*texture, image.mipLevel);
					}
					break;
				}
				}
			}
		}

		if (compute) {
			auto& stage = stages[0];
			if (p->constantCount[0] > 0) {
				ctx->CSSetConstantBuffers1(0, p->constantCount[0], stage.cb.data(), stage.first.data(), stage.num.data());
			}
			const uint32_t resources = (std::max)(p->resourceCount[0], r.resources[2]);
			if (resources > 0) {
				ctx->CSSetShaderResources(0, resources, stage.srv.data());
			}
			r.resources[2] = p->resourceCount[0];
			if (p->samplerCount[0] > 0) {
				ctx->CSSetSamplers(0, p->samplerCount[0], stage.sampler.data());
			}
			const uint32_t uavCount = (std::max)(p->uavCount, r.computeUavs);
			if (uavCount > 0) {
				ctx->CSSetUnorderedAccessViews(0, uavCount, uavs.data(), nullptr);
			}
			r.computeUavs = p->uavCount;
			return;
		}
		for (uint32_t s = 0; s < 2; ++s) {
			auto& stage = stages[s];
			const uint32_t resources = (std::max)(p->resourceCount[s], r.resources[s]);
			if (s == 0) {
				if (p->constantCount[0] > 0) {
					ctx->VSSetConstantBuffers1(0, p->constantCount[0], stage.cb.data(), stage.first.data(), stage.num.data());
				}
				if (resources > 0) {
					ctx->VSSetShaderResources(0, resources, stage.srv.data());
				}
				if (p->samplerCount[0] > 0) {
					ctx->VSSetSamplers(0, p->samplerCount[0], stage.sampler.data());
				}
			}
			else {
				if (p->constantCount[1] > 0) {
					ctx->PSSetConstantBuffers1(0, p->constantCount[1], stage.cb.data(), stage.first.data(), stage.num.data());
				}
				if (resources > 0) {
					ctx->PSSetShaderResources(0, resources, stage.srv.data());
				}
				if (p->samplerCount[1] > 0) {
					ctx->PSSetSamplers(0, p->samplerCount[1], stage.sampler.data());
				}
			}
			r.resources[s] = p->resourceCount[s];
		}
		const uint32_t uavCount = (std::max)(p->uavCount, r.graphicsUavs);
		if (uavCount > 0) {
			ctx->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, d11::kGraphicsUavBase,
				uavCount, uavs.data() + d11::kGraphicsUavBase, nullptr);
		}
		r.graphicsUavs = p->uavCount;
	}

	void D3D11RHI::Impl::applyPush(const bool compute) {
		auto& point = r.point[compute ? 1 : 0];
		auto* p = bound(compute);
		if (!p || !point.pushDirty || p->pushSize == 0) {
			return;
		}
		point.pushDirty = false;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(ctx->Map(pushConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			return;
		}
		std::memcpy(mapped.pData, r.push.data(), d11::kPushBytes);
		ctx->Unmap(pushConstants.Get(), 0);
		ID3D11Buffer* cb = pushConstants.Get();
		if (compute) {
			ctx->CSSetConstantBuffers(d11::kPushRegister, 1, &cb);
		}
		else {
			ctx->VSSetConstantBuffers(d11::kPushRegister, 1, &cb);
			ctx->PSSetConstantBuffers(d11::kPushRegister, 1, &cb);
		}
	}

	void D3D11RHI::Impl::applyVertexInfo(const int32_t baseVertex, const uint32_t baseInstance) {
		auto* p = bound(false);
		if (!p || !p->usesVertexInfo || (baseVertex == r.baseVertex && baseInstance == r.baseInstance)) {
			return;
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(ctx->Map(vertexInfo.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			return;
		}
		const int32_t values[4] = { baseVertex, static_cast<int32_t>(baseInstance), 0, 0 };
		std::memcpy(mapped.pData, values, sizeof(values));
		ctx->Unmap(vertexInfo.Get(), 0);
		ID3D11Buffer* cb = vertexInfo.Get();
		ctx->VSSetConstantBuffers(d11::kVertexInfoRegister, 1, &cb);
		r.baseVertex = baseVertex;
		r.baseInstance = baseInstance;
	}

	void D3D11RHI::Impl::applyVertexBuffers() {
		auto* p = bound(false);
		if (!p || !r.vertexDirty) {
			return;
		}
		r.vertexDirty = false;
		std::array<ID3D11Buffer*, d11::kMaxVertexBuffers> vbs{};
		std::array<UINT, d11::kMaxVertexBuffers> offsets{};
		uint32_t count = 0;
		for (uint32_t slot = 0; slot < d11::kMaxVertexBuffers; ++slot) {
			if (auto* buffer = live(buffers, r.vertex[slot].buffer.id); buffer && buffer->buffer) {
				vbs[slot] = buffer->buffer.Get();
				offsets[slot] = r.vertex[slot].offset;
				count = slot + 1;
			}
		}
		if (count > 0) {
			ctx->IASetVertexBuffers(0, count, vbs.data(), p->strides.data(), offsets.data());
		}
		if (auto* index = live(buffers, r.index.id); index && index->buffer) {
			ctx->IASetIndexBuffer(index->buffer.Get(), r.indexType == IndexType::Uint32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, r.indexOffset);
		}
	}

	void D3D11RHI::Impl::execBeginPass(const d11::CmdBeginPass& cmd) {
		endPass();
		const auto* pass = live(passes, cmd.info.renderPass.id);
		auto* fb = live(framebuffers, cmd.info.framebuffer.id);
		if (!pass || !fb || fb->backbuffer) {
			RhiLog::error("D3D11RHI: cmdBeginRenderPass rejected: %s",
				fb && fb->backbuffer ? "the backbuffer cannot be a render pass target" : "invalid render pass or framebuffer");
			return;
		}
		// What may be sampled is let go before it is drawn into.
		unbindResources(true, true);
		std::array<ID3D11RenderTargetView*, 8> rtvs{};
		const auto count = static_cast<uint32_t>((std::min)(fb->rtvs.size(), rtvs.size()));
		for (uint32_t i = 0; i < count; ++i) {
			rtvs[i] = fb->rtvs[i].Get();
		}
		ID3D11DepthStencilView* dsv = pass->desc.hasDepthStencil ? fb->dsv.Get() : nullptr;
		ctx->OMSetRenderTargets(count, rtvs.data(), dsv);

		const int width = (std::max)(1, cmd.info.width);
		const int height = (std::max)(1, cmd.info.height);
		const bool whole = cmd.info.x <= 0 && cmd.info.y <= 0 && width >= static_cast<int>(fb->desc.width) && height >= static_cast<int>(fb->desc.height);
		const D3D11_RECT area{ cmd.info.x, cmd.info.y, cmd.info.x + width, cmd.info.y + height };
		for (uint32_t i = 0; i < count && i < pass->desc.colorAttachmentCount; ++i) {
			if (pass->desc.colorAttachments[i].loadOp != AttachmentLoadOp::Clear) {
				continue;
			}
			const RhiVec4 c = cmd.overrideColors ? cmd.clearColors[i] : pass->desc.colorAttachments[i].clearColor;
			const float color[4] = { c.x, c.y, c.z, c.w };
			if (whole) {
				ctx->ClearRenderTargetView(rtvs[i], color);
			}
			else {
				ctx->ClearView(rtvs[i], color, &area, 1);
			}
		}
		if (dsv && pass->desc.depthAttachment.loadOp == AttachmentLoadOp::Clear) {
			const float depth = cmd.overrideDepth ? cmd.clearDepth : pass->desc.depthAttachment.clearDepth;
			const uint8_t stencil = cmd.overrideStencil ? cmd.clearStencil : pass->desc.depthAttachment.clearStencil;
			ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | (pass->desc.depthAttachment.hasStencil ? D3D11_CLEAR_STENCIL : 0u), depth, stencil);
		}
		const D3D11_VIEWPORT viewport{ static_cast<float>(cmd.info.x), static_cast<float>(cmd.info.y), static_cast<float>(width),
			static_cast<float>(height), 0.f, 1.f };
		ctx->RSSetViewports(1, &viewport);
		r.scissor = area;
		r.passX = cmd.info.x;
		r.passY = cmd.info.y;
		r.passWidth = width;
		r.passHeight = height;
		r.inPass = true;
		r.stateDirty = true;
	}

	void D3D11RHI::Impl::execBlit(const d11::CmdBlit& cmd) {
		auto* src = live(framebuffers, cmd.src.id);
		if (!src) {
			return;
		}
		auto* dst = live(framebuffers, cmd.dst.id);
		if (!dst || dst->backbuffer) {
			// Onto the window: what present() puts there.
			if ((cmd.mask & BlitMask::Color) && !src->desc.colorAttachments.empty()) {
				rhi.m_presentSource = src->desc.colorAttachments[0].texture;
			}
			return;
		}
		endPass();
		unbindResources(true, true);
		const auto subresourceOf = [](const d11::Texture& texture, const FramebufferAttachmentDesc& attachment) {
			const uint32_t layer = attachment.layer == UINT32_MAX ? 0u : attachment.layer;
			return texture.desc.dimension == TextureDimension::Tex3D ? attachment.mipLevel : D3D11CalcSubresource(attachment.mipLevel, layer, texture.levels);
		};
		const uint32_t srcW = (std::max)(1u, src->desc.width);
		const uint32_t srcH = (std::max)(1u, src->desc.height);
		const uint32_t dstW = (std::max)(1u, dst->desc.width);
		const uint32_t dstH = (std::max)(1u, dst->desc.height);
		const bool sameSize = srcW == dstW && srcH == dstH;

		const auto blitOne = [&](const FramebufferAttachmentDesc& from, const FramebufferAttachmentDesc& to, const bool depth) {
			auto* s = live(textures, from.texture.id);
			auto* d = live(textures, to.texture.id);
			if (!s || !d) {
				return;
			}
			const UINT srcSub = subresourceOf(*s, from);
			const UINT dstSub = subresourceOf(*d, to);
			const bool sameFormat = s->info.resource == d->info.resource;
			if (s->desc.sampleCount > 1 && d->desc.sampleCount == 1) {
				if (!depth && sameSize && sameFormat) {
					ctx->ResolveSubresource(d->resource.Get(), dstSub, s->resource.Get(), srcSub, s->info.view);
				}
				else {
					RhiLog::error("D3D11RHI: a blit from a multisampled %s is resolved only to one of its size and format", depth ? "depth" : "colour");
				}
				return;
			}
			const bool wholeLevel = (std::max)(1u, s->desc.width >> from.mipLevel) == srcW && (std::max)(1u, s->desc.height >> from.mipLevel) == srcH
				&& (std::max)(1u, d->desc.width >> to.mipLevel) == dstW && (std::max)(1u, d->desc.height >> to.mipLevel) == dstH;
			if (sameSize && sameFormat && s->desc.sampleCount == d->desc.sampleCount && (wholeLevel || !depth)) {
				if (depth || s->desc.sampleCount > 1) {
					ctx->CopySubresourceRegion(d->resource.Get(), dstSub, 0, 0, 0, s->resource.Get(), srcSub, nullptr);
				}
				else {
					const D3D11_BOX box{ 0, 0, 0, srcW, srcH, 1 };
					ctx->CopySubresourceRegion(d->resource.Get(), dstSub, 0, 0, 0, s->resource.Get(), srcSub, &box);
				}
				return;
			}
			if (s->desc.dimension != TextureDimension::Tex2D || s->desc.sampleCount > 1 || s->info.integer) {
				RhiLog::error("D3D11RHI: a scaled blit is from a plain 2D texture of floats only");
				return;
			}
			if (depth) {
				ctx->OMSetRenderTargets(0, nullptr, dst->dsv.Get());
				ctx->OMSetDepthStencilState(depthWriteAlways.Get(), 0);
				drawFullscreen(s->srv.Get(), blitDepthPs.Get(), false, cmd.filter == BlitFilter::Linear, dstW, dstH);
			}
			else {
				ID3D11RenderTargetView* rtv = dst->rtvs.empty() ? nullptr : dst->rtvs[0].Get();
				ctx->OMSetRenderTargets(1, &rtv, nullptr);
				ctx->OMSetDepthStencilState(noDepth.Get(), 0);
				drawFullscreen(s->srv.Get(), blitPs.Get(), false, cmd.filter == BlitFilter::Linear, dstW, dstH);
			}
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
		};
		if ((cmd.mask & BlitMask::Color) && !src->desc.colorAttachments.empty() && !dst->desc.colorAttachments.empty()) {
			blitOne(src->desc.colorAttachments[0], dst->desc.colorAttachments[0], false);
		}
		if ((cmd.mask & BlitMask::Depth) && src->desc.depthStencilAttachment && dst->desc.depthStencilAttachment && dst->dsv) {
			blitOne(*src->desc.depthStencilAttachment, *dst->desc.depthStencilAttachment, true);
		}
		r.stateDirty = true;
	}

	void D3D11RHI::Impl::execDrawIndirect(const d11::CmdDrawIndirect& cmd) {
		auto* p = bound(false);
		auto* args = live(buffers, cmd.buffer.id);
		if (!p || !args || !args->buffer || !r.inPass) {
			return;
		}
		applyGraphicsState();
		applyBinds(false);
		applyPush(false);
		applyVertexBuffers();
		const bool counted = static_cast<bool>(cmd.countBuffer);
		if (!counted && !p->usesVertexInfo) {
			for (uint32_t i = 0; i < cmd.drawCount; ++i) {
				const auto at = static_cast<UINT>(cmd.offset + static_cast<size_t>(i) * cmd.stride);
				if (cmd.indexed) {
					ctx->DrawIndexedInstancedIndirect(args->buffer.Get(), at);
				}
				else {
					ctx->DrawInstancedIndirect(args->buffer.Get(), at);
				}
			}
			return;
		}

		// The records copied by a compute shader: those past the count drawn with no instances, each one's base vertex
		// and instance put where its draw's vertex shader reads them.
		const uint32_t records = cmd.drawCount;
		if (records > indirectRecords) {
			uint32_t capacity = 64;
			while (capacity < records) {
				capacity *= 2;
			}
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = capacity * 20u;
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
			indirectArgs.Reset();
			indirectArgsUav.Reset();
			indirectInfoScratch.Reset();
			indirectInfoScratchUav.Reset();
			indirectInfo.Reset();
			checkHr(device->CreateBuffer(&bd, nullptr, &indirectArgs), "the indirect records");
			bd.ByteWidth = capacity * 256u;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			checkHr(device->CreateBuffer(&bd, nullptr, &indirectInfoScratch), "the indirect bases");
			bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			bd.MiscFlags = 0;
			checkHr(device->CreateBuffer(&bd, nullptr, &indirectInfo), "the indirect constants");
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = DXGI_FORMAT_R32_TYPELESS;
			uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			uav.Buffer.NumElements = capacity * 5u;
			if (indirectArgs) {
				device->CreateUnorderedAccessView(indirectArgs.Get(), &uav, &indirectArgsUav);
			}
			uav.Buffer.NumElements = capacity * 64u;
			if (indirectInfoScratch) {
				device->CreateUnorderedAccessView(indirectInfoScratch.Get(), &uav, &indirectInfoScratchUav);
			}
			indirectRecords = indirectArgsUav && indirectInfoScratchUav && indirectInfo ? capacity : 0;
			if (indirectRecords == 0) {
				return;
			}
		}
		auto* countBuffer = counted ? live(buffers, cmd.countBuffer.id) : args;
		if (!countBuffer || !countBuffer->buffer) {
			return;
		}
		ID3D11ShaderResourceView* inputs[2] = { bufferSrv(*args, 0, args->bytes), bufferSrv(*countBuffer, 0, countBuffer->bytes) };
		ID3D11UnorderedAccessView* outputs[2] = { indirectArgsUav.Get(), indirectInfoScratchUav.Get() };
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(ctx->Map(indirectPrepParams.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			return;
		}
		const uint32_t params[8] = { static_cast<uint32_t>(cmd.offset), cmd.stride, static_cast<uint32_t>(cmd.countOffset), records,
			cmd.indexed ? 1u : 0u, counted ? 1u : 0u, kVertexIdHasFirstVertex ? 1u : 0u, 0u };
		std::memcpy(mapped.pData, params, sizeof(params));
		ctx->Unmap(indirectPrepParams.Get(), 0);
		ID3D11Buffer* paramsCb = indirectPrepParams.Get();
		unbindResources(false, true);
		ctx->CSSetShader(indirectPrep.Get(), nullptr, 0);
		ctx->CSSetConstantBuffers(0, 1, &paramsCb);
		ctx->CSSetShaderResources(0, 2, inputs);
		ctx->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
		ctx->Dispatch((records + 63u) / 64u, 1, 1);
		r.resources[2] = 2;
		r.computeUavs = 2;
		unbindResources(false, true);
		r.point[1].pushDirty = true;

		if (p->usesVertexInfo) {
			const D3D11_BOX box{ 0, 0, 0, records * 256u, 1, 1 };
			ctx->CopySubresourceRegion(indirectInfo.Get(), 0, 0, 0, 0, indirectInfoScratch.Get(), 0, &box);
		}
		ID3D11Buffer* info = indirectInfo.Get();
		for (uint32_t i = 0; i < records; ++i) {
			if (p->usesVertexInfo) {
				const UINT first = i * 16u;
				const UINT num = 16u;
				ctx->VSSetConstantBuffers1(d11::kVertexInfoRegister, 1, &info, &first, &num);
			}
			if (cmd.indexed) {
				ctx->DrawIndexedInstancedIndirect(indirectArgs.Get(), i * 20u);
			}
			else {
				ctx->DrawInstancedIndirect(indirectArgs.Get(), i * 20u);
			}
		}
		r.baseVertex = INT_MIN;
	}

	void D3D11RHI::Impl::execDispatch(const d11::CmdDispatch& cmd) {
		auto* p = bound(true);
		if (!p || !p->cs) {
			return;
		}
		if (p->uavCount > 0) {
			// What it writes may be bound for drawing: let go first, as Direct3D would with a warning.
			unbindResources(true, false);
			static ID3D11Buffer* const noBuffers[d11::kMaxVertexBuffers] = {};
			static const UINT zeros[d11::kMaxVertexBuffers] = {};
			ctx->IASetVertexBuffers(0, d11::kMaxVertexBuffers, noBuffers, zeros, zeros);
			ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_R16_UINT, 0);
			r.vertexDirty = true;
		}
		ctx->CSSetShader(p->cs.Get(), nullptr, 0);
		applyBinds(true);
		applyPush(true);
		if (p->usesWorkgroups) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(ctx->Map(workgroups.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				const uint32_t counts[4] = { cmd.x, cmd.y, cmd.z, 0 };
				std::memcpy(mapped.pData, counts, sizeof(counts));
				ctx->Unmap(workgroups.Get(), 0);
			}
			ID3D11Buffer* cb = workgroups.Get();
			ctx->CSSetConstantBuffers(d11::kWorkgroupsRegister, 1, &cb);
		}
		ctx->Dispatch(cmd.x, cmd.y, cmd.z);
		if (r.computeUavs > 0) {
			static ID3D11UnorderedAccessView* const noUavs[d11::kUavs] = {};
			ctx->CSSetUnorderedAccessViews(0, r.computeUavs, noUavs, nullptr);
			r.computeUavs = 0;
			r.point[1].bindsDirty = true;
		}
	}

	void D3D11RHI::Impl::replay(d11::CommandList& list) {
		// Nothing is bound when a list begins, as on Vulkan.
		for (auto& point : r.point) {
			point = {};
		}
		r.stateDirty = true;
		r.vertexDirty = true;
		r.vertex = {};
		r.index = {};
		r.baseVertex = INT_MIN;
		r.bias[0] = r.bias[1] = r.bias[2] = 0.f;

		for (const auto& command : list.commands) {
			if (const auto* c = std::get_if<d11::CmdDraw>(&command)) {
				if (!r.inPass || !bound(false)) {
					continue;
				}
				applyGraphicsState();
				applyBinds(false);
				applyPush(false);
				applyVertexBuffers();
				applyVertexInfo(kVertexIdHasFirstVertex ? 0 : static_cast<int32_t>(c->firstVertex), c->firstInstance);
				ctx->DrawInstanced(c->vertexCount, c->instanceCount, c->firstVertex, c->firstInstance);
			}
			else if (const auto* c = std::get_if<d11::CmdDrawIndexed>(&command)) {
				if (!r.inPass || !bound(false)) {
					continue;
				}
				applyGraphicsState();
				applyBinds(false);
				applyPush(false);
				applyVertexBuffers();
				applyVertexInfo(c->vertexOffset, c->firstInstance);
				ctx->DrawIndexedInstanced(c->indexCount, c->instanceCount, c->firstIndex, c->vertexOffset, c->firstInstance);
			}
			else if (const auto* c = std::get_if<d11::CmdBindSets>(&command)) {
				auto& point = r.point[c->compute ? 1 : 0];
				for (uint32_t i = 0; i < c->count; ++i) {
					point.sets[c->firstSet + i] = c->sets[i];
					point.dynamic[c->firstSet + i] = c->dynamic[i];
				}
				point.bindsDirty = true;
			}
			else if (const auto* c = std::get_if<d11::CmdPush>(&command)) {
				std::memcpy(r.push.data(), list.pushData.data() + c->offset, c->size);
				r.point[0].pushDirty = true;
				r.point[1].pushDirty = true;
			}
			else if (const auto* c = std::get_if<d11::CmdBindPipeline>(&command)) {
				const auto* pipeline = live(pipelines, c->pipeline.id);
				if (!pipeline) {
					continue;
				}
				auto& point = r.point[pipeline->compute ? 1 : 0];
				if (point.pipeline != c->pipeline.id) {
					point.pipeline = c->pipeline.id;
					point.bindsDirty = true;
					point.pushDirty = true;
					if (!pipeline->compute) {
						r.stateDirty = true;
						r.vertexDirty = true;
						r.baseVertex = INT_MIN;
					}
				}
			}
			else if (const auto* c = std::get_if<d11::CmdBindVertex>(&command)) {
				r.vertex[c->slot] = { c->buffer, c->offset };
				r.vertexDirty = true;
			}
			else if (const auto* c = std::get_if<d11::CmdBindIndex>(&command)) {
				r.index = c->buffer;
				r.indexType = c->type;
				r.indexOffset = c->offset;
				r.vertexDirty = true;
			}
			else if (const auto* c = std::get_if<d11::CmdBeginPass>(&command)) {
				execBeginPass(*c);
			}
			else if (std::get_if<d11::CmdEndPass>(&command)) {
				endPass();
			}
			else if (const auto* c = std::get_if<d11::CmdDrawIndirect>(&command)) {
				execDrawIndirect(*c);
			}
			else if (const auto* c = std::get_if<d11::CmdDispatch>(&command)) {
				execDispatch(*c);
			}
			else if (const auto* c = std::get_if<d11::CmdBlit>(&command)) {
				execBlit(*c);
			}
			else if (const auto* c = std::get_if<d11::CmdScissor>(&command)) {
				// Top-left as the caller gives it, the target's rows from the bottom: turned over as the other backends do.
				const int fbW = r.passWidth > 0 ? r.passWidth : 1;
				const int fbH = r.passHeight > 0 ? r.passHeight : 1;
				int x0 = c->x;
				int y0 = fbH - c->y - static_cast<int>(c->height);
				int x1 = x0 + static_cast<int>(c->width);
				int y1 = y0 + static_cast<int>(c->height);
				x0 = (std::max)(0, x0);
				y0 = (std::max)(0, y0);
				x1 = (std::min)(fbW, x1);
				y1 = (std::min)(fbH, y1);
				r.scissor = x1 > x0 && y1 > y0 ? D3D11_RECT{ x0, y0, x1, y1 } : D3D11_RECT{ 0, 0, 0, 0 };
				ctx->RSSetScissorRects(1, &r.scissor);
			}
			else if (const auto* c = std::get_if<d11::CmdDepthBias>(&command)) {
				r.bias[0] = c->constant;
				r.bias[1] = c->slope;
				r.bias[2] = c->clamp;
				r.stateDirty = true;
			}
			else if (const auto* c = std::get_if<d11::CmdCopyBuffer>(&command)) {
				auto* source = live(buffers, c->src.id);
				auto* destination = live(buffers, c->dst.id);
				if (!source || !destination) {
					continue;
				}
				ID3D11Buffer* from = primary(*source);
				ID3D11Buffer* to = primary(*destination);
				const D3D11_BOX box{ static_cast<UINT>(c->srcOffset), 0, 0, static_cast<UINT>(c->srcOffset + c->size), 1, 1 };
				if (from == to) {
					// One buffer to itself: through a copy of its own.
					D3D11_BUFFER_DESC bd{};
					bd.ByteWidth = static_cast<UINT>(d11::roundUp(c->size, 16));
					bd.Usage = D3D11_USAGE_DEFAULT;
					ComPtr<ID3D11Buffer> between;
					if (FAILED(device->CreateBuffer(&bd, nullptr, &between))) {
						continue;
					}
					ctx->CopySubresourceRegion(between.Get(), 0, 0, 0, 0, from, 0, &box);
					const D3D11_BOX all{ 0, 0, 0, static_cast<UINT>(c->size), 1, 1 };
					ctx->CopySubresourceRegion(to, 0, static_cast<UINT>(c->dstOffset), 0, 0, between.Get(), 0, &all);
				}
				else {
					ctx->CopySubresourceRegion(to, 0, static_cast<UINT>(c->dstOffset), 0, 0, from, 0, &box);
				}
				gpuWrote(c->dst.id);
			}
			else if (const auto* c = std::get_if<d11::CmdRegion>(&command)) {
				if (annotation) {
					if (c->begin) {
						annotation->BeginEvent(c->name.c_str());
					}
					else {
						annotation->EndEvent();
					}
				}
			}
			else if (const auto* c = std::get_if<d11::CmdMark>(&command)) {
				markGpu(c->label, c->endsPass);
			}
		}
		endPass();
	}

	void D3D11RHI::submit(const CommandListHandle handle) {
		std::lock_guard lock(m->mutex);
		auto* list = live(m->lists, handle.id);
		if (!list || !m->device) {
			return;
		}
		list->recording = false;
		m->beginFrameTiming();
		m->uploadTransient();
		m->replay(*list);
		m->resetTransient();
		// What the CPU reads, copied out now that the GPU has its writes queued.
		for (const uint32_t id : std::exchange(m->stageAfter, {})) {
			auto* buffer = live(m->buffers, id);
			if (!buffer || !buffer->buffer) {
				continue;
			}
			if (!buffer->staging) {
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = static_cast<UINT>(buffer->bytes);
				bd.Usage = D3D11_USAGE_STAGING;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (FAILED(m->device->CreateBuffer(&bd, nullptr, &buffer->staging))) {
					continue;
				}
			}
			m->ctx->CopyResource(buffer->staging.Get(), buffer->buffer.Get());
			buffer->stagingStale = false;
		}
		list->commands.clear();
		list->pushData.clear();
		m->spareCommands.swap(list->commands);
		D3DCommon::recycle(m->lists, m->freeLists, handle.id);
		if (m->openLists > 0) {
			--m->openLists;
		}
		if (m->openLists == 0) {
			for (const auto id : std::exchange(m->pendingBufferDestroys, {})) {
				m->destroyBufferNow(id);
			}
			for (const auto id : std::exchange(m->pendingTextureDestroys, {})) {
				m->destroyTextureNow(id);
			}
		}
		m->drainMessages();
	}
}
#endif

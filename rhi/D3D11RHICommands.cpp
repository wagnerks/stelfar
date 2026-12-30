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
		// Direct3D's SV_VertexID counts from neither a draw's first vertex nor an indexed draw's base vertex, where Vulkan's
		// gl_VertexIndex counts from both: SPIRV-Cross adds SPIRV_Cross_BaseVertex, the one or the other a draw gives
		// (RhiDrawTests' AVertexNumberCountsFromTheDrawsFirstVertex). With the first vertex taken as counted in it, the
		// second part of the scene's lists of voxels and impostors (scene_args.cs) read the first part's entries and those
		// past them, left from frames before: far trees' shadows where none stood.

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
	}

	// ---- Shader modules ----

	ShaderModuleHandle D3D11RHI::createShaderModule(const ShaderModuleDesc& desc) {
		if (desc.stage == ShaderStage::Geometry || desc.stage == ShaderStage::TessControl || desc.stage == ShaderStage::TessEval) {
			RhiLog::warning("D3D11RHI: %s: no %s shaders on Direct3D here; the engine draws without", desc.name.c_str(), stageName(desc.stage));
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
			RhiLog::fatal("D3D11RHI: shader %s did not compile", desc.name.c_str());
			return {};
		}
		d11::ShaderModule module;
		module.desc = { desc.stage, desc.name, {} };
		module.text = shaderTextKey(desc.source);
		module.reflection = D3DShader::reflect(code);
		if (!module.reflection.ok) {
			RhiLog::error("D3D11RHI: cannot read the bindings of %s: %s", desc.name.c_str(), module.reflection.error.c_str());
			return {};
		}
		module.spirv = std::move(code);
		ShaderModuleHandle handle;
		handle.id = m->modules.store(std::move(module));
		return handle;
	}

	void D3D11RHI::destroyShaderModule(const ShaderModuleHandle handle) {
		m->onDevice([impl = m.get(), id = handle.id] { impl->modules.recycle(id); });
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
			// Both, as on the other backends: one that did not compile has no module, and nothing is drawn without it.
			if (!stages[0] || !stages[1]) {
				RhiLog::error("D3D11RHI: a graphics pipeline without its vertex or fragment shader");
				return false;
			}
			stageCount = 2;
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
				// The API's limit, not the backend's: shader model 5.0 has no array of constant buffers (ConstantBuffer<T>[]
				// is 5.1, Direct3D 12's), and FXC refused one with an error that named no binding.
				if (res.kind == D3DShader::ResourceKind::UniformBuffer && res.count > 1) {
					RhiLog::error("D3D11RHI: %s reads an array of %u uniform blocks at set %u binding %u: Direct3D 11's shader model 5.0 "
						"has none (5.1, Direct3D 12's, has); a block a binding, or a storage buffer", stages[s]->desc.name.c_str(), res.count,
						res.set, res.binding);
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
		const auto* pass = p.compute ? nullptr : rec.pass(p.desc.renderPass);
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
		// By the rule every backend keeps (depthRule): a depth written with no test is a test that always passes.
		const DepthRule depth = depthRule(desc.depthStencilState);
		ds.DepthEnable = depth.test ? TRUE : FALSE;
		ds.DepthWriteMask = depth.write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
		ds.DepthFunc = static_cast<D3D11_COMPARISON_FUNC>(D3DCommon::compareFunc(depth.compare));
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
		if (!m->device) {
			return {};
		}
		d11::Pipeline pipeline;
		pipeline.desc = desc;
		std::shared_lock shaders(m->shaders);
		if (!m->buildPipeline(pipeline)) {
			return {};
		}
		PipelineHandle handle;
		handle.id = m->pipelines.store(std::move(pipeline));
		return handle;
	}

	PipelineHandle D3D11RHI::createComputePipeline(const ComputePipelineDesc& desc) {
		if (!m->device) {
			return {};
		}
		d11::Pipeline pipeline;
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

	void D3D11RHI::destroyGraphicsPipeline(const PipelineHandle pipeline) {
		m->onDevice([impl = m.get(), id = pipeline.id] { impl->pipelines.recycle(id); });
	}

	size_t D3D11RHI::reloadShaders() {
		const RhiHost* h = host();
		if (!h || !m->device) {
			return 0;
		}
		m->mailbox.drain();
		std::unique_lock shaders(m->shaders);
		std::vector<uint32_t> remade;
		m->modules.forEachLive([&](const uint32_t id, d11::ShaderModule& module) {
			if (module.desc.name.empty()) {
				return;
			}
			auto source = h->loadShaderSource(module.desc.name);
			if (source.empty() || shaderTextKey(source) == module.text) {
				return;
			}
			auto code = compileSpirv(module.desc.stage, module.desc.name, source, m->cacheDir);
			if (code.empty()) {
				RhiLog::error("D3D11RHI: %s does not compile; the old one stays", module.desc.name.c_str());
				return;
			}
			auto reflection = D3DShader::reflect(code);
			if (!reflection.ok) {
				RhiLog::error("D3D11RHI: cannot read the bindings of %s; the old one stays", module.desc.name.c_str());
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
		m->pipelines.forEachLive([&](uint32_t, d11::Pipeline& pipeline) {
			const bool affected = pipeline.compute ? uses(pipeline.computeDesc.compute)
				: uses(pipeline.desc.shaders.vertex) || uses(pipeline.desc.shaders.fragment);
			if (!affected) {
				return;
			}
			d11::Pipeline rebuilt = pipeline;
			if (m->buildPipeline(rebuilt)) {
				pipeline = std::move(rebuilt);
			}
		});
		m->r.point[0].pipeline = UINT32_MAX;
		m->r.point[1].pipeline = UINT32_MAX;
		return remade.size();
	}

	// ---- Recording ----

	CommandListHandle D3D11RHI::beginCommandList(const CommandListType type) {
		m->mailbox.drain();
		return m->rec.begin(type);
	}

	void D3D11RHI::endCommandList(const CommandListHandle cmd) {
		m->rec.end(cmd);
	}

	void D3D11RHI::cmdBeginRenderPass(const CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) {
		m->rec.beginPass(cmd, beginInfo);
	}

	void D3D11RHI::cmdEndRenderPass(const CommandListHandle cmd) {
		m->rec.endPass(cmd);
	}

	void D3D11RHI::cmdBindPipeline(const CommandListHandle cmd, const PipelineHandle pipeline) {
		if (!m->rec.recording(cmd)) {
			return;
		}
		m->rec.bindPipeline(cmd, pipeline);
		if (const auto* bound = live(m->pipelines, pipeline.id)) {
			pipelineBound(cmd, bound->label);
		}
	}

	void D3D11RHI::cmdBindVertexBuffer(const CommandListHandle cmd, const uint32_t slot, const BufferHandle handle, const uint32_t offset) {
		m->rec.bindVertexBuffer(cmd, slot, handle, offset);
	}

	void D3D11RHI::cmdBindIndexBuffer(const CommandListHandle cmd, const BufferHandle handle, const IndexType type, const uint32_t offset) {
		m->rec.bindIndexBuffer(cmd, handle, type, offset);
	}

	void D3D11RHI::cmdBindDescriptorSets(const CommandListHandle cmd, const PipelineHandle layout, const uint32_t firstSet,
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
			RhiLog::error("D3D11RHI: cmdBindDescriptorSets with no pipeline to take the layout of; nothing bound");
			return;
		}
		m->rec.bindSets(cmd, pipeline->compute, firstSet, sets, setCount, dynamicOffsets, dynamicOffsetCount);
	}

	void D3D11RHI::cmdPushConstants(const CommandListHandle cmd, PipelineHandle, ShaderStage, const void* data, const uint32_t size) {
		m->rec.push(cmd, data, size);
	}

	void D3D11RHI::cmdDraw(const CommandListHandle cmd, const uint32_t vertexCount, const uint32_t instanceCount, const uint32_t firstVertex,
		const uint32_t firstInstance)
	{
		m->rec.draw(cmd, vertexCount, instanceCount, firstVertex, firstInstance);
	}

	void D3D11RHI::cmdDrawIndexed(const CommandListHandle cmd, const uint32_t indexCount, const uint32_t instanceCount, const uint32_t firstIndex,
		const int32_t vertexOffset, const uint32_t firstInstance)
	{
		m->rec.drawIndexed(cmd, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
	}

	void D3D11RHI::cmdDrawIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride)
	{
		d11::CmdDrawIndirect draw;
		draw.buffer = buffer;
		draw.offset = offset;
		draw.drawCount = drawCount;
		draw.stride = stride ? stride : 16u;
		m->rec.drawIndirect(cmd, draw);
	}

	void D3D11RHI::cmdDrawIndexedIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride)
	{
		d11::CmdDrawIndirect draw;
		draw.buffer = buffer;
		draw.offset = offset;
		draw.drawCount = drawCount;
		draw.stride = stride ? stride : 20u;
		draw.indexed = true;
		m->rec.drawIndirect(cmd, draw);
	}

	void D3D11RHI::cmdDrawIndexedIndirectCount(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset,
		const BufferHandle countBuffer, const size_t countOffset, const uint32_t maxDrawCount, const uint32_t stride)
	{
		d11::CmdDrawIndirect draw;
		draw.buffer = buffer;
		draw.offset = offset;
		draw.drawCount = maxDrawCount;
		draw.stride = stride ? stride : 20u;
		draw.indexed = true;
		draw.countBuffer = countBuffer;
		draw.countOffset = countOffset;
		m->rec.drawIndirect(cmd, draw);
	}

	void D3D11RHI::cmdDispatch(const CommandListHandle cmd, const uint32_t groupCountX, const uint32_t groupCountY, const uint32_t groupCountZ) {
		m->rec.dispatch(cmd, groupCountX, groupCountY, groupCountZ);
	}

	void D3D11RHI::cmdDispatchIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset) {
		m->rec.dispatchIndirect(cmd, buffer, offset);
	}

	void D3D11RHI::cmdBlit(const CommandListHandle cmd, const FramebufferHandle src, const FramebufferHandle dst, const BlitMask mask,
		const BlitFilter filter)
	{
		m->rec.blit(cmd, src, dst, mask, filter);
	}

	void D3D11RHI::cmdSetScissor(const CommandListHandle cmd, const int32_t x, const int32_t y, const uint32_t width, const uint32_t height) {
		m->rec.scissor(cmd, x, y, width, height);
	}

	void D3D11RHI::cmdSetDepthBias(const CommandListHandle cmd, const float constant, const float slope, const float clamp) {
		m->rec.depthBias(cmd, constant, slope, clamp);
	}

	void D3D11RHI::cmdPipelineBarrier(CommandListHandle, const PipelineBarrier&) {
		// Direct3D 11 orders every read after the writes before it.
	}

	void D3D11RHI::cmdUpdateBuffer(const CommandListHandle cmd, const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		if (!m->rec.recording(cmd)) {
			return;
		}
		// At the call, ahead of every command of the list, which runs at its submit.
		m->mailbox.drain();
		if (auto* buffer = live(m->buffers, handle.id)) {
			m->writeBuffer(*buffer, offset, size, data);
		}
	}

	void D3D11RHI::cmdCopyBuffer(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst, const size_t srcOffset,
		const size_t dstOffset, const size_t size)
	{
		if (!m->rec.recording(cmd) || size == 0) {
			return;
		}
		const auto* source = live(m->buffers, src.id);
		const auto* destination = live(m->buffers, dst.id);
		if (!source || !destination || srcOffset + size > source->desc.size || dstOffset + size > destination->desc.size) {
			RhiLog::error("D3D11RHI: cmdCopyBuffer out of range src=%zu dst=%zu size=%zu", srcOffset, dstOffset, size);
			return;
		}
		m->rec.copyBuffer(cmd, { src, dst, srcOffset, dstOffset, size });
	}

	void D3D11RHI::cmdCopyTexture(const CommandListHandle cmd, const TextureHandle src, const TextureHandle dst, const TextureCopy* copies,
		const size_t count)
	{
		const auto* source = live(m->textures, src.id);
		const auto* destination = live(m->textures, dst.id);
		if (source && destination) {
			m->rec.copyTexture(cmd, src, source->desc, dst, destination->desc, copies, count);
		}
	}

	void D3D11RHI::cmdBeginRegion(const CommandListHandle cmd, const char* name) {
		m->rec.region(cmd, name);
	}

	void D3D11RHI::cmdEndRegion(const CommandListHandle cmd) {
		m->rec.endRegion(cmd);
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
		discardAttachments(true);
		ctx->OMSetRenderTargets(0, nullptr, nullptr);
		if (r.graphicsUavs > 0) {
			static ID3D11UnorderedAccessView* const noUavs[d11::kUavs] = {};
			ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, d11::kGraphicsUavBase, r.graphicsUavs, noUavs, nullptr);
			r.graphicsUavs = 0;
		}
		r.inPass = false;
		r.point[0].bindsDirty = true;
	}


	bool D3D11RHI::Impl::drawReady(const char* command) {
		if (!bound(false)) {
			RhiLog::error("D3D11RHI: %s with no live graphics pipeline bound, dropped", command);
			return false;
		}
		if (!r.inPass) {
			RhiLog::error("D3D11RHI: %s outside a render pass, dropped", command);
			return false;
		}
		return true;
	}

	bool D3D11RHI::Impl::indexedIndirectAllowed(const char* command) const {
		if (r.indexOffset == 0) {
			return true;
		}
		RhiLog::error("D3D11RHI: %s with the index buffer bound at offset %u, dropped: an indexed indirect draw takes indices from "
			"the buffer's start on every backend (cmdBindIndexBuffer)", command, r.indexOffset);
		return false;
	}

	void D3D11RHI::Impl::discardAttachments(const bool atEnd) {
		const auto* pass = rec.pass(r.passRenderPass);
		auto* fb = live(framebuffers, r.passFramebuffer);
		if (!pass || !fb) {
			return;
		}
		const UINT rects = r.passWhole ? 0u : 1u;
		const D3D11_RECT* area = r.passWhole ? nullptr : &r.passArea;
		for (uint32_t i = 0; i < pass->desc.colorAttachmentCount && i < fb->rtvs.size(); ++i) {
			const auto& attachment = pass->desc.colorAttachments[i];
			const bool dontCare = atEnd ? attachment.storeOp == AttachmentStoreOp::DontCare : attachment.loadOp == AttachmentLoadOp::DontCare;
			if (dontCare && fb->rtvs[i]) {
				ctx->DiscardView1(fb->rtvs[i].Get(), area, rects);
			}
		}
		if (pass->desc.hasDepthStencil && fb->dsv) {
			const auto& attachment = pass->desc.depthAttachment;
			const bool dontCare = atEnd ? attachment.storeOp == AttachmentStoreOp::DontCare : attachment.loadOp == AttachmentLoadOp::DontCare;
			// A depth view is let go of whole or not at all.
			if (dontCare && r.passWhole) {
				ctx->DiscardView(fb->dsv.Get());
			}
		}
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

		storageClaims.clear();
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
					// Placed once every binding is known: one buffer may fill several.
					if (bind.stages[0].uav || bind.stages[1].uav) {
						storageClaims.push_back({ buffer, offset, range, &uavs[bind.uav + e], nullptr });
						gpuWrote(info.buffer.id);
					}
					for (uint32_t s = 0; s < 2; ++s) {
						if (bind.stages[s].used && !bind.stages[s].uav) {
							storageClaims.push_back({ buffer, offset, range, nullptr, &stages[s].srv[bind.stages[s].srv + e] });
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

		// The storage buffers: the first writable binding of a buffer gets it, any other binding of it a stand-in.
		const uint32_t at = compute ? 1 : 0;
		standInsBound[at] = 0;
		const auto writtenBefore = [&](const size_t claim) {
			for (size_t i = 0; i < claim; ++i) {
				if (storageClaims[i].uav && storageClaims[i].buffer == storageClaims[claim].buffer) {
					return true;
				}
			}
			return false;
		};
		const auto written = [&](const d11::Buffer* buffer) {
			for (const auto& claim : storageClaims) {
				if (claim.uav && claim.buffer == buffer) {
					return true;
				}
			}
			return false;
		};
		for (size_t i = 0; i < storageClaims.size(); ++i) {
			const auto& claim = storageClaims[i];
			if (claim.uav) {
				if (!writtenBefore(i)) {
					*claim.uav = bufferUav(*claim.buffer, claim.offset, claim.range);
				}
				else if (auto* standing = standIn(compute, claim, true)) {
					*claim.uav = bufferUav(*standing, 0, claim.range);
				}
			}
		}
		for (const auto& claim : storageClaims) {
			if (claim.srv) {
				if (!written(claim.buffer)) {
					*claim.srv = bufferSrv(*claim.buffer, claim.offset, claim.range);
				}
				else if (auto* standing = standIn(compute, claim, false)) {
					*claim.srv = bufferSrv(*standing, 0, claim.range);
				}
			}
		}

		// A sampler a stage's shader takes that no image of its sets gave: the linear one, as the variant of shared samplers
		// was chosen with there (shareSamplers' stateOf), not left empty for Direct3D's default.
		for (uint32_t s = 0; s < 2; ++s) {
			for (uint32_t i = 0; i < p->samplerCount[s] && i < d11::kSamplers; ++i) {
				if (!stages[s].sampler[i]) {
					stages[s].sampler[i] = linearSampler.Get();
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

	d11::Buffer* D3D11RHI::Impl::standIn(const bool compute, const StorageClaim& claim, const bool writable) {
		const auto& source = *claim.buffer;
		if (!source.buffer || claim.offset % 4 != 0 || claim.offset >= source.bytes) {
			return nullptr;
		}
		const size_t bytes = (std::min)(d11::roundUp(claim.range, 4), source.bytes - claim.offset);
		const uint32_t at = compute ? 1 : 0;
		auto& pool = standIns[at];
		if (standInsBound[at] == pool.size()) {
			pool.emplace_back();
		}
		auto& standing = pool[standInsBound[at]];
		if (standing.bytes < bytes) {
			size_t capacity = 256;
			while (capacity < bytes) {
				capacity *= 2;
			}
			BufferDesc desc;
			desc.size = capacity;
			desc.usage = BufferUsage::Storage;
			desc.debugName = "D3D11 stand-in";
			standing = {};
			if (!makeBuffer(desc, nullptr, standing)) {
				return nullptr;
			}
		}
		++standInsBound[at];
		const D3D11_BOX box{ static_cast<UINT>(claim.offset), 0, 0, static_cast<UINT>(claim.offset + bytes), 1, 1 };
		ctx->CopySubresourceRegion(standing.buffer.Get(), 0, 0, 0, 0, source.buffer.Get(), 0, &box);
		if (writable) {
			copyBack[at].push_back({ source.buffer, static_cast<UINT>(claim.offset), standing.buffer, static_cast<UINT>(bytes) });
		}
		return &standing;
	}

	// After a draw or a dispatch that had stand-ins: what was written through them put back, and the bindings placed afresh
	// before the next (the stand-ins copied from their buffers again then).
	void D3D11RHI::Impl::settleStandIns(const bool compute) {
		const uint32_t at = compute ? 1 : 0;
		if (standInsBound[at] == 0) {
			return;
		}
		for (const auto& back : copyBack[at]) {
			const D3D11_BOX box{ 0, 0, 0, back.bytes, 1, 1 };
			ctx->CopySubresourceRegion(back.to.Get(), 0, back.at, 0, 0, back.from.Get(), 0, &box);
		}
		copyBack[at].clear();
		standInsBound[at] = 0;
		r.point[at].bindsDirty = true;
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
		const auto* pass = rec.pass(cmd.info.renderPass);
		auto* fb = live(framebuffers, cmd.info.framebuffer.id);
		if (!pass || !fb) {
			// The window is never a pass's target: a pass draws into a framebuffer made for it, blitted to the window.
			RhiLog::error("D3D11RHI: cmdBeginRenderPass: %s is not live; refused", !pass ? "the render pass" : "the framebuffer");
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

		// The area every backend gives the pass (passViewport, passArea): a width or height of 0 reaches the framebuffer's
		// edge; the clears cover, and the draws are cut to, what of it lies inside the framebuffer.
		const RhiRect view = passViewport(cmd.info, fb->desc.width, fb->desc.height);
		const RhiRect inside = passArea(cmd.info, fb->desc.width, fb->desc.height);
		const int width = view.width;
		const int height = view.height;
		const bool whole = inside.x == 0 && inside.y == 0 && inside.width >= static_cast<int>(fb->desc.width)
			&& inside.height >= static_cast<int>(fb->desc.height);
		const D3D11_RECT area{ inside.x, inside.y, inside.x + inside.width, inside.y + inside.height };
		for (uint32_t i = 0; i < count && i < pass->desc.colorAttachmentCount; ++i) {
			if (pass->desc.colorAttachments[i].loadOp != AttachmentLoadOp::Clear) {
				continue;
			}
			const RhiVec4 c = i < cmd.overrideColorCount ? cmd.clearColors[i] : pass->desc.colorAttachments[i].clearColor;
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
			const bool withStencil = pass->desc.depthAttachment.hasStencil;
			if (whole) {
				ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | (withStencil ? D3D11_CLEAR_STENCIL : 0u), depth, stencil);
			}
			else {
				clearDepthArea(dsv, area, depth, stencil, withStencil);
			}
		}
		const D3D11_VIEWPORT viewport{ static_cast<float>(view.x), static_cast<float>(view.y), static_cast<float>(width),
			static_cast<float>(height), 0.f, 1.f };
		ctx->RSSetViewports(1, &viewport);
		r.scissor = area;
		r.passX = view.x;
		r.passY = view.y;
		r.passWidth = width;
		r.passHeight = height;
		r.passFramebuffer = cmd.info.framebuffer.id;
		r.passRenderPass = cmd.info.renderPass;
		r.passArea = area;
		r.passWhole = whole;
		r.inPass = true;
		r.stateDirty = true;
		discardAttachments(false);
	}

	void D3D11RHI::Impl::execBlit(const d11::CmdBlit& cmd) {
		// By the rule every backend keeps: a framebuffer that is not live refused aloud; no destination, the source shown in
		// the window at present; a copy between framebuffers outside any pass.
		auto* src = live(framebuffers, cmd.src.id);
		auto* dst = cmd.dst ? live(framebuffers, cmd.dst.id) : nullptr;
		if (!src || (cmd.dst && !dst)) {
			RhiLog::error("D3D11RHI: cmdBlit: the %s framebuffer is not live; refused", !src ? "source" : "destination");
			return;
		}
		if (!dst) {
			if ((cmd.mask & BlitMask::Color) && !src->desc.colorAttachments.empty()) {
				rhi.m_presentSource = src->desc.colorAttachments[0].texture;
			}
			return;
		}
		if (r.inPass) {
			RhiLog::error("D3D11RHI: cmdBlit inside a render pass; refused");
			return;
		}
		unbindResources(true, true);
		const auto subresourceOf = [](const d11::Texture& texture, const FramebufferAttachmentDesc& attachment) {
			const uint32_t layer = attachment.layer == UINT32_MAX ? 0u : attachment.layer;
			return texture.desc.dimension == TextureDimension::Tex3D ? attachment.mipLevel : D3D11CalcSubresource(attachment.mipLevel, layer, texture.levels);
		};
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
			const UINT srcSub = subresourceOf(*s, from);
			const UINT dstSub = subresourceOf(*d, to);
			if (kind == BlitKind::Resolve) {
				ctx->ResolveSubresource(d->resource.Get(), dstSub, s->resource.Get(), srcSub, s->info.view);
				return;
			}
			// A depth is copied only as a whole subresource; part of a level is drawn, as a scaled one.
			const bool wholeLevel = (std::max)(1u, s->desc.width >> from.mipLevel) == srcW && (std::max)(1u, s->desc.height >> from.mipLevel) == srcH
				&& (std::max)(1u, d->desc.width >> to.mipLevel) == dstW && (std::max)(1u, d->desc.height >> to.mipLevel) == dstH;
			if (kind == BlitKind::Copy && (wholeLevel || !depth)) {
				if (depth || s->desc.sampleCount > 1) {
					ctx->CopySubresourceRegion(d->resource.Get(), dstSub, 0, 0, 0, s->resource.Get(), srcSub, nullptr);
				}
				else {
					const UINT z = s->desc.dimension == TextureDimension::Tex3D && from.layer != UINT32_MAX ? from.layer : 0u;
					const UINT dz = d->desc.dimension == TextureDimension::Tex3D && to.layer != UINT32_MAX ? to.layer : 0u;
					const D3D11_BOX box{ 0, 0, z, srcW, srcH, z + 1 };
					ctx->CopySubresourceRegion(d->resource.Get(), dstSub, 0, 0, dz, s->resource.Get(), srcSub, &box);
				}
				return;
			}
			if (s->desc.dimension != TextureDimension::Tex2D || s->desc.sampleCount > 1) {
				RhiLog::error("D3D11RHI: part of a depth level is copied from a plain 2D texture only");
				return;
			}
			// The source's own level sampled over the whole target.
			D3D11_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = s->info.view;
			view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			view.Texture2D.MostDetailedMip = from.mipLevel;
			view.Texture2D.MipLevels = 1;
			d11::ComPtr<ID3D11ShaderResourceView> level;
			if (FAILED(device->CreateShaderResourceView(s->resource.Get(), &view, &level))) {
				RhiLog::error("D3D11RHI: a blit's source level cannot be viewed");
				return;
			}
			if (depth) {
				ctx->OMSetRenderTargets(0, nullptr, dst->dsv.Get());
				ctx->OMSetDepthStencilState(depthWriteAlways.Get(), 0);
				drawFullscreen(level.Get(), blitDepthPs.Get(), false, false, dstW, dstH);
			}
			else {
				ID3D11RenderTargetView* rtv = index < dst->rtvs.size() ? dst->rtvs[index].Get() : nullptr;
				ctx->OMSetRenderTargets(1, &rtv, nullptr);
				ctx->OMSetDepthStencilState(noDepth.Get(), 0);
				drawFullscreen(level.Get(), blitPs.Get(), false, cmd.filter == BlitFilter::Linear, dstW, dstH);
			}
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
		};
		if (cmd.mask & BlitMask::Color) {
			const size_t count = (std::min)(src->desc.colorAttachments.size(), dst->desc.colorAttachments.size());
			for (size_t i = 0; i < count; ++i) {
				blitOne(src->desc.colorAttachments[i], dst->desc.colorAttachments[i], false, i);
			}
		}
		if (((cmd.mask & BlitMask::Depth) || (cmd.mask & BlitMask::Stencil)) && src->desc.depthStencilAttachment && dst->desc.depthStencilAttachment
			&& dst->dsv) {
			blitOne(*src->desc.depthStencilAttachment, *dst->desc.depthStencilAttachment, true, 0);
		}
		r.stateDirty = true;
	}

	void D3D11RHI::Impl::execDrawIndirect(const d11::CmdDrawIndirect& cmd) {
		const char* name = !cmd.indexed ? "cmdDrawIndirect" : cmd.countBuffer ? "cmdDrawIndexedIndirectCount" : "cmdDrawIndexedIndirect";
		if (!drawReady(name) || (cmd.indexed && !indexedIndirectAllowed(name))) {
			return;
		}
		auto* p = bound(false);
		auto* args = live(buffers, cmd.buffer.id);
		if (!p || !args || !args->buffer) {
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
			settleStandIns(false);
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
			cmd.indexed ? 1u : 0u, counted ? 1u : 0u, 0u, 0u };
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
		settleStandIns(false);
		r.baseVertex = INT_MIN;
	}

	void D3D11RHI::Impl::execDispatch(const d11::CmdDispatch& cmd) {
		auto* p = bound(true);
		if (!p || !p->cs) {
			RhiLog::error("D3D11RHI: cmdDispatch with no live compute pipeline bound, dropped");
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
		auto* args = cmd.indirect ? live(buffers, cmd.indirect.id) : nullptr;
		if (cmd.indirect && (!args || !args->buffer)) {
			return;
		}
		if (args && p->usesWorkgroups) {
			RhiLog::error("D3D11RHI: cmdDispatchIndirect of a shader that reads gl_NumWorkGroups, dropped");
			return;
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
		if (args) {
			ctx->DispatchIndirect(args->buffer.Get(), static_cast<UINT>(cmd.offset));
		}
		else {
			ctx->Dispatch(cmd.x, cmd.y, cmd.z);
		}
		settleStandIns(true);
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
				if (!drawReady("cmdDraw")) {
					continue;
				}
				applyGraphicsState();
				applyBinds(false);
				applyPush(false);
				applyVertexBuffers();
				applyVertexInfo(static_cast<int32_t>(c->firstVertex), c->firstInstance);
				ctx->DrawInstanced(c->vertexCount, c->instanceCount, c->firstVertex, c->firstInstance);
				settleStandIns(false);
			}
			else if (const auto* c = std::get_if<d11::CmdDrawIndexed>(&command)) {
				if (!drawReady("cmdDrawIndexed")) {
					continue;
				}
				applyGraphicsState();
				applyBinds(false);
				applyPush(false);
				applyVertexBuffers();
				applyVertexInfo(c->vertexOffset, c->firstInstance);
				ctx->DrawIndexedInstanced(c->indexCount, c->instanceCount, c->firstIndex, c->vertexOffset, c->firstInstance);
				settleStandIns(false);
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
					// Never the pipeline bound before it, at either point.
					RhiLog::error("D3D11RHI: cmdBindPipeline: the pipeline is not live; what is drawn or dispatched after it is dropped");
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
					// One buffer to itself: through a buffer of the backend's own, kept and made larger as a copy asks.
					if (!copyBetween || copyBetweenSize < c->size) {
						D3D11_BUFFER_DESC bd{};
						bd.ByteWidth = static_cast<UINT>(d11::roundUp((std::max)(c->size, copyBetweenSize * 2), 16));
						bd.Usage = D3D11_USAGE_DEFAULT;
						copyBetween.Reset();
						copyBetweenSize = 0;
						if (FAILED(device->CreateBuffer(&bd, nullptr, &copyBetween))) {
							continue;
						}
						copyBetweenSize = bd.ByteWidth;
					}
					ctx->CopySubresourceRegion(copyBetween.Get(), 0, 0, 0, 0, from, 0, &box);
					const D3D11_BOX all{ 0, 0, 0, static_cast<UINT>(c->size), 1, 1 };
					ctx->CopySubresourceRegion(to, 0, static_cast<UINT>(c->dstOffset), 0, 0, copyBetween.Get(), 0, &all);
				}
				else {
					ctx->CopySubresourceRegion(to, 0, static_cast<UINT>(c->dstOffset), 0, 0, from, 0, &box);
				}
				gpuWrote(c->dst.id);
			}
			else if (const auto* c = std::get_if<d11::CmdCopyTexture>(&command)) {
				auto* source = live(textures, c->src.id);
				auto* destination = live(textures, c->dst.id);
				if (!source || !destination) {
					continue;
				}
				unbindResources(true, true);
				for (const auto& copy : c->copies) {
					const D3D11_BOX box{ copy.srcX, copy.srcY, 0, copy.srcX + copy.width, copy.srcY + copy.height, 1 };
					ctx->CopySubresourceRegion(destination->resource.Get(), D3D11CalcSubresource(copy.dstLevel, copy.dstLayer, destination->levels),
						copy.dstX, copy.dstY, 0, source->resource.Get(), D3D11CalcSubresource(copy.srcLevel, copy.srcLayer, source->levels), &box);
				}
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
		m->mailbox.drain();
		auto* list = m->rec.list(handle);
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
		if (m->rec.finish(handle)) {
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

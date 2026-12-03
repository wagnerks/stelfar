#pragma once
#ifdef _WIN32
// The Direct3D 11 backend's own state, shared by its source files and nothing else.

#include <array>
#include <climits>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "rhi/D3D11RHI.h"
#include "rhi/D3DCommon.h"
#include "rhi/D3DShaderCompiler.h"
#include "rhi/RhiLog.h"

namespace SFE::Render::D3D11Detail {
	using Microsoft::WRL::ComPtr;

	// Registers past the sets' own: the push constants and the draw's base vertex and instance.
	inline constexpr uint32_t kPushRegister = 12;
	inline constexpr uint32_t kVertexInfoRegister = 13;
	inline constexpr uint32_t kWorkgroupsRegister = 13; // a compute shader's: its dispatch's group counts
	inline constexpr uint32_t kSetConstantBuffers = 12; // b0..b11 a stage
	inline constexpr uint32_t kConstantSlots = 14;
	inline constexpr uint32_t kSamplers = 16;
	inline constexpr uint32_t kShaderResources = 128;
	// A draw's storage (uav) registers start past the colour targets, which share their slots; a dispatch's at 0.
	inline constexpr uint32_t kGraphicsUavBase = 8;
	inline constexpr uint32_t kUavs = 64;
	inline constexpr uint32_t kMaxSets = 8;
	inline constexpr uint32_t kMaxVertexBuffers = 16;
	inline constexpr size_t kConstantAlign = 256; // a constant buffer's window starts on 16 constants
	inline constexpr uint32_t kPushBytes = 256;
	inline constexpr uint32_t kTimingFrames = 3;
	inline constexpr uint32_t kHiddenFrames = 2;

	inline size_t roundUp(const size_t value, const size_t to) {
		return (value + to - 1) / to * to;
	}

	struct Texture {
		ComPtr<ID3D11Resource> resource;
		ComPtr<ID3D11ShaderResourceView> srv;
		std::vector<ComPtr<ID3D11UnorderedAccessView>> uavs; // a level each (TextureUsage::Storage), made when first bound
		TextureDesc desc{};
		D3DCommon::FormatInfo info{};
		bool grey = false;   // TextureSwizzle::Grey, kept as RGBA8 with the red in every channel
		uint32_t levels = 1;
		uint32_t layers = 1; // array layers or cube faces; a volume's slices are its depth
		uint32_t generation = 0;
		bool live = false;
	};

	struct Buffer {
		ComPtr<ID3D11Buffer> buffer;    // vertex, index, storage, indirect; null for a buffer that is only uniform
		ComPtr<ID3D11Buffer> constants; // bound as a uniform buffer: the buffer itself when it is only that, else a twin
		bool constantsStale = false;    // the GPU wrote `buffer` since the twin was copied from it
		bool stagingStale = true;       // `staging` is not what `buffer` holds
		bool transient = false;         // the frame's transient memory: `buffer` and `constants` both filled at submit
		std::vector<uint8_t> shadow;    // what a map hands out
		ComPtr<ID3D11Buffer> staging;   // a map for reading copies through it
		std::unordered_map<uint64_t, ComPtr<ID3D11ShaderResourceView>> srvs;  // raw views, by (offset, bytes)
		std::unordered_map<uint64_t, ComPtr<ID3D11UnorderedAccessView>> uavs;
		size_t bytes = 0;               // as made: desc.size rounded up
		BufferDesc desc{};
		MapMode mapMode = MapMode::Write;
		bool mapped = false;
		uint32_t generation = 0;
		bool live = false;
	};

	struct Sampler {
		ComPtr<ID3D11SamplerState> state;
		SamplerDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct ShaderModule {
		ShaderModuleDesc desc{};
		std::vector<uint32_t> spirv;
		D3DShader::Reflection reflection;
		uint32_t generation = 0;
		bool live = false;
	};

	struct RenderPass {
		RenderPassDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct Framebuffer {
		FramebufferDesc desc{};
		std::vector<ComPtr<ID3D11RenderTargetView>> rtvs;
		ComPtr<ID3D11DepthStencilView> dsv;
		bool backbuffer = false;
		uint32_t generation = 0;
		bool live = false;
	};

	struct SetLayout {
		DescriptorSetLayoutDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct BindingData {
		uint32_t binding = 0;
		DescriptorType type = DescriptorType::UniformBuffer;
		std::vector<DescriptorBufferInfo> buffers;
		std::vector<DescriptorImageInfo> images;
	};
	using Bindings = std::vector<BindingData>;

	struct DescriptorSet {
		DescriptorSetLayoutDesc layout{};
		// Shared with the binds recorded from it: a bind keeps what it saw, and a later write copies first.
		std::shared_ptr<Bindings> bindings = std::make_shared<Bindings>();
		uint32_t generation = 0;
		bool live = false;
	};

	// One descriptor a pipeline's stages use, and its registers in each: stage 0 the vertex or compute shader, 1 the
	// fragment shader. A storage descriptor written anywhere has one uav register for all.
	struct PipelineBind {
		uint32_t set = 0;
		uint32_t binding = 0;
		D3DShader::ResourceKind kind = D3DShader::ResourceKind::UniformBuffer;
		uint32_t count = 1;
		struct Stage {
			bool used = false;
			bool uav = false; // a storage buffer or image written there: through `uav`, not a register of the stage's
			uint32_t cbv = 0;
			uint32_t srv = 0;
			uint32_t sampler = 0;
			uint32_t samplers = 0; // the sampler registers the compiler gave its texture: none when it is only fetched
		};
		std::array<Stage, 2> stages{};
		uint32_t uav = 0;
	};

	// A stage that samples with more textures than a stage has sampler registers (kSamplers), which Direct3D 11 can't
	// take as it is: compiled at a draw for the sampler states bound then, the textures that share a state sharing its
	// register (Impl::shareSamplers), and kept for each way they fall.
	struct SharedSamplers {
		std::string name;
		std::string hlsl; // as SPIRV-Cross wrote it, its samplers without registers
		struct Sampler {
			size_t bind = 0;         // its texture's, in Pipeline::binds
			std::string name;        // its texture's in the HLSL
			std::string declaration; // its line there
			bool comparison = false;
			uint32_t count = 1;      // an array's elements: a run of registers of its own
		};
		std::vector<Sampler> samplers; // those the stage samples with
		struct Variant {
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11ComputeShader> cs;
			std::vector<uint32_t> registers; // each sampler's first
			uint32_t count = 0;
		};
		std::unordered_map<std::string, Variant> variants; // by the registers the samplers took
	};

	struct Pipeline {
		bool compute = false;
		GraphicsPipelineDesc desc{};
		ComputePipelineDesc computeDesc{};
		ComPtr<ID3D11VertexShader> vs;
		ComPtr<ID3D11PixelShader> ps;
		ComPtr<ID3D11ComputeShader> cs;
		ComPtr<ID3D11InputLayout> inputLayout;
		ComPtr<ID3D11DepthStencilState> depthState;
		ComPtr<ID3D11BlendState> blendState;
		D3D11_RASTERIZER_DESC raster{};
		D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		std::array<uint32_t, kMaxVertexBuffers> strides{};
		uint32_t stencilRef = 0;
		std::vector<PipelineBind> binds;
		std::array<uint32_t, 2> constantCount{}; // registers each stage has from 0, its sets'
		std::array<uint32_t, 2> resourceCount{};
		std::array<uint32_t, 2> samplerCount{};
		uint32_t uavCount = 0;                   // past the base
		uint32_t pushSize = 0;
		bool usesVertexInfo = false;
		bool usesWorkgroups = false; // a compute shader reading gl_NumWorkGroups (b13)
		std::array<std::shared_ptr<SharedSamplers>, 2> shared{}; // a stage's where it samples with more than kSamplers
		const char* label = nullptr;
		uint32_t generation = 0;
		bool live = false;
	};

	struct CmdBeginPass {
		RenderPassBeginInfo info{};
		std::array<RhiVec4, 8> clearColors{};
		float clearDepth = 1.f;
		uint8_t clearStencil = 0;
		bool overrideColors = false;
		bool overrideDepth = false;
		bool overrideStencil = false;
	};
	struct CmdEndPass {};
	struct CmdBindPipeline { PipelineHandle pipeline; };
	struct CmdBindVertex { uint32_t slot = 0; BufferHandle buffer; uint32_t offset = 0; };
	struct CmdBindIndex { BufferHandle buffer; IndexType type = IndexType::Uint16; uint32_t offset = 0; };
	struct DynamicOffset { uint32_t binding = 0; uint32_t element = 0; uint32_t offset = 0; };
	struct CmdBindSets {
		bool compute = false; // the point: as the pipeline it was given for the layout
		uint32_t firstSet = 0;
		uint32_t count = 0;
		std::array<std::shared_ptr<const Bindings>, kMaxSets> sets{};
		std::array<std::vector<DynamicOffset>, kMaxSets> dynamic{};
	};
	struct CmdPush { uint32_t offset = 0; uint32_t size = 0; }; // into the list's pushData
	struct CmdDraw { uint32_t vertexCount = 0, instanceCount = 1, firstVertex = 0, firstInstance = 0; };
	struct CmdDrawIndexed { uint32_t indexCount = 0, instanceCount = 1, firstIndex = 0; int32_t vertexOffset = 0; uint32_t firstInstance = 0; };
	struct CmdDrawIndirect {
		BufferHandle buffer;
		size_t offset = 0;
		uint32_t drawCount = 1;
		uint32_t stride = 16;
		bool indexed = false;
		BufferHandle countBuffer; // the count's, for cmdDrawIndexedIndirectCount
		size_t countOffset = 0;
	};
	struct CmdDispatch { uint32_t x = 1, y = 1, z = 1; };
	struct CmdBlit { FramebufferHandle src; FramebufferHandle dst; BlitMask mask = BlitMask::Color; BlitFilter filter = BlitFilter::Nearest; };
	struct CmdScissor { int32_t x = 0, y = 0; uint32_t width = 0, height = 0; };
	struct CmdDepthBias { float constant = 0.f, slope = 0.f, clamp = 0.f; };
	struct CmdCopyBuffer { BufferHandle src; BufferHandle dst; size_t srcOffset = 0, dstOffset = 0, size = 0; };
	struct CmdRegion { std::wstring name; bool begin = true; };
	struct CmdMark { const char* label = nullptr; bool endsPass = false; };

	using Command = std::variant<CmdBeginPass, CmdEndPass, CmdBindPipeline, CmdBindVertex, CmdBindIndex, CmdBindSets, CmdPush, CmdDraw,
		CmdDrawIndexed, CmdDrawIndirect, CmdDispatch, CmdBlit, CmdScissor, CmdDepthBias, CmdCopyBuffer, CmdRegion, CmdMark>;

	struct CommandList {
		CommandListType type = CommandListType::Graphics;
		bool recording = false;
		std::vector<Command> commands;
		std::vector<uint8_t> pushData;
		uint32_t generation = 0;
		bool live = false;
	};

	struct PreparedTexture11 final : PreparedTexture {
		Texture texture;
	};
}

namespace SFE::Render {
	namespace d11 = D3D11Detail;

	struct D3D11RHI::Impl {
		explicit Impl(D3D11RHI& owner) : rhi(owner) {}
		D3D11RHI& rhi;
		// Every entry point holds it: the immediate context takes one thread at a time, and loaders call in from theirs.
		std::recursive_mutex mutex;

		d11::ComPtr<ID3D11Device1> device;
		d11::ComPtr<ID3D11DeviceContext1> ctx;
		d11::ComPtr<ID3DUserDefinedAnnotation> annotation;
		d11::ComPtr<ID3D11InfoQueue> infoQueue;
		d11::ComPtr<IDXGIFactory2> factory;
		bool tearing = false;
		std::filesystem::path cacheDir;

		d11::ComPtr<IDXGISwapChain1> swapchain;
		d11::ComPtr<ID3D11RenderTargetView> backbufferRtv;
		HWND hwnd = nullptr;
		uint32_t swapWidth = 0;
		uint32_t swapHeight = 0;

		std::vector<d11::Texture> textures;
		std::vector<uint32_t> freeTextures;
		std::vector<d11::Buffer> buffers;
		std::vector<uint32_t> freeBuffers;
		std::vector<d11::Sampler> samplers;
		std::vector<uint32_t> freeSamplers;
		std::vector<d11::ShaderModule> modules;
		std::vector<uint32_t> freeModules;
		std::vector<d11::RenderPass> passes;
		std::vector<uint32_t> freePasses;
		std::vector<d11::Framebuffer> framebuffers;
		std::vector<uint32_t> freeFramebuffers;
		std::vector<d11::SetLayout> layouts;
		std::vector<uint32_t> freeLayouts;
		std::vector<d11::DescriptorSet> sets;
		std::vector<uint32_t> freeSets;
		std::vector<d11::Pipeline> pipelines;
		std::vector<uint32_t> freePipelines;
		std::vector<d11::CommandList> lists;
		std::vector<uint32_t> freeLists;
		std::vector<d11::Command> spareCommands;
		FramebufferHandle backbuffer;

		// Names are resolved when a list is replayed: what is destroyed while one is open stays until its submit, so
		// nothing made meanwhile takes its id and is drawn with instead.
		uint32_t openLists = 0;
		std::vector<uint32_t> pendingBufferDestroys;
		std::vector<uint32_t> pendingTextureDestroys;
		// Buffers the CPU reads (CpuAccess::Read) the GPU wrote in the list being replayed: copied out at its end, so a
		// map frames later finds the copy done rather than waiting for one.
		std::vector<uint32_t> stageAfter;

		// The transient memory of the list being recorded, uploaded at its submit (TransientAllocation).
		std::vector<uint8_t> transientData;
		size_t transientUsed = 0;
		size_t transientPeak = 0;
		BufferHandle transientBuffer;
		struct Overflow {
			BufferHandle buffer;
			std::vector<uint8_t> data;
		};
		std::vector<Overflow> transientOverflow;

		d11::ComPtr<ID3D11Buffer> pushConstants; // dynamic, b12
		d11::ComPtr<ID3D11Buffer> vertexInfo;    // dynamic, b13: a direct draw's base vertex and instance
		d11::ComPtr<ID3D11Buffer> workgroups;    // dynamic, a compute shader's b13: its dispatch's group counts
		d11::ComPtr<ID3D11Buffer> indirectInfo;  // default: an indirect draw's, a window of 16 constants a record
		uint32_t indirectInfoRecords = 0;
		// Indirect draws of several records: their records copied by a compute shader, the ones past the count left
		// with no instances, and each one's base vertex and instance laid into a window of its own.
		d11::ComPtr<ID3D11Buffer> indirectArgs;
		d11::ComPtr<ID3D11UnorderedAccessView> indirectArgsUav;
		d11::ComPtr<ID3D11Buffer> indirectInfoScratch;
		d11::ComPtr<ID3D11UnorderedAccessView> indirectInfoScratchUav;
		uint32_t indirectRecords = 0;
		d11::ComPtr<ID3D11ComputeShader> indirectPrep;
		d11::ComPtr<ID3D11Buffer> indirectPrepParams;
		// Uniform windows that do not start on 256 bytes, copied to one that does.
		d11::ComPtr<ID3D11Buffer> constantScratch;
		size_t constantScratchAt = 0;

		d11::ComPtr<ID3D11VertexShader> blitVs;
		d11::ComPtr<ID3D11PixelShader> blitPs;
		d11::ComPtr<ID3D11PixelShader> blitOpaquePs;
		d11::ComPtr<ID3D11PixelShader> blitDepthPs;
		d11::ComPtr<ID3D11Buffer> blitParams;
		d11::ComPtr<ID3D11SamplerState> pointSampler;
		d11::ComPtr<ID3D11SamplerState> linearSampler;
		d11::ComPtr<ID3D11RasterizerState> blitRaster;
		d11::ComPtr<ID3D11DepthStencilState> noDepth;
		d11::ComPtr<ID3D11DepthStencilState> depthWriteAlways;
		d11::ComPtr<ID3D11BlendState> noBlend;
		struct RasterState {
			D3D11_RASTERIZER_DESC desc{};
			d11::ComPtr<ID3D11RasterizerState> state;
			uint64_t used = 0;
		};
		std::unordered_map<uint64_t, RasterState> rasterStates; // by a hash of the whole description (rasterState)
		uint64_t rasterUse = 0;

		// GPU timing: a frame's disjoint query, its start and end, its marks.
		struct Timing {
			d11::ComPtr<ID3D11Query> disjoint;
			d11::ComPtr<ID3D11Query> start;
			d11::ComPtr<ID3D11Query> end;
			std::vector<d11::ComPtr<ID3D11Query>> marks;
			std::vector<GpuMarkLabel> labels;
			uint32_t markCount = 0;
			bool issued = false;
		};
		std::array<Timing, d11::kTimingFrames> timing;
		uint32_t timingSlot = 0;
		bool frameOpen = false;
		std::array<d11::ComPtr<ID3D11Query>, d11::kHiddenFrames> hiddenFrames;
		uint32_t hiddenFrame = 0;
		uint32_t frame = 0;

		std::vector<uint8_t> zeros;

		// What the replay of a list has set, kept between its commands and its lists. As on Vulkan a draw and a dispatch
		// each have their own pipeline and sets (a point each: 0 graphics, 1 compute); the push constants are one.
		struct Replay {
			struct Point {
				uint32_t pipeline = UINT32_MAX;
				std::array<std::shared_ptr<const d11::Bindings>, d11::kMaxSets> sets{};
				std::array<std::vector<d11::DynamicOffset>, d11::kMaxSets> dynamic{};
				bool bindsDirty = true;
				bool pushDirty = true;
			};
			std::array<Point, 2> point{};
			bool stateDirty = true;
			bool vertexDirty = true;
			std::array<uint8_t, d11::kPushBytes> push{};
			struct Vertex {
				BufferHandle buffer;
				uint32_t offset = 0;
			};
			std::array<Vertex, d11::kMaxVertexBuffers> vertex{};
			BufferHandle index;
			IndexType indexType = IndexType::Uint16;
			uint32_t indexOffset = 0;
			bool inPass = false;
			int passX = 0, passY = 0, passWidth = 1, passHeight = 1;
			D3D11_RECT scissor{};
			float bias[3] = { 0.f, 0.f, 0.f };
			int32_t baseVertex = INT_MIN;
			uint32_t baseInstance = 0;
			// The resource registers each stage (vertex, fragment, compute) has set, to clear before a target or a uav
			// takes what may be one of them.
			std::array<uint32_t, 3> resources{};
			uint32_t graphicsUavs = 0;
			uint32_t computeUavs = 0;
		} r;

		// D3D11RHI.cpp
		bool createDevice();
		void createFixedObjects();
		void drainMessages();
		void checkHr(HRESULT hr, const char* what);
		bool ensureSwapchain(const RhiSurface& surface);
		void beginFrameTiming();
		void endFrameTiming();
		void waitGpu();
		void drawFullscreen(ID3D11ShaderResourceView* source, ID3D11PixelShader* ps, bool flip, bool linear, uint32_t width, uint32_t height);

		// D3D11RHIResources.cpp
		bool makeBuffer(const BufferDesc& desc, const void* data, d11::Buffer& out);
		ID3D11Buffer* primary(d11::Buffer& buffer) const { return buffer.buffer ? buffer.buffer.Get() : buffer.constants.Get(); }
		ID3D11Buffer* constantsOf(d11::Buffer& buffer);
		ID3D11ShaderResourceView* bufferSrv(d11::Buffer& buffer, size_t offset, size_t bytes);
		ID3D11UnorderedAccessView* bufferUav(d11::Buffer& buffer, size_t offset, size_t bytes);
		ID3D11UnorderedAccessView* textureUav(d11::Texture& texture, uint32_t level);
		void writeBuffer(d11::Buffer& buffer, size_t offset, size_t size, const void* data);
		void gpuWrote(uint32_t id);
		void destroyBufferNow(uint32_t id);
		void destroyTextureNow(uint32_t id);
		// Any thread: the device alone. `levels` every level's texels (one layer) or none, the texture then left as made.
		bool makeTexture(const TextureDesc& desc, const std::vector<const void*>& levels, bool mipsFromLevel0, d11::Texture& out) const;
		void uploadImage(d11::Texture& texture, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t slices,
			const void* data);
		void clearTexture(d11::Texture& texture);
		const void* zeroBlock(size_t bytes);
		BufferHandle makeTransientBuffer(size_t size);
		void uploadTransient();
		void resetTransient();

		// D3D11RHICommands.cpp
		bool buildPipeline(d11::Pipeline& pipeline);
		void replay(d11::CommandList& list);
		void unbindResources(bool graphics, bool compute);
		void endPass();
		d11::Pipeline* bound(bool compute);
		void applyGraphicsState();
		void applyBinds(bool compute);
		bool shareSamplers(d11::Pipeline& p, uint32_t s);
		void applyPush(bool compute);
		void applyVertexInfo(int32_t baseVertex, uint32_t baseInstance);
		void applyVertexBuffers();
		void execBeginPass(const d11::CmdBeginPass& cmd);
		void execBlit(const d11::CmdBlit& cmd);
		void execDrawIndirect(const d11::CmdDrawIndirect& cmd);
		void execDispatch(const d11::CmdDispatch& cmd);
		ID3D11RasterizerState* rasterState(const D3D11_RASTERIZER_DESC& desc, const float bias[3], bool biased);
		void markGpu(const char* label, bool endsPass);
	};
}
#endif

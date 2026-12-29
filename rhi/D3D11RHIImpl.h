#pragma once
#ifdef _WIN32
// The Direct3D 11 backend's own state, shared by its source files and nothing else.

#include <array>
#include <climits>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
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
#include "rhi/D3DRecording.h"
#include "rhi/D3DShaderCompiler.h"
#include "rhi/DeviceMailbox.h"
#include "rhi/HandlePool.h"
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
	inline constexpr uint32_t kMaxSets = D3DCommon::kMaxSets;
	inline constexpr uint32_t kMaxVertexBuffers = D3DCommon::kMaxVertexBuffers;
	inline constexpr size_t kConstantAlign = 256; // a constant buffer's window starts on 16 constants
	inline constexpr uint32_t kPushBytes = D3DCommon::kPushBytes;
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
		ShaderModuleDesc desc{};   // its source let go of once compiled
		uint64_t text = 0;         // shaderTextKey of it
		std::vector<uint32_t> spirv;
		D3DShader::Reflection reflection;
		uint32_t generation = 0;
		bool live = false;
	};

	// The passes, set layouts, sets and recorded lists, as the Direct3D 12 backend keeps them (D3DCommon::Recorder).
	using D3DCommon::RenderPass;
	using D3DCommon::SetLayout;
	using D3DCommon::BindingData;
	using D3DCommon::Bindings;
	using D3DCommon::DescriptorSet;
	using D3DCommon::DynamicOffset;
	using D3DCommon::CmdBeginPass;
	using D3DCommon::CmdEndPass;
	using D3DCommon::CmdBindPipeline;
	using D3DCommon::CmdBindVertex;
	using D3DCommon::CmdBindIndex;
	using D3DCommon::CmdBindSets;
	using D3DCommon::CmdPush;
	using D3DCommon::CmdDraw;
	using D3DCommon::CmdDrawIndexed;
	using D3DCommon::CmdDrawIndirect;
	using D3DCommon::CmdDispatch;
	using D3DCommon::CmdBlit;
	using D3DCommon::CmdScissor;
	using D3DCommon::CmdDepthBias;
	using D3DCommon::CmdCopyBuffer;
	using D3DCommon::CmdCopyTexture;
	using D3DCommon::CmdRegion;
	using D3DCommon::CmdMark;
	using D3DCommon::Command;
	using D3DCommon::CommandList;

	struct Framebuffer {
		FramebufferDesc desc{};
		std::vector<ComPtr<ID3D11RenderTargetView>> rtvs;
		ComPtr<ID3D11DepthStencilView> dsv;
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
}

namespace SFE::Render {
	namespace d11 = D3D11Detail;

	struct D3D11RHI::Impl {
		explicit Impl(D3D11RHI& owner) : rhi(owner) {}
		D3D11RHI& rhi;
		// Objects are made by the device, which any thread may call; the immediate context is the device's thread's
		// alone. What another thread asks of it -- a write, a clear, mips drawn, a release -- waits here for it, done
		// before the next list it begins or submits and before a write or release of its own (onDevice).
		DeviceMailbox mailbox;
		// Held shared while shader modules and pipelines are made, exclusively by reloadShaders, which remakes them in
		// place.
		std::shared_mutex shaders;

		d11::ComPtr<ID3D11Device1> device;
		d11::ComPtr<ID3D11DeviceContext1> ctx;
		// What a copy within one buffer goes through, kept and made larger as a copy asks: a frame moving many ranges of one
		// buffer made one each.
		d11::ComPtr<ID3D11Buffer> copyBetween;
		size_t copyBetweenSize = 0;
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

		HandlePool<d11::Texture> textures;
		HandlePool<d11::Buffer> buffers;
		HandlePool<d11::Sampler> samplers;
		HandlePool<d11::ShaderModule> modules;
		HandlePool<d11::Framebuffer> framebuffers;
		HandlePool<d11::Pipeline> pipelines;
		D3DCommon::Recorder rec;

		// Names are resolved when a list is replayed: what is destroyed while one is open (rec.listsOpen) stays until its
		// submit, so nothing made meanwhile takes its id and is drawn with instead.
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
		d11::ComPtr<ID3D11PixelShader> clearDepthPs;
		d11::ComPtr<ID3D11Buffer> blitParams;
		d11::ComPtr<ID3D11SamplerState> pointSampler;
		d11::ComPtr<ID3D11SamplerState> linearSampler;
		d11::ComPtr<ID3D11RasterizerState> blitRaster;
		d11::ComPtr<ID3D11DepthStencilState> noDepth;
		d11::ComPtr<ID3D11DepthStencilState> depthWriteAlways;
		d11::ComPtr<ID3D11DepthStencilState> depthStencilWriteAlways;
		d11::ComPtr<ID3D11BlendState> noBlend;
		struct RasterState {
			D3D11_RASTERIZER_DESC desc{};
			d11::ComPtr<ID3D11RasterizerState> state;
			uint64_t used = 0;
		};
		std::unordered_map<uint64_t, RasterState> rasterStates; // by a hash of the whole description (rasterState)
		uint64_t rasterUse = 0;

		// Direct3D 11 refuses a buffer in two unordered-access registers of one draw or dispatch, or in a resource register
		// while an unordered-access one holds it (and drops the whole call that binds it so); every other API takes it. The
		// first writable binding of such a buffer gets the buffer, every other binding of it a stand-in holding a copy of
		// its range, a writable one's copy put back after the draw or dispatch (applyBinds, settleStandIns). A point each.
		struct StorageClaim {
			d11::Buffer* buffer = nullptr;
			size_t offset = 0;
			size_t range = 0;
			ID3D11UnorderedAccessView** uav = nullptr;
			ID3D11ShaderResourceView** srv = nullptr;
		};
		std::vector<StorageClaim> storageClaims;
		struct CopyBack {
			d11::ComPtr<ID3D11Buffer> to;
			UINT at = 0;
			d11::ComPtr<ID3D11Buffer> from;
			UINT bytes = 0;
		};
		std::array<std::vector<d11::Buffer>, 2> standIns;
		std::array<uint32_t, 2> standInsBound{};
		std::array<std::vector<CopyBack>, 2> copyBack;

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
			// The pass begun: its framebuffer and render pass, and the area it covers (whole: all of the framebuffer).
			uint32_t passFramebuffer = UINT32_MAX;
			RenderPassHandle passRenderPass{};
			D3D11_RECT passArea{};
			bool passWhole = true;
			float bias[3] = { 0.f, 0.f, 0.f };
			int32_t baseVertex = INT_MIN;
			uint32_t baseInstance = 0;
			// The resource registers each stage (vertex, fragment, compute) has set, to clear before a target or a uav
			// takes what may be one of them.
			std::array<uint32_t, 3> resources{};
			uint32_t graphicsUavs = 0;
			uint32_t computeUavs = 0;
		} r;

		// `call` done on the device's thread: now when this is it (what others asked first done before it), else posted.
		template <typename F>
		void onDevice(F&& call) {
			if (rhi.onDeviceThread()) {
				mailbox.drain();
				call();
			}
			else {
				mailbox.post(std::forward<F>(call));
			}
		}

		// D3D11RHI.cpp
		bool createDevice();
		// What every frame stands on: false at the first that could not be made, the rest not tried.
		bool createFixedObjects();
		void drainMessages();
		void checkHr(HRESULT hr, const char* what);
		bool ensureSwapchain(const RhiSurface& surface);
		void beginFrameTiming();
		void endFrameTiming();
		void waitGpu();
		void drawFullscreen(ID3D11ShaderResourceView* source, ID3D11PixelShader* ps, bool flip, bool linear, uint32_t width, uint32_t height);
		// The depth (and the stencil) in `area` alone set, the render targets left bound: Direct3D 11 clears a depth only whole.
		void clearDepthArea(ID3D11DepthStencilView* dsv, const D3D11_RECT& area, float depth, uint8_t stencil, bool withStencil);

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
		// Any thread: the device alone. `texels` each subresource's (level + layer * levels, a level's whole slices for a
		// volume) or none, the texture then left as made.
		bool makeTexture(const TextureDesc& desc, const std::vector<const void*>& texels, bool mipsFromLevel0, d11::Texture& out) const;
		void uploadImage(d11::Texture& texture, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t slices,
			const void* data);
		// A write asked off the device's thread, its bytes copied once, by the thread that asks it: into a staging resource
		// the device makes with them (any thread), the device's thread then recording only the copy from it.
		Microsoft::WRL::ComPtr<ID3D11Resource> stageImage(const d11::Texture& texture, uint32_t w, uint32_t h, const void* data) const;
		void copyImageFrom(d11::Texture& texture, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, ID3D11Resource* staging);
		Microsoft::WRL::ComPtr<ID3D11Buffer> stageBuffer(size_t size, const void* data) const;
		void copyBufferFrom(d11::Buffer& buffer, size_t offset, size_t size, ID3D11Buffer* staging);
		void clearTexture(d11::Texture& texture);
		// The device's thread: what a buffer made with no contents, or a texture drawn into, needs of the context.
		void prepareBuffer(d11::Buffer& buffer, bool zero);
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
		d11::Buffer* standIn(bool compute, const StorageClaim& claim, bool writable);
		void settleStandIns(bool compute);
		bool shareSamplers(d11::Pipeline& p, uint32_t s);
		void applyPush(bool compute);
		void applyVertexInfo(int32_t baseVertex, uint32_t baseInstance);
		void applyVertexBuffers();
		void execBeginPass(const d11::CmdBeginPass& cmd);
		void execBlit(const d11::CmdBlit& cmd);
		void execDrawIndirect(const d11::CmdDrawIndirect& cmd);
		void execDispatch(const d11::CmdDispatch& cmd);
		// Whether a draw can run: a live graphics pipeline bound, inside a pass; said and dropped where not.
		bool drawReady(const char* command);
		// False, said, where the index buffer is bound at an offset: an indexed indirect draw takes indices from the
		// buffer's start on every backend (cmdBindIndexBuffer).
		bool indexedIndirectAllowed(const char* command) const;
		// The pass's attachments it does not care about (AttachmentLoadOp/StoreOp::DontCare) let go of: at its start those
		// it does not load, at its end those it does not keep.
		void discardAttachments(bool atEnd);
		ID3D11RasterizerState* rasterState(const D3D11_RASTERIZER_DESC& desc, const float bias[3], bool biased);
		void markGpu(const char* label, bool endsPass);
	};
}
#endif

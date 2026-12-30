#pragma once
#ifdef _WIN32
// The Direct3D 12 backend's own state, shared by its source files and nothing else.

#include <array>
#include <climits>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "rhi/D3D12RHI.h"
#include "rhi/D3DCommon.h"
#include "rhi/D3DRecording.h"
#include "rhi/D3DShaderCompiler.h"
#include "rhi/DeviceMailbox.h"
#include "rhi/HandlePool.h"
#include "rhi/RhiLog.h"
#include "rhi/UploadArena.h"

namespace SFE::Render::D3D12Detail {
	using Microsoft::WRL::ComPtr;

	inline constexpr uint32_t kFrames = 2;
	inline constexpr uint32_t kSwapBuffers = 3;
	inline constexpr size_t kConstantAlign = 256; // a constant buffer view's start and size
	inline constexpr uint32_t kPushBytes = D3DCommon::kPushBytes;
	inline constexpr uint32_t kMaxSets = D3DCommon::kMaxSets;
	inline constexpr uint32_t kMaxVertexBuffers = D3DCommon::kMaxVertexBuffers;
	inline constexpr uint32_t kGpuViews = 1000000;   // the shader-visible heap of views: Direct3D's most for every tier
	inline constexpr uint32_t kGpuSamplers = 2048;   // and of samplers
	inline constexpr uint32_t kFixedSamplers = 2;    // the blits' own at the start of it: point, linear
	inline constexpr uint32_t kTimingFrames = 3;
	inline constexpr size_t kUploadBytes = size_t{ 64 } << 20;
	inline constexpr size_t kDedicatedUpload = size_t{ 16 } << 20; // past this an upload has a buffer of its own
	inline constexpr size_t kConstantScratch = size_t{ 4 } << 20;
	// In D3DCommon::kReservedSpace: the push constants' cbuffer, the draw's base vertex and instance, and a compute
	// shader's dispatch's group counts (gl_NumWorkGroups).
	inline constexpr uint32_t kPushRegister = 0;
	inline constexpr uint32_t kVertexInfoRegister = 1;
	inline constexpr uint32_t kWorkgroupsRegister = 2;

	inline size_t roundUp(const size_t value, const size_t to) {
		return (value + to - 1) / to * to;
	}

	// Version 1.0, named in what is said when it cannot be made.
	ComPtr<ID3D12RootSignature> makeRootSignature(ID3D12Device* device, const D3D12_ROOT_SIGNATURE_DESC& desc, const char* what);

	// CPU-only descriptors: the views a resource keeps, copied into the shader-visible heap draw by draw, and the
	// targets' views, which a command list takes as it is recorded. Taken and given back from any thread.
	class DescriptorPool {
	public:
		void init(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type);
		D3D12_CPU_DESCRIPTOR_HANDLE alloc();
		void free(D3D12_CPU_DESCRIPTOR_HANDLE handle);

	private:
		ID3D12Device* m_device = nullptr;
		D3D12_DESCRIPTOR_HEAP_TYPE m_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		UINT m_increment = 0;
		std::vector<ComPtr<ID3D12DescriptorHeap>> m_heaps;
		std::vector<SIZE_T> m_free;
		std::mutex m_mutex;
	};

	// What the CPU writes for the GPU to read once, ahead of it: what was taken since the last close is free again once
	// the GPU is past the fence it was closed with. In bytes or descriptors.
	class Ring {
	public:
		void reset(size_t capacity);
		// The start of `size` units aligned to `align`, or SIZE_MAX when the ring has no room for them now.
		size_t alloc(size_t size, size_t align);
		void close(uint64_t fence);
		void retire(uint64_t completed);
		bool inFlight() const { return !m_spans.empty(); }
		uint64_t oldestFence() const { return m_spans.empty() ? 0 : m_spans.front().fence; }
		size_t capacity() const { return m_capacity; }
		size_t openUnits() const { return m_open; }

	private:
		struct Span {
			size_t units = 0;
			uint64_t fence = 0;
		};
		size_t m_capacity = 0;
		size_t m_head = 0;
		size_t m_used = 0;
		size_t m_open = 0;
		std::deque<Span> m_spans;
	};

	// Memory the CPU writes and the GPU reads in place.
	struct UploadBuffer {
		ComPtr<ID3D12Resource> resource;
		uint8_t* data = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
		size_t capacity = 0;
	};

	// A piece of upload memory: in the ring, or a buffer of its own retired with the list that reads it.
	struct Staged {
		ID3D12Resource* resource = nullptr;
		size_t offset = 0;
		uint8_t* data = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
		explicit operator bool() const { return data != nullptr; }
	};

	enum class BesideUse : uint8_t { None, Read, Written };

	struct Texture {
		ComPtr<ID3D12Resource> resource;
		D3D12_CPU_DESCRIPTOR_HANDLE srv{};
		std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> uavs; // a level each (TextureUsage::Storage), made when first bound
		TextureDesc desc{};
		D3DCommon::FormatInfo info{};
		bool grey = false;   // TextureSwizzle::Grey: the view's channels all its red, alpha one
		uint32_t levels = 1;
		uint32_t layers = 1; // array layers or cube faces; a volume's slices are its depth
		uint32_t planes = 1; // two for a depth with stencil
		// A state a subresource: level + layer * levels + plane * levels * layers.
		std::vector<D3D12_RESOURCE_STATES> states;
		// What the list beside the drawing (cmdFork) does with each, until the join: empty where it touches none.
		std::vector<BesideUse> beside;
		bool warnedBeside = false;
		bool renderable = false; // made with render targets allowed
		uint32_t generation = 0;
		bool live = false;
	};

	struct Buffer {
		ComPtr<ID3D12Resource> resource;
		D3D12_GPU_VIRTUAL_ADDRESS address = 0;
		uint8_t* upload = nullptr;    // an upload buffer (the frame's transient memory) written in place, never moved
		size_t bytes = 0;             // as made: desc.size rounded up
		BufferDesc desc{};
		D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
		// On the list beside the drawing (cmdFork), a state of its own there: from the common one, as each list's.
		D3D12_RESOURCE_STATES besideState = D3D12_RESOURCE_STATE_COMMON;
		BesideUse beside = BesideUse::None;
		bool warnedBeside = false;
		std::vector<uint8_t> shadow;  // what a map hands out
		MapMode mapMode = MapMode::Write;
		bool mapped = false;
		// Read back: a copy of what the GPU holds, made at the end of a list that wrote it (CpuAccess::Read) or when a map
		// asks.
		ComPtr<ID3D12Resource> readback;
		uint8_t* readbackData = nullptr;
		uint64_t readbackFence = 0;
		bool readbackStale = true;
		uint32_t generation = 0;
		bool live = false;
	};

	struct Sampler {
		D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
		SamplerDesc desc{};
		uint32_t serial = 0; // never reused: the key of the shader-visible tables it is in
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

	struct Framebuffer {
		FramebufferDesc desc{};
		std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> rtvs;
		D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
		bool hasDsv = false;
		uint32_t generation = 0;
		bool live = false;
	};

	// One descriptor a pipeline's shaders use and where it sits in the pipeline's table: constant buffers first, then
	// what is read, then what is written, each class from its register 0; samplers in a table of their own.
	struct PipelineBind {
		uint32_t set = 0;
		uint32_t binding = 0;
		D3DShader::ResourceKind kind = D3DShader::ResourceKind::UniformBuffer;
		uint32_t count = 1;
		bool writable = false; // a storage buffer some stage writes, or a storage image: a uav everywhere
		uint32_t reg = 0;      // its first register in its class
		uint32_t sampler = 0;  // a texture's sampler register
		std::array<bool, 2> stages{}; // used by the vertex (or compute) shader, by the fragment shader
	};

	// What a graphics pipeline's state object is made for besides the pipeline: the targets it draws into and the depth
	// bias set while it is bound.
	struct PsoKey {
		std::array<DXGI_FORMAT, 8> rtv{};
		uint32_t rtvCount = 0;
		DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
		uint32_t samples = 1;
		std::array<float, 3> bias{};
		bool operator==(const PsoKey&) const = default;
	};

	struct Pipeline {
		bool compute = false;
		GraphicsPipelineDesc desc{};
		ComputePipelineDesc computeDesc{};
		ComPtr<ID3D12RootSignature> root;
		std::vector<std::pair<PsoKey, ComPtr<ID3D12PipelineState>>> psos;
		ComPtr<ID3D12PipelineState> computePso;
		std::vector<uint8_t> vs, ps;
		std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
		D3D12_RASTERIZER_DESC raster{};
		D3D12_BLEND_DESC blend{};
		D3D12_DEPTH_STENCIL_DESC depth{};
		D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		std::array<uint32_t, kMaxVertexBuffers> strides{};
		uint32_t stencilRef = 0;
		std::vector<PipelineBind> binds;
		uint32_t cbvCount = 0;
		uint32_t srvCount = 0;
		uint32_t uavCount = 0;
		uint32_t samplerCount = 0;
		int tableParam = -1;
		int samplerParam = -1;
		int pushParam = -1;
		int vertexInfoParam = -1;
		int workgroupsParam = -1; // root constants: a compute shader's dispatch's group counts, when it reads them
		uint32_t pushSize = 0;
		bool usesVertexInfo = false;
		const char* label = nullptr;
		// Indirect draws whose records carry each one's base vertex and instance into vertexInfoParam: plain, indexed.
		std::array<ComPtr<ID3D12CommandSignature>, 2> infoSignatures;
		uint32_t generation = 0;
		bool live = false;
	};

	// A texture's texels laid out as Direct3D copies them, in an upload buffer of their own, by the thread that made it;
	// copied into it by the device's thread (Impl::copyLaidOut).
	struct LaidOut {
		ComPtr<ID3D12Resource> upload;
		struct Copy {
			UINT subresource = 0;
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
		};
		std::vector<Copy> copies;
	};

	// A resource the GPU may still read, let go once the fence is past.
	struct Retired {
		ComPtr<IUnknown> object;
		uint64_t fence = 0;
	};
}

namespace SFE::Render {
	namespace d12 = D3D12Detail;

	struct D3D12RHI::Impl {
		explicit Impl(D3D12RHI& owner) : rhi(owner) {}
		D3D12RHI& rhi;
		// Objects are made by the device, which any thread may call; the command list, the rings and the resources'
		// states are the device's thread's alone. What another thread asks of them -- a copy, a clear, mips drawn, a
		// write, a release -- waits here for it, done before the next list it begins or submits and before a write or
		// release of its own (onDevice).
		DeviceMailbox mailbox;
		// Held shared while shader modules and pipelines are made, exclusively by reloadShaders, which remakes them in
		// place.
		std::shared_mutex shaders;

		d12::ComPtr<IDXGIFactory4> factory;
		d12::ComPtr<ID3D12Device> device;
		d12::ComPtr<ID3D12CommandQueue> queue;
		d12::ComPtr<ID3D12InfoQueue> infoQueue;
		d12::ComPtr<ID3D12Fence> fence;
		HANDLE fenceEvent = nullptr;
		uint64_t fenceValue = 0; // the last signalled
		bool tearing = false;
		std::filesystem::path cacheDir;

		struct Allocator {
			d12::ComPtr<ID3D12CommandAllocator> allocator;
			uint64_t fence = 0;
		};
		std::deque<Allocator> allocators;
		// The work beside the drawing (cmdFork), on a queue of its own: a list of the frame's in three -- before the fork,
		// up to the join, after it -- the forked one waiting for the first and waited for by the last. None where the
		// device gives no such queue, or SFE_NO_COMPUTE_QUEUE is set.
		d12::ComPtr<ID3D12CommandQueue> besideQueue;
		d12::ComPtr<ID3D12Fence> besideFence;
		uint64_t besideValue = 0; // the last its queue was asked to signal
		std::deque<Allocator> besideAllocators;
		d12::ComPtr<ID3D12GraphicsCommandList> besideList;
		// From the fork to the join: what the lists up to there use is kept until the one past the join is done.
		bool besideOpen = false;
		// While the forked list is replayed, `list` being it: the barriers the drawing's list ends with for it, the states
		// it takes the textures in.
		bool onBeside = false;
		std::vector<D3D12_RESOURCE_BARRIER> aheadBarriers;
		std::vector<d12::Texture*> besideTextures; // what it uses (Texture::beside), forgotten at the join
		std::vector<d12::Buffer*> besideBuffers;
		d12::ComPtr<ID3D12CommandAllocator> listAllocator;
		d12::ComPtr<ID3D12GraphicsCommandList> list;
		// A pipeline's depth bias set on the list rather than made into its state object (options 16, where the device
		// has it): one state object however the bias moves. Without it, a state object for each bias.
		bool dynamicDepthBias = false;
		d12::ComPtr<ID3D12GraphicsCommandList9> list9;
		bool listOpen = false;
		uint32_t regionDepth = 0;

		d12::ComPtr<IDXGISwapChain3> swapchain;
		std::array<d12::ComPtr<ID3D12Resource>, d12::kSwapBuffers> backbuffers;
		std::array<D3D12_CPU_DESCRIPTOR_HANDLE, d12::kSwapBuffers> backbufferRtvs{};
		HWND hwnd = nullptr;
		uint32_t swapWidth = 0;
		uint32_t swapHeight = 0;

		d12::DescriptorPool cpuViews;
		d12::DescriptorPool cpuSamplers;
		d12::DescriptorPool rtvPool;
		d12::DescriptorPool dsvPool;
		d12::ComPtr<ID3D12DescriptorHeap> gpuViews;
		d12::ComPtr<ID3D12DescriptorHeap> gpuSamplers;
		UINT viewIncrement = 0;
		UINT samplerIncrement = 0;
		D3D12_CPU_DESCRIPTOR_HANDLE viewCpuStart{};
		D3D12_GPU_DESCRIPTOR_HANDLE viewGpuStart{};
		D3D12_CPU_DESCRIPTOR_HANDLE samplerCpuStart{};
		D3D12_GPU_DESCRIPTOR_HANDLE samplerGpuStart{};
		d12::Ring viewRing;
		std::map<std::vector<uint32_t>, uint32_t> samplerTables; // sampler serials -> their table's first slot
		uint32_t samplerTop = d12::kFixedSamplers;
		D3D12_CPU_DESCRIPTOR_HANDLE nullTexture{};
		D3D12_CPU_DESCRIPTOR_HANDLE nullBuffer{};
		D3D12_CPU_DESCRIPTOR_HANDLE nullBufferUav{};
		D3D12_CPU_DESCRIPTOR_HANDLE nullConstants{};
		D3D12_CPU_DESCRIPTOR_HANDLE defaultSampler{};
		d12::ComPtr<ID3D12Resource> zeroConstants;

		d12::UploadBuffer upload;
		d12::Ring uploadRing;
		// What the next list executed still reads; with work beside the drawing, the list past their join.
		std::vector<d12::ComPtr<IUnknown>> retireWithNext;
		// Writes asked off the device's thread, copied once into it by the thread asking (stageOffThread): 4 MB chunks of
		// upload memory, a slice given back with the next fence value once its copy is recorded.
		std::unique_ptr<UploadArena> offThreadUploads;
		std::deque<d12::Retired> graveyard;

		HandlePool<d12::Texture> textures;
		HandlePool<d12::Buffer> buffers;
		HandlePool<d12::Sampler> samplers;
		HandlePool<d12::ShaderModule> modules;
		HandlePool<d12::Framebuffer> framebuffers;
		HandlePool<d12::Pipeline> pipelines;
		D3DCommon::Recorder rec;
		std::atomic<uint32_t> samplerSerial{ 0 };

		// Names are resolved when a list is replayed: what is destroyed while one is open stays until its submit.
		std::vector<uint32_t> pendingBufferDestroys;
		std::vector<uint32_t> pendingTextureDestroys;
		// Buffers the CPU reads the GPU wrote in the list being replayed: copied out at its end.
		std::vector<uint32_t> stageAfter;

		// The transient memory (TransientAllocation): an upload buffer the GPU reads in place, a frame's span at a time.
		BufferHandle transientBuffer;
		d12::Ring transientRing;
		size_t transientFrame = 0;   // taken this frame
		size_t transientPeak = 0;    // the most a frame took
		std::vector<BufferHandle> transientOverflow;

		d12::ComPtr<ID3D12RootSignature> blitRoot;
		std::vector<uint8_t> blitVs, blitPs, blitOpaquePs, blitDepthPs;
		std::unordered_map<uint64_t, d12::ComPtr<ID3D12PipelineState>> blitPsos;
		d12::ComPtr<ID3D12RootSignature> prepRoot;
		d12::ComPtr<ID3D12PipelineState> prepPso;
		std::unordered_map<uint64_t, d12::ComPtr<ID3D12CommandSignature>> plainSignatures;
		d12::ComPtr<ID3D12Resource> indirectScratch;
		size_t indirectScratchBytes = 0;
		size_t indirectScratchAt = 0;
		D3D12_RESOURCE_STATES indirectScratchState = D3D12_RESOURCE_STATE_COMMON;
		// GPU memory the commands of a list go through, a queue its own: one's writes would meet the other's reads.
		struct Scratch {
			// What a copy within one buffer goes through (execCopyBuffer), kept and made larger as a copy asks: a frame
			// moving many ranges of one buffer made one each.
			d12::ComPtr<ID3D12Resource> between;
			uint64_t betweenBytes = 0;
			D3D12_RESOURCE_STATES betweenState = D3D12_RESOURCE_STATE_COMMON;
			// Arguments a command reads from a buffer it also writes, copied here first (argumentsApart).
			d12::ComPtr<ID3D12Resource> arguments;
			uint64_t argumentsBytes = 0;
			D3D12_RESOURCE_STATES argumentsState = D3D12_RESOURCE_STATE_COMMON;
			// Uniform windows that do not start on 256 bytes, copied to ones that do.
			d12::ComPtr<ID3D12Resource> constants;
			size_t constantsAt = 0;
			D3D12_RESOURCE_STATES constantsState = D3D12_RESOURCE_STATE_COMMON;
			// Its list executed: buffers go back to the common state.
			void executed() {
				betweenState = argumentsState = constantsState = D3D12_RESOURCE_STATE_COMMON;
			}
		};
		Scratch scratch;
		Scratch besideScratch; // the other queue's: the two change places while its list is replayed

		// GPU timing: a frame's start, end and marks, resolved into its readback at the present.
		d12::ComPtr<ID3D12QueryHeap> timestamps;
		d12::ComPtr<ID3D12Resource> timestampReadback;
		const uint64_t* timestampData = nullptr;
		double ticksPerMs = 0.0;
		struct Timing {
			uint64_t fence = 0;
			uint32_t markCount = 0;
			std::vector<GpuMarkLabel> labels;
			uint32_t besideCount = 0; // the marks of the lists beside the drawing, after the room for the drawing's own
			std::vector<GpuMarkLabel> besideLabels;
			bool issued = false;
		};
		// A frame's queries: its start and end, its marks, those of the lists beside the drawing.
		static constexpr UINT kTimingBeside = 2 + kMaxGpuMarks;
		static constexpr UINT kTimingQueries = kTimingBeside + kMaxBesideMarks;
		std::array<Timing, d12::kTimingFrames> timing;
		uint32_t timingSlot = 0;
		bool frameOpen = false;
		double besideTicksPerMs = 0.0;

		std::array<uint64_t, d12::kFrames> frameFence{};
		uint32_t frame = 0;

		std::vector<D3D12_RESOURCE_BARRIER> barriers;
		bool uavPending = false; // storage written since the last barrier between storage writes

		// What the replay of a list has set. As on Vulkan a draw and a dispatch each have their own pipeline and sets (a
		// point each: 0 graphics, 1 compute); the push constants are one.
		struct Replay {
			struct Point {
				uint32_t pipeline = UINT32_MAX;
				std::array<std::shared_ptr<const D3DCommon::Bindings>, d12::kMaxSets> sets{};
				std::array<std::vector<D3DCommon::DynamicOffset>, d12::kMaxSets> dynamic{};
				bool bindsDirty = true;
				bool pushDirty = true;
				ID3D12RootSignature* root = nullptr;
				// What its tables hold, put in their states before each draw or dispatch: (texture?, id, uav?, level).
				struct Use {
					bool texture = false;
					bool uav = false;
					uint32_t id = 0;
					uint32_t level = 0;
				};
				std::vector<Use> uses;
				bool writes = false; // its tables hold storage it writes
			};
			std::array<Point, 2> point{};
			std::array<uint8_t, d12::kPushBytes> push{};
			struct Vertex {
				BufferHandle buffer;
				uint32_t offset = 0;
			};
			std::array<Vertex, d12::kMaxVertexBuffers> vertex{};
			BufferHandle index;
			IndexType indexType = IndexType::Uint16;
			uint32_t indexOffset = 0;
			bool vertexDirty = true;
			bool inPass = false;
			uint32_t framebuffer = UINT32_MAX;
			// The pass begun's render pass, and the area it covers (whole: all of the framebuffer).
			RenderPassHandle renderPass{};
			D3D12_RECT passArea{};
			bool passWhole = true;
			int passWidth = 1;
			int passHeight = 1;
			D3D12_RECT scissor{};
			std::array<float, 3> bias{};
			std::array<float, 3> biasSet{}; // what the list was last told (dynamicDepthBias)
			bool biasSetValid = false;
			d12::PsoKey target{};       // the pass's targets
			ID3D12PipelineState* pso = nullptr;
			D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
			uint32_t stencilRef = UINT32_MAX;
			int32_t baseVertex = INT_MIN;
			uint32_t baseInstance = 0;
			// The pass's attachments (texture id, subresource): left in their target states while it lasts.
			std::vector<std::pair<uint32_t, UINT>> attachments;
		} r;

		// D3D12RHI.cpp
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

		bool createDevice();
		// What every frame stands on: false at the first that could not be made, the rest not tried.
		bool createFixedObjects();
		void drainMessages();
		void checkHr(HRESULT hr, const char* what);
		void beginList();
		uint64_t executeList();
		// A list begun, `into` made the first time, on an allocator of `from` whose lists `done` is past or a new one.
		bool openList(D3D12_COMMAND_LIST_TYPE type, std::deque<Allocator>& from, ID3D12Fence* done, d12::ComPtr<ID3D12GraphicsCommandList>& into,
			d12::ComPtr<ID3D12CommandAllocator>& allocator);
		void waitFence(uint64_t value);
		void waitIdle();
		void collect();
		void retire(d12::ComPtr<IUnknown> object);
		void flush();
		bool ensureSwapchain(const RhiSurface& surface);
		void releaseSwapchainBuffers();
		void beginFrameTiming();
		void markGpu(const char* label, bool endsPass);
		void endFrameTiming();
		void readTiming();
		ID3D12PipelineState* blitPso(int kind, DXGI_FORMAT format, uint32_t samples);
		void drawFullscreen(D3D12_CPU_DESCRIPTOR_HANDLE srv, int kind, DXGI_FORMAT format, bool flip, bool linear, uint32_t width, uint32_t height);
		D3D12_GPU_DESCRIPTOR_HANDLE gpuView(size_t slot) const;
		D3D12_CPU_DESCRIPTOR_HANDLE gpuViewCpu(size_t slot) const;
		D3D12_GPU_DESCRIPTOR_HANDLE gpuSampler(uint32_t slot) const;
		D3D12_CPU_DESCRIPTOR_HANDLE gpuSamplerCpu(uint32_t slot) const;
		size_t allocViews(uint32_t count);

		// D3D12RHIResources.cpp
		d12::Staged stage(size_t size, size_t align, bool inReplay);
		bool makeUpload(size_t size, d12::UploadBuffer& out) const;
		bool makeBuffer(const BufferDesc& desc, d12::Buffer& out);
		void writeBufferSrv(D3D12_CPU_DESCRIPTOR_HANDLE at, const d12::Buffer& buffer, size_t offset, size_t bytes) const;
		void writeBufferUav(D3D12_CPU_DESCRIPTOR_HANDLE at, const d12::Buffer& buffer, size_t offset, size_t bytes) const;
		D3D12_CPU_DESCRIPTOR_HANDLE textureUav(d12::Texture& texture, uint32_t level);
		void writeBuffer(d12::Buffer& buffer, size_t offset, size_t size, const void* data);
		void gpuWrote(uint32_t id);
		// The buffer's readback copy, made the first time: false when it cannot be.
		bool ensureReadback(d12::Buffer& buffer);
		void destroyBufferNow(uint32_t id);
		void destroyTextureNow(uint32_t id);
		// Any thread: the device alone.
		bool makeTexture(const TextureDesc& desc, bool renderable, d12::Texture& out) const;
		bool makeTextureViews(d12::Texture& texture);
		// Texels of w x h at (x, y) of a level and layer (a volume's `slices` from `layer`): staged and copied there.
		void uploadImage(d12::Texture& texture, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
			uint32_t slices, const void* data);
		// The copy of texels laid out by `footprint` at `offset` of `source` into a level and layer, recorded.
		void copyImage(d12::Texture& texture, uint32_t level, uint32_t layer, uint32_t x, uint32_t y,
			const D3D12_SUBRESOURCE_FOOTPRINT& footprint, ID3D12Resource* source, uint64_t offset);
		// Off the device's thread: `size` bytes at `align` of the arena, empty when there is no memory for them (said).
		UploadArena::Slice stageOffThread(size_t size, size_t align);
		// The device's thread: the copies of a write asked off it, from its slice, recorded; the slice given back.
		void copyBufferFrom(uint32_t id, size_t offset, const UploadArena::Slice& slice);
		void copyImageFrom(uint32_t id, uint32_t level, uint32_t layer, uint32_t x, uint32_t y,
			const D3D12_SUBRESOURCE_FOOTPRINT& footprint, const UploadArena::Slice& slice);
		// The footprint of w x h x slices texels of the texture as Direct3D copies them, and its bytes.
		D3D12_SUBRESOURCE_FOOTPRINT footprintOf(const d12::Texture& texture, uint32_t w, uint32_t h, uint32_t slices) const;
		void writeTexels(const d12::Texture& texture, const void* data, uint32_t w, uint32_t h, uint32_t slices,
			const D3D12_SUBRESOURCE_FOOTPRINT& footprint, uint8_t* out) const;
		BufferHandle makeTransientBuffer(size_t size);
		void initTexture(d12::Texture& texture);
		// Any thread: `levels` (each level's texels of the first layer, a volume's whole slices) laid out for `texture`.
		bool layOut(const d12::Texture& texture, const std::vector<const void*>& levels, d12::LaidOut& out) const;
		// The device's thread: the copies recorded into the open list, the upload kept until that list is done.
		void copyLaidOut(d12::Texture& texture, d12::LaidOut& laidOut);
		void generateMips(d12::Texture& texture);
		uint32_t samplerTable(const std::vector<uint32_t>& serials, const std::vector<D3D12_CPU_DESCRIPTOR_HANDLE>& cpu);

		// D3D12RHICommands.cpp
		bool buildPipeline(d12::Pipeline& pipeline);
		ID3D12PipelineState* psoFor(d12::Pipeline& pipeline);
		void replay(D3DCommon::CommandList& list);
		// The commands of a list, from nothing bound.
		void replayCommands(D3DCommon::CommandList& list);
		// A forked list on the other queue, after all recorded so far and beside what follows; in place where it has no
		// list to be recorded into. And the drawing past it.
		void replayBeside(D3DCommon::CommandList& list);
		void joinBeside();
		// A subresource as the forked list wants it: moved there by the drawing's list before it, or by itself once written.
		void besideState(d12::Texture& texture, D3D12_RESOURCE_STATES state, UINT sub);
		void flushAhead();
		// The drawing's use of what the forked list has, said once: `alone` where it needs the resource to itself.
		static void noticeBeside(d12::BesideUse use, bool alone, bool& warned, const char* name);
		// Nothing bound, no pass begun: what a list starts from.
		void startReplay();
		void bufferState(d12::Buffer& buffer, D3D12_RESOURCE_STATES state);
		void textureState(d12::Texture& texture, D3D12_RESOURCE_STATES state, uint32_t firstLevel = 0, uint32_t levelCount = UINT32_MAX,
			uint32_t firstLayer = 0, uint32_t layerCount = UINT32_MAX);
		void rawState(ID3D12Resource* resource, D3D12_RESOURCE_STATES& current, D3D12_RESOURCE_STATES wanted);
		// Where an indirect command reads its arguments (a draw's records and count, a dispatch's counts): `from` and `at`
		// set by argumentsApart, which puts each in its state.
		struct ArgumentsRead {
			uint32_t id = 0;
			d12::Buffer* buffer = nullptr;
			uint64_t offset = 0;
			uint64_t bytes = 0;
			ID3D12Resource* from = nullptr;
			uint64_t at = 0;
		};
		void argumentsApart(bool compute, ArgumentsRead* reads, size_t count);
		void uavBarrier();
		void flushBarriers();
		void endPass();
		d12::Pipeline* bound(bool compute);
		bool applyBinds(bool compute);
		void applyUses(bool compute);
		bool prepareDraw();
		void applyVertexInfo(int32_t baseVertex, uint32_t baseInstance);
		void execBeginPass(const D3DCommon::CmdBeginPass& cmd);
		void execBlit(const D3DCommon::CmdBlit& cmd);
		void execDrawIndirect(const D3DCommon::CmdDrawIndirect& cmd);
		void execDispatch(const D3DCommon::CmdDispatch& cmd);
		// Whether a draw can run: a live graphics pipeline bound, inside a pass; said and dropped where not.
		bool drawReady(const char* command);
		// False, said, where the index buffer is bound at an offset: an indexed indirect draw takes indices from the
		// buffer's start on every backend (cmdBindIndexBuffer).
		bool indexedIndirectAllowed(const char* command) const;
		// The pass's attachments it does not care about (AttachmentLoadOp/StoreOp::DontCare) let go of: at its start those
		// it does not load, at its end those it does not keep.
		void discardAttachments(bool atEnd);
		void execCopyBuffer(const D3DCommon::CmdCopyBuffer& cmd);
		void execCopyTexture(const D3DCommon::CmdCopyTexture& cmd);
		void resetReplayState();
		UINT subresource(const d12::Texture& texture, uint32_t level, uint32_t layer, uint32_t plane = 0) const {
			return level + layer * texture.levels + plane * texture.levels * texture.layers;
		}
	};
}
#endif

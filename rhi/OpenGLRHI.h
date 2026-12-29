#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <rhi/RenderHardwareInterface.h>
#include <rhi/DeviceMailbox.h>
#include <rhi/HandlePool.h>
#include <rhi/UploadArena.h>
#include <rhi/SpirvReflect.h>

namespace SFE::Render
{
	using GLenum = unsigned int;
	using GLuint = unsigned int;
	using GLint = int;
	using GLbitfield = unsigned int;

	struct GLTexture { unsigned id = 0; TextureDesc desc{}; uint32_t generation = 0; bool live = false; };
	struct GLSampler { unsigned id = 0; SamplerDesc desc{}; uint32_t generation = 0; bool live = false; };
	struct GLFramebuffer { unsigned id = 0; FramebufferDesc desc{}; uint32_t generation = 0; bool live = false; };
	// mapped: one the CPU reads back (CpuAccess Read or ReadWrite) lives in the host's memory, mapped for good. writing: the
	// upload slice a map for writing hands out, copied into the buffer as it is unmapped.
	struct GLBuffer {
		unsigned id = 0;
		GLenum target = 0;
		BufferDesc desc{};
		uint32_t generation = 0;
		bool live = false;
		void* mapped = nullptr;
		UploadArena::Slice writing{};
	};
	// resources and pushBlock: what its text binds, by name, set and binding, from the SPIR-V the same text makes (as Vulkan
	// and Direct3D compile it): how a program made of it finds each in the pipeline's units (bindUnits).
	struct GLShaderModule {
		GLuint id = 0;
		ShaderModuleDesc desc{}; // its source let go of once compiled
		uint64_t text = 0;       // shaderTextKey of it
		std::vector<SpirvResource> resources;
		std::string pushBlock;
		// What the driver is given: the source as glslForOpenGl writes it back, only what the stage uses declared. Empty once
		// it was given.
		std::string driverText;
		uint32_t generation = 0;
		bool live = false;
	};

	// OpenGL's own numbers for a pipeline's descriptors (bindUnits): every binding of its sets, in set order and then by
	// binding number, takes the next unit of its kind -- uniform buffers, storage buffers, textures, storage images each
	// counted apart, an array one an element -- so two sets with the same binding numbers are apart, and two pipelines
	// whose layouts are alike up to a set give that set the same units (Vulkan's "compatible").
	inline constexpr uint32_t kGLMaxSets = 8;
	struct GLBindingUnits {
		std::array<std::vector<int32_t>, kGLMaxSets> unit; // by set, then binding number; -1 where none
		int32_t of(const uint32_t set, const uint32_t binding) const {
			return set < kGLMaxSets && binding < unit[set].size() ? unit[set][binding] : -1;
		}
	};
	struct GLRenderPass
	{
		RenderPassDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};
	struct GLDescriptorSetLayout
	{
		DescriptorSetLayoutDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct GLGraphicsPipeline
	{
		GLuint programId = 0;
		GLuint vaoId = 0;
		const char* label = nullptr; // in the GPU's spans (pipelineLabel)

		// кешируем GL-формы состояний
		GLenum primitiveGL;
		GLenum cullModeGL = 0;          // 0 = no cull
		GLenum frontFaceGL;
		GLenum fillModeGL;
		GLenum depthFuncGL;
		uint32_t patchControlPoints = 0;

		bool  depthTestEnabled = true;
		bool  depthWriteEnabled = true;

		bool  blendEnabled = false;
		GLenum blendSrcGL;
		GLenum blendDstGL;
		GLenum blendSrcAlphaGL;
		GLenum blendDstAlphaGL;

		GraphicsPipelineDesc desc; // опционально — для дебага / реконфига
		bool isCompute = false;
		ShaderModuleHandle computeShader{}; // what a compute pipeline was linked from, to link it again
		// Its sets' layouts as they were when it was asked for (a compute pipeline's too), and the units they take.
		std::vector<DescriptorSetLayoutDesc> setLayouts;
		GLBindingUnits units;

		std::unordered_map<std::string, GLint> uniformLocations;
		uint32_t generation = 0;
		bool live = false;
	};

	struct GLDescriptorBindingData
	{
		uint32_t binding = 0;
		DescriptorType type;
		std::vector<DescriptorBufferInfo> buffers;
		std::vector<DescriptorImageInfo>  images;
	};

	using GLDescriptorBindings = std::vector<GLDescriptorBindingData>;

	struct GLDescriptorSet
	{
		DescriptorSetLayoutDesc layout{};
		// Shared with the binds recorded from it: a bind keeps the contents it saw, and a later write copies
		// them first instead of every bind copying them.
		std::shared_ptr<GLDescriptorBindings> bindings = std::make_shared<GLDescriptorBindings>();
		uint32_t generation = 0;
		bool live = false;
	};

	struct CmdBeginRenderPass {
		RenderPassBeginInfo info{};
		RhiVec4 clearColors[8]{};
		float clearDepth = 1.f;
		uint8_t clearStencil = 0;
		uint8_t overrideColorCount = 0;
		bool hasOverrideDepth = false;
		bool hasOverrideStencil = false;
	};
	struct CmdEndRenderPass {};
	struct CmdBindPipeline { PipelineHandle pipeline; };
	struct CmdBindVertexBuffer { uint32_t slot = 0; BufferHandle handle; uint32_t offset = 0; };
	struct CmdBindIndexBuffer { BufferHandle handle; IndexType type = IndexType::Uint16; uint32_t offset = 0; };
	struct CmdBindDescriptorSets {
		static constexpr size_t kMaxSets = kGLMaxSets;
		static constexpr size_t kMaxDynamic = 16;
		std::array<std::shared_ptr<const GLDescriptorBindings>, kMaxSets> sets{};
		uint8_t setCount = 0;
		uint8_t firstSet = 0;
		PipelineHandle layout{}; // whose units they take; the one bound when it is replayed if empty
		// Dynamic offsets by set and binding number, applied when the bind is replayed.
		struct DynamicOffset { uint8_t set = 0; uint32_t binding = 0; uint32_t element = 0; uint32_t offset = 0; };
		std::array<DynamicOffset, kMaxDynamic> dynamic{};
		uint8_t dynamicCount = 0;
	};
	struct CmdPushConstants { uint32_t offset = 0; uint32_t size = 0; }; // into GLCommandList::pushData
	struct CmdDraw { uint32_t vertexCount = 0, instanceCount = 1, firstVertex = 0, firstInstance = 0; };
	struct CmdDrawIndexed { uint32_t indexCount = 0, instanceCount = 1, firstIndex = 0; int32_t vertexOffset = 0; uint32_t firstInstance = 0; };
	struct CmdDrawIndirect { BufferHandle buffer; size_t offset = 0; uint32_t drawCount = 1; uint32_t stride = 16; };
	struct CmdDrawIndexedIndirect { BufferHandle buffer; size_t offset = 0; uint32_t drawCount = 1; uint32_t stride = 20; };
	struct CmdDrawIndexedIndirectCount { BufferHandle buffer; size_t offset = 0; BufferHandle countBuffer; size_t countOffset = 0; uint32_t maxDrawCount = 0; uint32_t stride = 20; };
	struct CmdDispatch { uint32_t groupCountX = 1, groupCountY = 1, groupCountZ = 1; };
	struct CmdDispatchIndirect { BufferHandle buffer; size_t offset = 0; };
	struct CmdBlit { FramebufferHandle src; FramebufferHandle dst; BlitMask mask = BlitMask::Color; BlitFilter filter = BlitFilter::Nearest; };
	struct CmdSetScissor { int32_t x = 0, y = 0; uint32_t width = 0, height = 0; };
	struct CmdSetDepthBias { float constant = 0.f, slope = 0.f, clamp = 0.f; };
	struct CmdPipelineBarrier { PipelineBarrier barrier; };
	struct CmdGpuMark { const char* label = nullptr; bool endsPass = false; };
	struct CmdCopyBuffer { BufferHandle src; BufferHandle dst; size_t srcOffset = 0, dstOffset = 0, size = 0; };
	struct CmdCopyTexture { TextureHandle src; TextureHandle dst; std::vector<TextureCopy> copies; };

	using GLCommand = std::variant<
		CmdBeginRenderPass,
		CmdEndRenderPass,
		CmdBindPipeline,
		CmdBindVertexBuffer,
		CmdBindIndexBuffer,
		CmdBindDescriptorSets,
		CmdPushConstants,
		CmdDraw,
		CmdDrawIndexed,
		CmdDrawIndirect,
		CmdDrawIndexedIndirect,
		CmdDrawIndexedIndirectCount,
		CmdDispatch,
		CmdDispatchIndirect,
		CmdBlit,
		CmdSetScissor,
		CmdSetDepthBias,
		CmdPipelineBarrier,
		CmdGpuMark,
		CmdCopyBuffer,
		CmdCopyTexture
	>;

	struct GLCommandList
	{
		CommandListType type{};
		bool recording = false;
		uint32_t generation = 0;
		bool live = false;
		std::vector<GLCommand> commands;
		std::vector<uint8_t> pushData;
	};

	class OpenGLRHI : public RenderHardwareInterface
	{
	public:
		[[nodiscard]] bool init() override;
		void cleanup() override;
		void waitIdle() override;
		GraphicsBackend backend() const override { return GraphicsBackend::OpenGL; }
		// What other threads asked done; nothing to wait for: the driver holds back a frame's writes until the GPU is done
		// with what they replace.
		void beginFrame() override;
		uint32_t frameInFlight() const override { return mFrameSlot; }
		uint32_t framesInFlight() const override { return kFramesInFlight; }

		void updateTexture(TextureHandle tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt, const void* data, uint32_t mip, uint32_t layer) override;
		void updateCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const void* data) override;
		uint64_t getNativeTextureId(TextureHandle tex) const override;

		ShaderModuleHandle createShaderModule(const ShaderModuleDesc& desc) override;
		void destroyShaderModule(ShaderModuleHandle handle) override;

		FramebufferHandle createFramebuffer(const FramebufferDesc& desc) override;
		void destroyFramebuffer(FramebufferHandle framebuffer) override;

		TextureHandle createTexture(const TextureDesc& desc, const void* data) override;
		void destroyTexture(TextureHandle texture) override;
		void exchangeTextures(TextureHandle texture, TextureHandle other) override;

		SamplerHandle createSampler(const SamplerDesc& desc) override;
		void destroySampler(SamplerHandle sampler) override;

		BufferHandle createBuffer(const BufferDesc& desc, const void* initialData) override;
		void destroyBuffer(BufferHandle handle) override;
		void updateBuffer(BufferHandle handle, size_t offset, size_t size, const void* data) override;
		void* mapBuffer(BufferHandle handle, MapMode mode) override;
		void unmapBuffer(BufferHandle handle) override;
		TransientAllocation allocTransient(size_t size) override;

		PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc& desc) override;
		PipelineHandle createComputePipeline(const ComputePipelineDesc& desc) override;
		size_t reloadShaders() override;
		// A program linked from modules, its uniform blocks bound where the engine puts them; 0 when it does not link.
		GLuint linkProgram(const std::vector<ShaderModuleHandle>& modules, bool compute);
		void destroyGraphicsPipeline(PipelineHandle pipeline) override;
	protected:
		bool readTexture(TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer) override;
	private:
		// Ids carry the slot's generation, as every backend's do (HandlePool): a cache keyed by id -- a framebuffer over a
		// texture, a descriptor written with it -- must not take the object that reuses a destroyed one's slot for it.
		template<typename T>
		static T* getLive(const HandlePool<T>& pool, uint32_t id) {
			return pool.get(id);
		}

		HandlePool<GLTexture> textures;
		HandlePool<GLSampler> samplers;
		HandlePool<GLFramebuffer> framebuffers;

		HandlePool<GLBuffer> m_buffers;
		HandlePool<GLShaderModule> m_shaders;
		HandlePool<GLGraphicsPipeline> m_pipelines;

		IndexType m_currentIndexType = IndexType::Uint16;
		uint32_t m_currentIndexOffset = 0;
		GLenum m_currentPrimitive;
		// The two points a list binds at, as on every backend: graphics (0) and compute (1), each with its pipeline and
		// its sets, one apart from the other. OpenGL has one program and one set of units: what a draw or a dispatch
		// needs of its point is put on them as it runs (drawPipeline) -- its pipeline's state, then its sets, read by that
		// pipeline's layout as every backend reads them at a draw: all of them where the units hold another pipeline's,
		// else those bound since.
		struct BoundSet {
			std::shared_ptr<const GLDescriptorBindings> bindings;
			uint32_t number = 0;     // its set index
			std::array<CmdBindDescriptorSets::DynamicOffset, CmdBindDescriptorSets::kMaxDynamic> dynamic{};
			uint8_t dynamicCount = 0;
		};
		struct BindPoint {
			PipelineHandle pipeline{};
			std::array<BoundSet, kGLMaxSets> sets{};
			uint32_t dirtySets = 0; // bits of the sets not on the units yet
		};
		std::array<BindPoint, 2> m_points{};
		int m_lastPoint = 0;              // the point of the pipeline bound last: where sets go with no layout given
		PipelineHandle m_unitsPipeline;   // whose layout the sets on the units were put there by
		PipelineHandle m_appliedPipeline; // whose program and state GL has
		void applyPipelineState(const GLGraphicsPipeline& gp);
		void applySet(const BoundSet& set, const GLGraphicsPipeline& pipeline);
		// Vertex and index buffers as a list binds them, by binding number, bound whatever pipeline is bound before or
		// after: put on the pipeline's vertex array as a draw needs them (applyVertexInput). A list starts with none.
		static constexpr uint32_t kMaxVertexBindings = 16;
		struct VertexBind { BufferHandle buffer; uint32_t offset = 0; };
		std::array<VertexBind, kMaxVertexBindings> m_vertexBinds{};
		BufferHandle m_indexBuffer{};
		bool m_vertexInputDirty = true;
		GLuint m_vertexInputVao = 0; // the vertex array they were last put on
		void resetBound();
		// The pipeline a draw or a dispatch runs with, its vertex input put on its vertex array; nullptr, said, where none
		// live is bound or it is of the other kind.
		const GLGraphicsPipeline* drawPipeline(const char* command, bool compute);
		bool indexedIndirectAllowed(const char* command) const;
		// Where its program finds each descriptor and its push constants: the units of its sets, each resource of its
		// modules moved to its unit by name. False, said, where they are past what the device has.
		bool bindUnits(GLGraphicsPipeline& pipeline, const std::vector<ShaderModuleHandle>& modules);
		// What `module`'s text binds, from the SPIR-V the same text makes.
		void reflectModule(GLShaderModule& module) const;
		// The device's units, read as the context is made: the push constants take the last uniform buffer one, the pixel
		// cost view's buffer kPixelCostBinding.
		int32_t m_maxUniformUnits = 0;
		int32_t m_maxStorageUnits = 0;
		int32_t m_maxTextureUnits = 0;
		int32_t m_maxImageUnits = 0;
		HandlePool<GLRenderPass> m_renderPasses;

		HandlePool<GLDescriptorSet> m_descriptorSets;
		HandlePool<GLDescriptorSetLayout> m_descriptorSetLayouts;
		HandlePool<GLCommandList> m_commandLists;
		CommandListHandle m_openCommandList{};

		// The thread rule (RenderHardwareInterface, "Threads"): GL is its context's, and the context the device's thread's,
		// so what another thread asks is done there -- made, written, let go of -- in the order asked, before the next list
		// it begins. An object is stored at once, its GL name 0 until then. A write's bytes go once into an upload chunk, a
		// buffer mapped for good, by the thread that asks; the device's thread copies from it on the GPU. Texels written on
		// the device's thread go the same way: from the CPU's memory GL copies them in step with drawing.
		DeviceMailbox m_mailbox;
		std::unique_ptr<UploadArena> m_uploads;
		// Each chunk given back is done with once the GPU is past the fence after its copies: the marks' fences in order.
		struct UploadFence { uint64_t mark = 0; void* sync = nullptr; };
		std::vector<UploadFence> m_uploadFences;
		uint64_t m_uploadMarks = 0;
		bool m_uploadsGiven = false; // given back since the last fence
		// `call` done on the device's thread: here, after what was asked before, or asked of it.
		void onDevice(std::function<void()> call);
		// `bytes` copied into an upload slice; an empty one where none could be had (said).
		UploadArena::Slice stage(const void* bytes, size_t size, const char* what);
		// A slice's copies issued: let go of once the GPU is past the next fence.
		void giveBack(const UploadArena::Slice& slice);
		// A fence after what was given back; chunks the GPU is done with taken from again.
		void fenceUploads();
		// What other threads asked done, and a fence after its copies: also where no frame is (the load), so upload chunks
		// are taken again there too.
		void drainAsked();
		bool makeUploadChunk(size_t size, UploadArena::Chunk& out);
		void freeUploadChunk(UploadArena::Chunk& chunk);
		// What createTexture, a write and a buffer made off the device's thread do there.
		void makeTexture(GLTexture& texture, const UploadArena::Slice& texels);
		void writeTexture(TextureHandle handle, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt,
			const UploadArena::Slice& texels, uint32_t mip, uint32_t layer);
		void writeCubeFace(TextureHandle handle, uint32_t face, uint32_t mip, const UploadArena::Slice& texels);
		void makeBuffer(GLBuffer& buffer, const void* data, const UploadArena::Slice& staged);
		bool makeSampler(GLSampler& sampler);
		bool makeShaderModule(GLShaderModule& module);
		bool makeGraphicsPipeline(GLGraphicsPipeline& pipeline);
		bool makeComputePipeline(GLGraphicsPipeline& pipeline);
		bool makeFramebuffer(GLFramebuffer& framebuffer);
		void releaseTexture(TextureHandle texture);
		void releaseSampler(SamplerHandle sampler);
		void releaseShaderModule(ShaderModuleHandle handle);
		void releasePipeline(PipelineHandle pipeline);
		void releaseFramebuffer(FramebufferHandle framebuffer);
		void releaseBuffer(BufferHandle handle);
		void writeDescriptors(const std::vector<WriteDescriptor>& writes);

		// allocTransient, by the single-copy rule: what the caller writes goes once into upload memory, pieces of it laid
		// at the transient buffer's offsets, copied into it on the GPU before the list that reads it is replayed. A
		// replayed list has issued its commands, and a copy issued after them waits for them, so the region is reused
		// from the start after every submit. One that does not fit gets a buffer of its own until the submit.
		static constexpr size_t kTransientPiece = size_t{ 256 } << 10;
		struct TransientPiece {
			UploadArena::Slice slice;
			size_t at = 0;   // where it is laid in the transient buffer
			size_t used = 0; // how much of it allocations took
		};
		struct TransientOverflow {
			BufferHandle buffer;
			UploadArena::Slice slice;
		};
		BufferHandle m_transientBuffer{};
		size_t m_transientCapacity = 0;
		std::vector<TransientPiece> m_transientPieces;
		size_t m_transientUsed = 0;
		size_t m_transientPeak = 0;
		size_t m_transientAlign = 16;
		std::vector<TransientOverflow> m_transientOverflow;
		// Buffers destroyed while a list was open, destroyed after its submit.
		std::vector<uint32_t> m_pendingBufferDestroys;
		// A submitted list's storage, handed to the next one so recording does not grow it from empty every frame.
		std::vector<GLCommand> m_spareCommands;
		const GLCommandList* m_replayingList = nullptr; // for commands that refer to the list's own storage
		// A storage image bound (DescriptorType::StorageImage) in the list being replayed: each dispatch's writes are made
		// visible to whatever reads them after (execDispatch).
		bool m_storageImagesBound = false;
		// The pixel cost view's buffer and its regions (setPixelCost): a region bound as each render pass begins.
		BufferHandle m_pixelCostBuffer{};
		std::vector<PixelCostRegion> m_pixelCostRegions;
		// The render pass being replayed, begun as asked: its attachments' DontCare ops invalidate them over its area. A
		// draw outside one is dropped, as on every backend.
		bool m_passActive = false;
		GLuint m_passFramebuffer = 0;
		RenderPassDesc m_passDesc{};
		RhiRect m_passArea{};
		void invalidateAttachments(bool atStart);
		// GL_ARB_shader_clock, looked for as the context is made.
		bool m_shaderClock = false;
		// The pipelines asked for off the context's thread, Pending until made there, then whether they were
		// (pipelineMade); one made at once is Made and not kept. Written where the context is, read on any thread.
		mutable std::mutex m_madeMutex;
		std::unordered_map<uint32_t, PipelineMade> m_made;
		void setMade(uint32_t id, PipelineMade made);
		std::vector<uint8_t> m_sparePushData;
		void uploadTransient();
		void resetTransient();

		bool m_inited = false;
		std::string m_deviceName;
		uint64_t m_deviceMemory = 0; // GpuMemory::device, where the driver tells it
		// The GPU's time by frames, as every backend's (lastGpuMs): a timestamp as the frame's first list starts and one
		// as each ends, the frame closed by present. A ring of frames, not a pair: the driver runs frames behind -- as many
		// as it queues while the GPU is the slower -- so a frame is read once the GPU is past it, never waited for.
		// cmdGpuMark's timestamps go with their frame's.
		static constexpr int kGpuFrames = 8;
		struct GpuFrame {
			GLuint start = 0;
			GLuint end = 0;
			GLuint marks[kMaxGpuMarks]{};
			GpuMarkLabel labels[kMaxGpuMarks]{};
			uint32_t markCount = 0;
			bool issued = false; // closed, not read yet
		};
		GpuFrame mGpuFrames[kGpuFrames]{};
		int mGpuFrameWrite = 0;
		bool mGpuFrameOpen = false;
		double mLastGpuMs = 0.0;
		void closeGpuFrame();
		TextureHandle m_presentBlitTexture{};
		// Frames in flight, as on every other backend: a fence (GLsync) after each presented frame, the one of the slot
		// waited for as its frame begins (beginFrame; by present where no frame was begun). So what a frame wrote is done
		// when its slot comes round, a buffer read back included, and the CPU runs no further ahead of the GPU, a hidden
		// window's included, which nothing swaps.
		static constexpr uint32_t kFramesInFlight = 2;
		void* mFrameFences[kFramesInFlight]{};
		uint32_t mFrameSlot = 0;
		void waitFrameSlot();
		// A hidden window whose context shares objects with the main one: upload chunks made off the device's thread.
		GLFWwindow* m_uploadContext = nullptr;
		std::mutex m_uploadContextMutex;
		bool m_uploadContextDebug = false;
		GLuint m_presentReadGlFbo = 0;
		uint32_t m_presentReadTexId = UINT32_MAX;



		GLuint m_prevFramebuffer = 0; // для сохранения/восстановления FBO в begin/endRenderPass
		// What a texture is read with where no sampler is given (DescriptorImageInfo::sampler): linear between texels and
		// levels, clamped to the edge; an integer texture, which no device filters, by its nearest texel.
		GLuint m_defaultSampler = 0;
		GLuint m_defaultIntegerSampler = 0;
		GLuint m_pushConstantUBO = 0; // constant buffer for push constants emulation
		GLuint m_pushConstantPos = 0; // the push constants' uniform buffer unit: the device's last (bindUnits)
		int m_currentPassHeight = 0;

		GLenum toGLBufferTarget(BufferUsage usage) const;
		GLenum toGLAccessFlags(CpuAccess access) const;
		GLbitfield toGLMapFlags(MapMode mode, CpuAccess access) const;
		GLenum toGLType(VertexFormat f) const;
		GLint  toGLSize(VertexFormat f) const;

		GLCommandList* recordingList(CommandListHandle cmd);
		void executeCommand(const GLCommand& command);
		void execBeginRenderPass(const CmdBeginRenderPass& cmd);
		void execEndRenderPass();
		void execBindPipeline(PipelineHandle pipeline);
		void execBindVertexBuffer(uint32_t slot, BufferHandle handle, uint32_t offset);
		void execBindIndexBuffer(BufferHandle handle, IndexType type, uint32_t offset);
		void execDraw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance);
		void execDrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
		void execDrawIndirect(BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride);
		void execDrawIndexedIndirect(BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride);
		void execDrawIndexedIndirectCount(BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride);
		void execDispatch(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ);
		void execDispatchIndirect(BufferHandle buffer, size_t offset);
		void execPushConstants(const void* data, uint32_t size);
		void execBlit(FramebufferHandle src, FramebufferHandle dst, BlitMask mask, BlitFilter filter);
		void execSetScissor(int32_t x, int32_t y, uint32_t width, uint32_t height);
		void execSetDepthBias(float constant, float slope, float clamp);
		void execBindDescriptorSets(const CmdBindDescriptorSets& bind);
		void execUpdateBuffer(BufferHandle handle, size_t offset, size_t size, const void* data);
		void execCopyBuffer(const CmdCopyBuffer& copy);
		void execCopyTexture(const CmdCopyTexture& copy);
		void execPipelineBarrier(const PipelineBarrier& barrier);

	public:
		RenderPassHandle createRenderPass(const RenderPassDesc& desc) override;
		void destroyRenderPass(RenderPassHandle renderPass) override;

		CommandListHandle beginCommandList(CommandListType type) override;
		void endCommandList(CommandListHandle cmd) override;
		void submit(CommandListHandle list) override;
		void present() override;
		void setPresentBlitSource(TextureHandle texture, SamplerHandle sampler) override;
		void setPixelCost(BufferHandle buffer, const std::vector<PixelCostRegion>& regions) override;
		bool shaderClock() const override { return m_shaderClock; }
		PipelineMade pipelineMade(PipelineHandle pipeline) const override;
		double lastGpuMs() const override { return mLastGpuMs; }
		bool timesGpu() const override { return mGpuFrames[0].start != 0; }
		void writeGpuMark(CommandListHandle cmd, const char* label, bool endsPass) override;
		const char* deviceName() const override { return m_deviceName.c_str(); }
		GpuMemory gpuMemory() const override {
			auto memory = RenderHardwareInterface::gpuMemory();
			memory.device = m_deviceMemory;
			return memory;
		}
		TextureHandle presentSourceTexture() const override { return m_presentBlitTexture; }
		void cmdBeginRenderPass(CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) override;
		void cmdEndRenderPass(CommandListHandle cmd) override;
		void cmdBindPipeline(CommandListHandle cmd, PipelineHandle pipeline) override;
		void cmdBindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle handle, uint32_t offset) override;
		void cmdBindIndexBuffer(CommandListHandle cmd, BufferHandle handle, IndexType type, uint32_t offset) override;
		void cmdDraw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) override;
		void cmdDrawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) override;
		void cmdDrawIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride) override;
		void cmdDrawIndexedIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride) override;
		void cmdDrawIndexedIndirectCount(CommandListHandle cmd, BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride) override;
		void cmdDispatch(CommandListHandle cmd, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) override;
		void cmdDispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset) override;
		void cmdPushConstants(CommandListHandle cmd, PipelineHandle pipeline, ShaderStage stages, const void* data,	uint32_t size) override;
		void cmdBlit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask, BlitFilter filter) override;
		void cmdSetScissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height) override;
		void cmdSetDepthBias(CommandListHandle cmd, float constant, float slope, float clamp) override;
		void cmdPipelineBarrier(CommandListHandle cmd, const PipelineBarrier& barrier) override;
		void cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, size_t offset, size_t size, const void* data) override;
		void cmdCopyBuffer(CommandListHandle cmd, BufferHandle src, BufferHandle dst, size_t srcOffset, size_t dstOffset, size_t size) override;
		void cmdCopyTexture(CommandListHandle cmd, TextureHandle src, TextureHandle dst, const TextureCopy* copies, size_t count) override;

		DescriptorSetLayoutHandle createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) override;
		void destroyDescriptorSetLayout(DescriptorSetLayoutHandle layout) override;
		DescriptorSetHandle allocateDescriptorSet(DescriptorSetLayoutHandle layout) override;
		void freeDescriptorSet(DescriptorSetHandle set) override;
		void updateDescriptorSets(const std::vector<WriteDescriptor>& writes) override;
		void cmdBindDescriptorSets(CommandListHandle cmd, PipelineHandle layout, uint32_t firstSet, const DescriptorSetHandle* sets, uint32_t setCount,
			const uint32_t* dynamicOffsets = nullptr, uint32_t dynamicOffsetCount = 0) override;
	};
}

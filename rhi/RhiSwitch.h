#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <array>
#include <mutex>
#include <unordered_map>
#include <string>
#include <thread>

#include "rhi/GraphicsBackend.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The RHI an engine hands out, whose device can be let go of and made again on another backend while the engine runs
	// (change): every call goes to the device it has now. The device is changed empty: whatever kept something on it has
	// let all of it go first (renderModule/DeviceLife.h), and makes it again on the next one after. To say what was not let
	// go of, the front keeps a book of what is made through it and not destroyed (live). What may be asked from any thread
	// (RenderHardwareInterface, "Threads") waits at a gate while the device changes; what only the device's thread asks
	// -- the recording of lists, a frame's start and end, a map -- does not, that thread being the one that changes it.
	class RhiSwitch final : public RenderHardwareInterface {
	public:
		RhiSwitch(std::unique_ptr<RenderHardwareInterface> backend, RhiHost* host);
		~RhiSwitch() override;

		// What a change came to.
		enum class Change {
			Made,     // the device is on the backend asked for
			Refused,  // nothing changed: the device still held something made through the front
			Back,     // no device on the backend asked for: made again on the one it was on
			NoDevice, // on neither: the None backend, nothing drawn; the application is to close
		};
		// The device let go of and one of `next` made (`next` the backend it is on: made anew there): the device's thread, between frames, nothing recorded or in flight,
		// and the device holding nothing made through the front (live empty; else Refused, `why` naming what it holds).
		// `between` is called before the next device is made -- what must change round it: the window, a context made
		// current -- and says whether it could. One of `next` that cannot be made is given up, and the device made again on
		// the backend it was on, `between` called for that one first; where that cannot be either, the device is the None
		// backend's, so every call has a device to go to (`between` told of None too). `why` says what went wrong.
		Change change(GraphicsBackend next, const std::function<bool(GraphicsBackend)>& between, std::string* why = nullptr);
		// How long the last change took.
		double lastChangeSeconds() const { return m_lastChangeSeconds; }
		// The backend's device behind the front, for what looks into one backend's own (a test's NullRHI); never kept, as
		// it is another after a change.
		RenderHardwareInterface* device() const { return m_backend.get(); }
		// What is made through the front and not destroyed, each as "kind name" (its debug name, a shader's path, or its
		// id where it has none), by kind; at most `most` of them, the count of the rest after. Any thread.
		std::vector<std::string> live(size_t most = SIZE_MAX) const;
		// What is made from here on is booked as made by `part` (the part of the engine being made again), until told of
		// another or of none: one left on the device without a name of its own is named by it.
		void makingFor(std::string part);
		std::string making() const;
		// How many are made and not destroyed, of every kind.
		size_t liveCount() const;

	public:

		// The device behind it started; one that does not start is let go of and the None backend's made in its place, so
		// every call has a device to go to, and false is said: the application is to close.
		[[nodiscard]] bool init() override;
		void cleanup() override;
		void waitIdle() override;
		GraphicsBackend backend() const override;
		void setPresentBlitSource(TextureHandle texture, SamplerHandle sampler) override;
		void setPixelCost(BufferHandle buffer, const std::vector<PixelCostRegion>& regions) override;
		bool shaderClock() const override;
		void beginFrame() override;
		uint32_t frameInFlight() const override;
		uint32_t framesInFlight() const override;

		GpuMemory gpuMemory() const override;
		std::vector<TextureGroup> textureGroups() const override;
		std::vector<BufferGroup> bufferGroups() const override;
		std::vector<DriverGroup> driverGroups() const override;
		void bindDeviceThread() override;
		bool onDeviceThread() const override;

		PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc& desc) override;
		PipelineHandle createComputePipeline(const ComputePipelineDesc& desc) override;
		void destroyGraphicsPipeline(PipelineHandle pipeline) override;
		PipelineMade pipelineMade(PipelineHandle pipeline) const override;
		void makeTogether(const std::function<void()>& make) override;
		TextureHandle createTexture(const TextureDesc& desc, const void* data) override;
		TextureHandle createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) override;
		void destroyTexture(TextureHandle texture) override;
		void exchangeTextures(TextureHandle texture, TextureHandle other) override;
		SamplerHandle createSampler(const SamplerDesc& desc) override;
		void destroySampler(SamplerHandle sampler) override;
		ShaderModuleHandle createShaderModule(const ShaderModuleDesc& desc) override;
		void destroyShaderModule(ShaderModuleHandle handle) override;
		size_t reloadShaders() override;
		FramebufferHandle createFramebuffer(const FramebufferDesc& desc) override;
		void destroyFramebuffer(FramebufferHandle framebuffer) override;
		BufferHandle createBuffer(const BufferDesc& desc, const void* initialData) override;
		void destroyBuffer(BufferHandle handle) override;
		void updateBuffer(BufferHandle handle, size_t offset, size_t size, const void* data) override;
		void* mapBuffer(BufferHandle handle, MapMode mode) override;
		void unmapBuffer(BufferHandle handle) override;
		TransientAllocation allocTransient(size_t size) override;
		RenderPassHandle createRenderPass(const RenderPassDesc& desc) override;
		void destroyRenderPass(RenderPassHandle renderPass) override;
		DescriptorSetLayoutHandle createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) override;
		void destroyDescriptorSetLayout(DescriptorSetLayoutHandle layout) override;
		DescriptorSetHandle allocateDescriptorSet(DescriptorSetLayoutHandle layout) override;
		void freeDescriptorSet(DescriptorSetHandle set) override;
		void updateDescriptorSets(const std::vector<WriteDescriptor>& writes) override;

		CommandListHandle beginCommandList(CommandListType type) override;
		void endCommandList(CommandListHandle cmd) override;
		void cmdBeginRenderPass(CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) override;
		void cmdEndRenderPass(CommandListHandle cmd) override;
		bool beginParts(CommandListHandle cmd, uint32_t count, CommandListHandle* parts) override;
		void endPart(CommandListHandle part) override;
		CommandListHandle cmdFork(CommandListHandle cmd) override;
		void cmdJoin(CommandListHandle cmd, CommandListHandle forked) override;
		bool worksBeside() const override;
		void cmdBindPipeline(CommandListHandle cmd, PipelineHandle pipeline) override;
		void cmdBindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle handle, uint32_t offset) override;
		void cmdBindIndexBuffer(CommandListHandle cmd, BufferHandle handle, IndexType type, uint32_t offset) override;
		void cmdBindDescriptorSets(CommandListHandle cmd, PipelineHandle layout, uint32_t firstSet, const DescriptorSetHandle* sets, uint32_t setCount,
			const uint32_t* dynamicOffsets, uint32_t dynamicOffsetCount) override;
		void cmdPushConstants(CommandListHandle cmd, PipelineHandle pipeline, ShaderStage stages, const void* data, uint32_t size) override;
		void cmdDraw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) override;
		void cmdDrawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset,
			uint32_t firstInstance) override;
		void cmdDrawIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride) override;
		void cmdDrawIndexedIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset, uint32_t drawCount, uint32_t stride) override;
		void cmdDrawIndexedIndirectCount(CommandListHandle cmd, BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset,
			uint32_t maxDrawCount, uint32_t stride) override;
		void cmdDispatch(CommandListHandle cmd, uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) override;
		void cmdDispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset) override;
		void cmdBlit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask, BlitFilter filter) override;
		void cmdSetScissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height) override;
		void cmdSetDepthBias(CommandListHandle cmd, float constant, float slope, float clamp) override;
		void cmdPipelineBarrier(CommandListHandle cmd, const PipelineBarrier& barrier) override;
		void cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, size_t offset, size_t size, const void* data) override;
		void cmdCopyBuffer(CommandListHandle cmd, BufferHandle src, BufferHandle dst, size_t srcOffset, size_t dstOffset, size_t size) override;
		void cmdCopyBufferRegions(CommandListHandle cmd, BufferHandle src, BufferHandle dst, const BufferCopy* regions, size_t count) override;
		void cmdCopyTexture(CommandListHandle cmd, TextureHandle src, TextureHandle dst, const TextureCopy* copies, size_t count) override;
		void submit(CommandListHandle list) override;
		void present() override;
		double lastGpuMs() const override;
		bool timesGpu() const override;
		void cmdGpuMark(CommandListHandle cmd, const char* label, bool endsPass) override;
		std::vector<GpuSpan> gpuSpans() const override;
		void setGpuShaderMarks(bool on) override;
		bool gpuShaderMarks() const override;
		void cmdBeginRegion(CommandListHandle cmd, const char* name) override;
		void cmdEndRegion(CommandListHandle cmd) override;
		const char* deviceName() const override;
		uint32_t shadingRateTexel() const override;
		const char* upscaler() const override;
		void useUpscaler(bool on) override;
		bool upscalerReady() const override;
		bool cmdUpscale(CommandListHandle cmd, const UpscaleDesc& desc) override;
		TextureHandle presentSourceTexture() const override;
		void updateTexture(TextureHandle tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt, const void* data, uint32_t mip,
			uint32_t layer) override;
		void updateCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const void* data) override;
		void updateCubeMip(TextureHandle tex, uint32_t mip, const void* packed6Faces, size_t faceBytes) override;
		uint64_t getNativeTextureId(TextureHandle tex) const override;

	protected:
		bool readTexture(TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer) override;
		void writeGpuMark(CommandListHandle cmd, const char* label, bool endsPass) override;

	private:
		// The calls any thread may make go through it: they wait while the device moves. The thread moving it passes.
		class Gate {
		public:
			void enter() const;
			void leave() const;
			// Shut, once every call inside has left.
			void close();
			void open();

		private:
			mutable std::atomic<int32_t> mInside{ 0 };
			mutable std::atomic<bool> mClosed{ false };
			std::atomic<std::thread::id> mCloser{};
		};
		struct Inside {
			explicit Inside(const Gate& gate) : gate(gate) { gate.enter(); }
			~Inside() { gate.leave(); }
			Inside(const Inside&) = delete;
			Inside& operator=(const Inside&) = delete;
			const Gate& gate;
		};

		// A device of `backend` made, bound to this thread and begun.
		std::unique_ptr<RenderHardwareInterface> makeDevice(GraphicsBackend backend) const;
		// The book of what is made: each kind's ids, with their names and how many times each was handed out (a module of
		// a name made again is the same one on some backends).
		enum Kind : uint8_t { Texture, Buffer, Sampler, Pipeline, Pass, Framebuffer, Layout, Set, Module, kKinds };
		struct Entry {
			std::string name;
			std::string maker;
			uint32_t times = 0;
		};
		void made(Kind kind, uint32_t id, std::string name);
		void gone(Kind kind, uint32_t id);
		// A module's name as it was made, for a pipeline's in the book.
		std::string shaderName(ShaderModuleHandle shader) const;

		std::unique_ptr<RenderHardwareInterface> m_backend;
		mutable Gate m_gate;
		double m_lastChangeSeconds = 0.0;
		mutable std::mutex m_bookMutex;
		std::array<std::unordered_map<uint32_t, Entry>, kKinds> m_book;
		std::string m_making;
	};
}

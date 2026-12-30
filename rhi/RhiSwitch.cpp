#include "rhi/RhiSwitch.h"

#include <chrono>

#include "rhi/RhiFactory.h"
#include "rhi/RhiLog.h"

namespace SFE::Render {
	void RhiSwitch::Gate::enter() const {
		for (;;) {
			mInside.fetch_add(1, std::memory_order_seq_cst);
			if (!mClosed.load(std::memory_order_seq_cst) || mCloser.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
				return;
			}
			leave();
			mClosed.wait(true, std::memory_order_seq_cst);
		}
	}

	void RhiSwitch::Gate::leave() const {
		if (mInside.fetch_sub(1, std::memory_order_seq_cst) == 1 && mClosed.load(std::memory_order_seq_cst)) {
			mInside.notify_all();
		}
	}

	void RhiSwitch::Gate::close() {
		mCloser.store(std::this_thread::get_id(), std::memory_order_relaxed);
		mClosed.store(true, std::memory_order_seq_cst);
		for (int32_t inside = mInside.load(std::memory_order_seq_cst); inside != 0; inside = mInside.load(std::memory_order_seq_cst)) {
			mInside.wait(inside, std::memory_order_seq_cst);
		}
	}

	void RhiSwitch::Gate::open() {
		mCloser.store(std::thread::id{}, std::memory_order_relaxed);
		mClosed.store(false, std::memory_order_seq_cst);
		mClosed.notify_all();
	}

	RhiSwitch::RhiSwitch(std::unique_ptr<RenderHardwareInterface> backend, RhiHost* host) : m_backend(std::move(backend)) {
		setHost(host);
		if (m_backend) {
			m_backend->setHost(host);
		}
	}

	RhiSwitch::~RhiSwitch() = default;

	std::unique_ptr<RenderHardwareInterface> RhiSwitch::makeDevice(const GraphicsBackend backend) const {
		auto device = createRhi(backend);
		if (!device) {
			return nullptr;
		}
		device->setHost(host());
		device->bindDeviceThread();
		// One that did not start is let go of as far as it was made, and the change goes back (change).
		if (!device->init()) {
			device->cleanup();
			return nullptr;
		}
		return device;
	}

	RhiSwitch::Change RhiSwitch::change(const GraphicsBackend next, const std::function<bool(GraphicsBackend)>& between, std::string* why) {
		const auto fail = [&](std::string text, const Change change) {
			if (why) {
				*why = text;
			}
			RhiLog::error("RhiSwitch: %s", text.c_str());
			return change;
		};
		if (!m_backend) {
			return fail("there is no device to change", Change::Refused);
		}
		const GraphicsBackend was = m_backend->backend();
		if ((next == GraphicsBackend::None) != (was == GraphicsBackend::None)) {
			return fail("the None backend is changed only to itself", Change::Refused);
		}

		using Clock = std::chrono::steady_clock;
		const auto began = Clock::now();
		m_gate.close();
		m_backend->waitIdle();
		if (const size_t held = liveCount(); held != 0) {
			m_gate.open();
			// Every one named: what holds on is what is to be found.
			std::string named;
			for (const auto& one : live(held)) {
				named += (named.empty() ? "" : "; ") + one;
			}
			return fail(std::to_string(held) + " things are still on the device, not changed: " + named, Change::Refused);
		}
		const bool marks = m_backend->gpuShaderMarks();
		m_backend->cleanup();
		m_backend.reset();

		const auto makeOn = [&](const GraphicsBackend backend) -> std::unique_ptr<RenderHardwareInterface> {
			// No window for it, no device on it.
			if (between && !between(backend)) {
				return nullptr;
			}
			auto device = makeDevice(backend);
			if (device) {
				device->setGpuShaderMarks(marks);
			}
			return device;
		};
		m_backend = makeOn(next);
		Change result = Change::Made;
		if (!m_backend) {
			result = Change::Back;
			m_backend = makeOn(was);
		}
		if (!m_backend) {
			// Neither: the None backend's, which every call can go to and which draws nothing.
			result = Change::NoDevice;
			m_backend = makeOn(GraphicsBackend::None);
		}
		m_gate.open();
		m_lastChangeSeconds = std::chrono::duration<double>(Clock::now() - began).count();
		if (result == Change::Back) {
			return fail(std::string(graphicsBackendName(next)) + " is not in this build or could not be made: back on " + graphicsBackendName(was),
				result);
		}
		if (result == Change::NoDevice) {
			return fail(std::string("neither ") + graphicsBackendName(next) + " nor " + graphicsBackendName(was)
				+ " again could be made: on None, nothing drawn", result);
		}
		RhiLog::info("RhiSwitch: %s -> %s in %.2f s", graphicsBackendName(was), graphicsBackendName(next), m_lastChangeSeconds);
		return result;
	}

	void RhiSwitch::made(const Kind kind, const uint32_t id, std::string name) {
		std::lock_guard lock(m_bookMutex);
		auto& entry = m_book[kind][id];
		if (entry.times++ == 0) {
			entry.name = std::move(name);
			entry.maker = m_making;
		}
	}

	void RhiSwitch::gone(const Kind kind, const uint32_t id) {
		std::lock_guard lock(m_bookMutex);
		auto& book = m_book[kind];
		if (const auto it = book.find(id); it != book.end() && --it->second.times == 0) {
			book.erase(it);
		}
	}

	std::string RhiSwitch::shaderName(const ShaderModuleHandle shader) const {
		std::lock_guard lock(m_bookMutex);
		const auto it = m_book[Module].find(shader.id);
		return shader && it != m_book[Module].end() ? it->second.name : std::string();
	}

	size_t RhiSwitch::liveCount() const {
		std::lock_guard lock(m_bookMutex);
		size_t count = 0;
		for (const auto& book : m_book) {
			count += book.size();
		}
		return count;
	}

	std::vector<std::string> RhiSwitch::live(const size_t most) const {
		static constexpr const char* kNames[kKinds] = { "texture", "buffer", "sampler", "pipeline", "render pass", "framebuffer", "set layout",
			"set", "shader" };
		std::lock_guard lock(m_bookMutex);
		std::vector<std::string> out;
		size_t rest = 0;
		for (size_t kind = 0; kind < kKinds; ++kind) {
			for (const auto& [id, entry] : m_book[kind]) {
				if (out.size() < most) {
					out.push_back(std::string(kNames[kind]) + " " + (!entry.name.empty() ? entry.name
						: "#" + std::to_string(id) + (entry.maker.empty() ? std::string() : " of " + entry.maker)));
				}
				else {
					++rest;
				}
			}
		}
		if (rest) {
			out.push_back("and " + std::to_string(rest) + " more");
		}
		return out;
	}

	void RhiSwitch::makingFor(std::string part) {
		std::lock_guard lock(m_bookMutex);
		m_making = std::move(part);
	}

	std::string RhiSwitch::making() const {
		std::lock_guard lock(m_bookMutex);
		return m_making;
	}

	// Calls any thread may make: through the gate.
	bool RhiSwitch::init() {
		Inside in(m_gate);
		if (m_backend->init()) {
			return true;
		}
		RhiLog::error("RhiSwitch: no device on %s could be made: on None, nothing drawn", graphicsBackendName(m_backend->backend()));
		m_backend->cleanup();
		setActiveGraphicsBackend(GraphicsBackend::None);
		m_backend = createRhi(GraphicsBackend::None);
		m_backend->setHost(host());
		m_backend->bindDeviceThread();
		// None's has nothing that can fail to start.
		static_cast<void>(m_backend->init());
		return false;
	}
	void RhiSwitch::cleanup() { Inside in(m_gate); m_backend->cleanup(); }
	void RhiSwitch::waitIdle() { m_backend->waitIdle(); }
	GraphicsBackend RhiSwitch::backend() const { Inside in(m_gate); return m_backend->backend(); }
	void RhiSwitch::setPresentBlitSource(const TextureHandle texture, const SamplerHandle sampler) {
		m_backend->setPresentBlitSource(texture, sampler);
	}
	void RhiSwitch::setPixelCost(const BufferHandle buffer, const std::vector<PixelCostRegion>& regions) {
		m_backend->setPixelCost(buffer, regions);
	}
	bool RhiSwitch::shaderClock() const { Inside in(m_gate); return m_backend->shaderClock(); }
	void RhiSwitch::beginFrame() { m_backend->beginFrame(); }
	uint32_t RhiSwitch::frameInFlight() const { Inside in(m_gate); return m_backend->frameInFlight(); }
	uint32_t RhiSwitch::framesInFlight() const { Inside in(m_gate); return m_backend->framesInFlight(); }

	RenderHardwareInterface::GpuMemory RhiSwitch::gpuMemory() const { Inside in(m_gate); return m_backend->gpuMemory(); }
	std::vector<RenderHardwareInterface::TextureGroup> RhiSwitch::textureGroups() const { Inside in(m_gate); return m_backend->textureGroups(); }
	std::vector<RenderHardwareInterface::BufferGroup> RhiSwitch::bufferGroups() const { Inside in(m_gate); return m_backend->bufferGroups(); }
	std::vector<RenderHardwareInterface::DriverGroup> RhiSwitch::driverGroups() const { Inside in(m_gate); return m_backend->driverGroups(); }
	void RhiSwitch::bindDeviceThread() {
		RenderHardwareInterface::bindDeviceThread();
		Inside in(m_gate);
		m_backend->bindDeviceThread();
	}
	bool RhiSwitch::onDeviceThread() const { return RenderHardwareInterface::onDeviceThread(); }

	PipelineHandle RhiSwitch::createGraphicsPipeline(const GraphicsPipelineDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createGraphicsPipeline(desc);
		if (made) {
			this->made(Pipeline, made.id, shaderName(desc.shaders.vertex) + " " + shaderName(desc.shaders.fragment));
		}
		return made;
	}
	PipelineHandle RhiSwitch::createComputePipeline(const ComputePipelineDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createComputePipeline(desc);
		if (made) {
			this->made(Pipeline, made.id, shaderName(desc.compute));
		}
		return made;
	}
	void RhiSwitch::destroyGraphicsPipeline(const PipelineHandle pipeline) { Inside in(m_gate); gone(Pipeline, pipeline.id); m_backend->destroyGraphicsPipeline(pipeline); }
	RenderHardwareInterface::PipelineMade RhiSwitch::pipelineMade(const PipelineHandle pipeline) const {
		Inside in(m_gate);
		return m_backend->pipelineMade(pipeline);
	}
	void RhiSwitch::makeTogether(const std::function<void()>& make) { m_backend->makeTogether(make); }
	TextureHandle RhiSwitch::createTexture(const TextureDesc& desc, const void* data) {
		Inside in(m_gate);
		const auto made = m_backend->createTexture(desc, data);
		if (made) {
			this->made(Texture, made.id, desc.debugName ? desc.debugName : "");
		}
		return made;
	}
	TextureHandle RhiSwitch::createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) {
		Inside in(m_gate);
		const auto made = m_backend->createTextureLevels(desc, levels);
		if (made) {
			this->made(Texture, made.id, desc.debugName ? desc.debugName : "");
		}
		return made;
	}
	void RhiSwitch::destroyTexture(const TextureHandle texture) { Inside in(m_gate); gone(Texture, texture.id); m_backend->destroyTexture(texture); }
	void RhiSwitch::exchangeTextures(const TextureHandle texture, const TextureHandle other) { Inside in(m_gate); m_backend->exchangeTextures(texture, other); }
	SamplerHandle RhiSwitch::createSampler(const SamplerDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createSampler(desc);
		if (made) {
			this->made(Sampler, made.id, {});
		}
		return made;
	}
	void RhiSwitch::destroySampler(const SamplerHandle sampler) { Inside in(m_gate); gone(Sampler, sampler.id); m_backend->destroySampler(sampler); }
	ShaderModuleHandle RhiSwitch::createShaderModule(const ShaderModuleDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createShaderModule(desc);
		if (made) {
			this->made(Module, made.id, desc.name);
		}
		return made;
	}
	void RhiSwitch::destroyShaderModule(const ShaderModuleHandle handle) { Inside in(m_gate); gone(Module, handle.id); m_backend->destroyShaderModule(handle); }
	size_t RhiSwitch::reloadShaders() { return m_backend->reloadShaders(); }
	FramebufferHandle RhiSwitch::createFramebuffer(const FramebufferDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createFramebuffer(desc);
		if (made) {
			this->made(Framebuffer, made.id, {});
		}
		return made;
	}
	void RhiSwitch::destroyFramebuffer(const FramebufferHandle framebuffer) { Inside in(m_gate); gone(Framebuffer, framebuffer.id); m_backend->destroyFramebuffer(framebuffer); }
	BufferHandle RhiSwitch::createBuffer(const BufferDesc& desc, const void* initialData) {
		Inside in(m_gate);
		const auto made = m_backend->createBuffer(desc, initialData);
		if (made) {
			this->made(Buffer, made.id, desc.debugName ? desc.debugName : "");
		}
		return made;
	}
	void RhiSwitch::destroyBuffer(const BufferHandle handle) { Inside in(m_gate); gone(Buffer, handle.id); m_backend->destroyBuffer(handle); }
	void RhiSwitch::updateBuffer(const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		Inside in(m_gate);
		m_backend->updateBuffer(handle, offset, size, data);
	}
	void* RhiSwitch::mapBuffer(const BufferHandle handle, const MapMode mode) { return m_backend->mapBuffer(handle, mode); }
	void RhiSwitch::unmapBuffer(const BufferHandle handle) { m_backend->unmapBuffer(handle); }
	TransientAllocation RhiSwitch::allocTransient(const size_t size) { return m_backend->allocTransient(size); }
	RenderPassHandle RhiSwitch::createRenderPass(const RenderPassDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createRenderPass(desc);
		if (made) {
			this->made(Pass, made.id, {});
		}
		return made;
	}
	void RhiSwitch::destroyRenderPass(const RenderPassHandle renderPass) { Inside in(m_gate); gone(Pass, renderPass.id); m_backend->destroyRenderPass(renderPass); }
	DescriptorSetLayoutHandle RhiSwitch::createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) {
		Inside in(m_gate);
		const auto made = m_backend->createDescriptorSetLayout(desc);
		if (made) {
			this->made(Layout, made.id, {});
		}
		return made;
	}
	void RhiSwitch::destroyDescriptorSetLayout(const DescriptorSetLayoutHandle layout) { Inside in(m_gate); gone(Layout, layout.id); m_backend->destroyDescriptorSetLayout(layout); }
	DescriptorSetHandle RhiSwitch::allocateDescriptorSet(const DescriptorSetLayoutHandle layout) {
		Inside in(m_gate);
		const auto made = m_backend->allocateDescriptorSet(layout);
		if (made) {
			this->made(Set, made.id, {});
		}
		return made;
	}
	void RhiSwitch::freeDescriptorSet(const DescriptorSetHandle set) { Inside in(m_gate); gone(Set, set.id); m_backend->freeDescriptorSet(set); }
	void RhiSwitch::updateDescriptorSets(const std::vector<WriteDescriptor>& writes) { Inside in(m_gate); m_backend->updateDescriptorSets(writes); }

	// The device's thread's alone, which is the one that moves the device: no gate.
	CommandListHandle RhiSwitch::beginCommandList(const CommandListType type) { return m_backend->beginCommandList(type); }
	void RhiSwitch::endCommandList(const CommandListHandle cmd) { m_backend->endCommandList(cmd); }
	void RhiSwitch::cmdBeginRenderPass(const CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) { m_backend->cmdBeginRenderPass(cmd, beginInfo); }
	void RhiSwitch::cmdEndRenderPass(const CommandListHandle cmd) { m_backend->cmdEndRenderPass(cmd); }
	bool RhiSwitch::beginParts(const CommandListHandle cmd, const uint32_t count, CommandListHandle* parts) { return m_backend->beginParts(cmd, count, parts); }
	void RhiSwitch::endPart(const CommandListHandle part) { m_backend->endPart(part); }
	CommandListHandle RhiSwitch::cmdFork(const CommandListHandle cmd) { return m_backend->cmdFork(cmd); }
	void RhiSwitch::cmdJoin(const CommandListHandle cmd, const CommandListHandle forked) { m_backend->cmdJoin(cmd, forked); }
	bool RhiSwitch::worksBeside() const { Inside in(m_gate); return m_backend->worksBeside(); }
	void RhiSwitch::cmdBindPipeline(const CommandListHandle cmd, const PipelineHandle pipeline) { m_backend->cmdBindPipeline(cmd, pipeline); }
	void RhiSwitch::cmdBindVertexBuffer(const CommandListHandle cmd, const uint32_t slot, const BufferHandle handle, const uint32_t offset) {
		m_backend->cmdBindVertexBuffer(cmd, slot, handle, offset);
	}
	void RhiSwitch::cmdBindIndexBuffer(const CommandListHandle cmd, const BufferHandle handle, const IndexType type, const uint32_t offset) {
		m_backend->cmdBindIndexBuffer(cmd, handle, type, offset);
	}
	void RhiSwitch::cmdBindDescriptorSets(const CommandListHandle cmd, const PipelineHandle layout, const uint32_t firstSet, const DescriptorSetHandle* sets,
		const uint32_t setCount, const uint32_t* dynamicOffsets, const uint32_t dynamicOffsetCount) {
		m_backend->cmdBindDescriptorSets(cmd, layout, firstSet, sets, setCount, dynamicOffsets, dynamicOffsetCount);
	}
	void RhiSwitch::cmdPushConstants(const CommandListHandle cmd, const PipelineHandle pipeline, const ShaderStage stages, const void* data, const uint32_t size) {
		m_backend->cmdPushConstants(cmd, pipeline, stages, data, size);
	}
	void RhiSwitch::cmdDraw(const CommandListHandle cmd, const uint32_t vertexCount, const uint32_t instanceCount, const uint32_t firstVertex,
		const uint32_t firstInstance) {
		m_backend->cmdDraw(cmd, vertexCount, instanceCount, firstVertex, firstInstance);
	}
	void RhiSwitch::cmdDrawIndexed(const CommandListHandle cmd, const uint32_t indexCount, const uint32_t instanceCount, const uint32_t firstIndex,
		const int32_t vertexOffset, const uint32_t firstInstance) {
		m_backend->cmdDrawIndexed(cmd, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
	}
	void RhiSwitch::cmdDrawIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount, const uint32_t stride) {
		m_backend->cmdDrawIndirect(cmd, buffer, offset, drawCount, stride);
	}
	void RhiSwitch::cmdDrawIndexedIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const uint32_t drawCount,
		const uint32_t stride) {
		m_backend->cmdDrawIndexedIndirect(cmd, buffer, offset, drawCount, stride);
	}
	void RhiSwitch::cmdDrawIndexedIndirectCount(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset, const BufferHandle countBuffer,
		const size_t countOffset, const uint32_t maxDrawCount, const uint32_t stride) {
		m_backend->cmdDrawIndexedIndirectCount(cmd, buffer, offset, countBuffer, countOffset, maxDrawCount, stride);
	}
	void RhiSwitch::cmdDispatch(const CommandListHandle cmd, const uint32_t groupCountX, const uint32_t groupCountY, const uint32_t groupCountZ) {
		m_backend->cmdDispatch(cmd, groupCountX, groupCountY, groupCountZ);
	}
	void RhiSwitch::cmdDispatchIndirect(const CommandListHandle cmd, const BufferHandle buffer, const size_t offset) {
		m_backend->cmdDispatchIndirect(cmd, buffer, offset);
	}
	void RhiSwitch::cmdBlit(const CommandListHandle cmd, const FramebufferHandle src, const FramebufferHandle dst, const BlitMask mask, const BlitFilter filter) {
		m_backend->cmdBlit(cmd, src, dst, mask, filter);
	}
	void RhiSwitch::cmdSetScissor(const CommandListHandle cmd, const int32_t x, const int32_t y, const uint32_t width, const uint32_t height) {
		m_backend->cmdSetScissor(cmd, x, y, width, height);
	}
	void RhiSwitch::cmdSetDepthBias(const CommandListHandle cmd, const float constant, const float slope, const float clamp) {
		m_backend->cmdSetDepthBias(cmd, constant, slope, clamp);
	}
	void RhiSwitch::cmdPipelineBarrier(const CommandListHandle cmd, const PipelineBarrier& barrier) { m_backend->cmdPipelineBarrier(cmd, barrier); }
	void RhiSwitch::cmdUpdateBuffer(const CommandListHandle cmd, const BufferHandle handle, const size_t offset, const size_t size, const void* data) {
		m_backend->cmdUpdateBuffer(cmd, handle, offset, size, data);
	}
	void RhiSwitch::cmdCopyBuffer(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst, const size_t srcOffset, const size_t dstOffset,
		const size_t size) {
		m_backend->cmdCopyBuffer(cmd, src, dst, srcOffset, dstOffset, size);
	}
	void RhiSwitch::cmdCopyBufferRegions(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst, const BufferCopy* regions,
		const size_t count) {
		m_backend->cmdCopyBufferRegions(cmd, src, dst, regions, count);
	}
	void RhiSwitch::cmdCopyTexture(const CommandListHandle cmd, const TextureHandle src, const TextureHandle dst, const TextureCopy* copies,
		const size_t count) {
		m_backend->cmdCopyTexture(cmd, src, dst, copies, count);
	}
	void RhiSwitch::submit(const CommandListHandle list) { m_backend->submit(list); }
	void RhiSwitch::present() { m_backend->present(); }
	double RhiSwitch::lastGpuMs() const { Inside in(m_gate); return m_backend->lastGpuMs(); }
	bool RhiSwitch::timesGpu() const { Inside in(m_gate); return m_backend->timesGpu(); }
	void RhiSwitch::cmdGpuMark(const CommandListHandle cmd, const char* label, const bool endsPass) { m_backend->cmdGpuMark(cmd, label, endsPass); }
	std::vector<RenderHardwareInterface::GpuSpan> RhiSwitch::gpuSpans() const { Inside in(m_gate); return m_backend->gpuSpans(); }
	void RhiSwitch::setGpuShaderMarks(const bool on) { Inside in(m_gate); m_backend->setGpuShaderMarks(on); }
	bool RhiSwitch::gpuShaderMarks() const { Inside in(m_gate); return m_backend->gpuShaderMarks(); }
	void RhiSwitch::cmdBeginRegion(const CommandListHandle cmd, const char* name) { m_backend->cmdBeginRegion(cmd, name); }
	void RhiSwitch::cmdEndRegion(const CommandListHandle cmd) { m_backend->cmdEndRegion(cmd); }
	const char* RhiSwitch::deviceName() const { Inside in(m_gate); return m_backend->deviceName(); }
	uint32_t RhiSwitch::shadingRateTexel() const { Inside in(m_gate); return m_backend->shadingRateTexel(); }
	const char* RhiSwitch::upscaler() const { Inside in(m_gate); return m_backend->upscaler(); }
	void RhiSwitch::useUpscaler(const bool on) { Inside in(m_gate); m_backend->useUpscaler(on); }
	bool RhiSwitch::upscalerReady() const { Inside in(m_gate); return m_backend->upscalerReady(); }
	bool RhiSwitch::cmdUpscale(const CommandListHandle cmd, const UpscaleDesc& desc) { return m_backend->cmdUpscale(cmd, desc); }
	TextureHandle RhiSwitch::presentSourceTexture() const { return m_backend->presentSourceTexture(); }
	void RhiSwitch::updateTexture(const TextureHandle tex, const uint32_t x, const uint32_t y, const uint32_t w, const uint32_t h, const TextureFormat fmt,
		const void* data, const uint32_t mip, const uint32_t layer) {
		Inside in(m_gate);
		m_backend->updateTexture(tex, x, y, w, h, fmt, data, mip, layer);
	}
	void RhiSwitch::updateCubeFace(const TextureHandle tex, const uint32_t face, const uint32_t mip, const void* data) {
		Inside in(m_gate);
		m_backend->updateCubeFace(tex, face, mip, data);
	}
	void RhiSwitch::updateCubeMip(const TextureHandle tex, const uint32_t mip, const void* packed6Faces, const size_t faceBytes) {
		Inside in(m_gate);
		m_backend->updateCubeMip(tex, mip, packed6Faces, faceBytes);
	}
	uint64_t RhiSwitch::getNativeTextureId(const TextureHandle tex) const { Inside in(m_gate); return m_backend->getNativeTextureId(tex); }
	bool RhiSwitch::readTexture(const TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, const uint32_t layer) {
		return m_backend->readTexture(tex, rgba, width, height, layer);
	}
	void RhiSwitch::writeGpuMark(const CommandListHandle cmd, const char* label, const bool endsPass) { m_backend->writeGpuMark(cmd, label, endsPass); }
}

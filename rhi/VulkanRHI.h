#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <set>
#include <atomic>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>
#define VMA_VULKAN_VERSION 1002000
#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include "vk_mem_alloc.h"

#include "rhi/DeviceMailbox.h"
#include "rhi/HandlePool.h"
#include "rhi/RenderHardwareInterface.h"
#include "rhi/SpirvReflect.h"
#include "rhi/UploadArena.h"
#include "rhi/VulkanMemoryReport.h"
#include "rhi/VulkanUpscaler.h"

namespace SFE::Render
{
	// What the validation layer has said to one instance: each message once in its life (by its id: a pipeline's or a
	// draw's repeats it many times over), at most so many, the notes capped apart so they do not take the errors' places.
	// One instance's own, so a second instance in the same process (a test after a test) hears its own errors again.
	struct VulkanValidationSeen {
		std::mutex mutex;
		std::set<int32_t> ids;
		int notes = 0;
	};

	struct VkBufferResource {
		VkBuffer buffer = VK_NULL_HANDLE;
		VmaAllocation allocation = VK_NULL_HANDLE;
		BufferDesc desc{};
		void* mapped = nullptr;
		bool deviceLocal = false;
		bool inHostMemory = false; // in the computer's own memory, whatever it was asked as: told by the memory it was given
		bool persistentMapped = false;
		uint32_t generation = 0;
		bool live = false;
	};

	struct PendingBufferUpload {
		uint32_t dstId = UINT32_MAX;
		VkDeviceSize dstOffset = 0;
		VkDeviceSize srcOffset = 0;
		VkDeviceSize size = 0;
		VkBuffer source = VK_NULL_HANDLE; // a staging buffer of its own (retired with the frame); none: the frame's upload ring
	};

	// A texture's region written through the frame's upload ring, as a device-local buffer's is (queueTextureUpload).
	struct PendingTextureUpload {
		uint32_t dstId = UINT32_MAX;
		VkDeviceSize srcOffset = 0;
		uint32_t x = 0;
		uint32_t y = 0;
		uint32_t w = 0;
		uint32_t h = 0;
		uint32_t mip = 0;
		uint32_t layer = 0;
		VkBuffer source = VK_NULL_HANDLE; // a staging buffer of its own (retired with the frame); none: the frame's upload ring
	};

	struct VkTextureResource {
		VkImage image = VK_NULL_HANDLE;
		VmaAllocation allocation = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		// A depth and stencil texture's depth alone, as it is sampled (a sampled view has one aspect); `view` otherwise.
		VkImageView sampledView = VK_NULL_HANDLE;
		// A level each, as compute shaders write it (TextureUsage::Storage); none without.
		std::vector<VkImageView> storageViews;
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
		TextureDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct VkSamplerResource {
		VkSampler sampler = VK_NULL_HANDLE;
		SamplerDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

	struct VkDescriptorSetLayoutResource {
		VkDescriptorSetLayout layout = VK_NULL_HANDLE;
		DescriptorSetLayoutDesc desc{};
		bool storageImages = false; // a binding of it is a StorageImage: a dispatch looks for the levels it writes
		uint32_t generation = 0;
		bool live = false;
	};

	struct VkDescriptorSetResource {
		VkDescriptorSet set = VK_NULL_HANDLE;
		VkDescriptorPool pool = VK_NULL_HANDLE; // the pool it came from, which frees it
		// What each binding was last written with, as RHI handle ids (which carry a generation) plus buffer
		// offset and range: a write repeating it is skipped, so a set bound by the frame in flight is not copied.
		std::vector<std::pair<uint32_t, std::vector<uint64_t>>> written;
		BoundSets::Mask writtenMask; // the bindings below its size in `written`, a bit each: the draw check's (BoundSets::readable)
		DescriptorSetLayoutHandle layoutHandle{};
		uint32_t generation = 0;
		bool live = false;
	};

	// A stretch of a list, a command buffer of its own (VulkanRHI::cmdFork): it starts once the timeline of the stretches
	// (m_stretchTimeline) is at `after` and, done, puts it at `ends`; 0 waits for nothing and tells nothing. `beside`: on
	// the compute queue.
	struct VkListStretch {
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		uint64_t after = 0;
		uint64_t ends = 0;
		bool beside = false;
	};

	struct VkRecordedCommandList {
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkPipelineLayout boundLayout = VK_NULL_HANDLE;
		VkPipelineBindPoint boundBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		CommandListType type = CommandListType::Graphics;
		FramebufferHandle activeFramebuffer{};
		int passWidth = 0;
		int passHeight = 0;
		bool recording = false;
		uint32_t generation = 0;
		bool live = false;
		bool submitted = false;
		std::vector<PipelineBarrier> barriers;
		std::vector<VkDescriptorSet> boundSets;
		// The sets bound at each bind point as Vulkan keeps them, by handle id: what the draw check reads.
		std::array<BoundSets, 2> bound; // graphics, compute
		uint32_t boundPipeline = BoundSets::kNone; // the pipeline bound last, at either point: whose layout a bind with none takes
		// The pipeline bound at each point (graphics, compute), by handle id: what a draw or a dispatch runs with. A list
		// starts with none; a pipeline that is not live, bound, leaves none at either.
		std::array<uint32_t, 2> pointPipeline{ BoundSets::kNone, BoundSets::kNone };
		// The offset the index buffer is bound at: an indexed indirect draw refuses any but 0 (cmdBindIndexBuffer).
		uint32_t indexOffset = 0;
		// Set once each point's pipeline's draw check has run; a pipeline or a set bound there since clears it.
		std::array<bool, 2> drawChecked{};
		// A render pass begun with `parts` (beginParts): the list's own command buffer while it is open, `cmd` being a
		// secondary one its own commands go into between the parts; the secondaries run at the pass's end, in order; the
		// parts' lists, let go then; and what each secondary inherits and starts from.
		VkCommandBuffer primary = VK_NULL_HANDLE;
		std::vector<VkCommandBuffer> pieces;
		std::vector<CommandListHandle> parts;
		VkRenderPass partPass = VK_NULL_HANDLE;
		VkFramebuffer partFramebuffer = VK_NULL_HANDLE;
		VkViewport partViewport{};
		VkRect2D partScissor{};
		bool part = false; // a part's list (beginParts)
		// The layout the pixel cost view's set was last bound with in this render pass (bindPixelCost), and into which
		// command buffer (a pass begun with parts goes on in another); none after a render pass begins or sets are bound.
		VkPipelineLayout pixelCostLayout = VK_NULL_HANDLE;
		VkCommandBuffer pixelCostCmd = VK_NULL_HANDLE;
		// A list work was forked off (cmdFork): its stretches ended so far in the order they are submitted, `cmd` being the
		// one recorded now; what that one starts after; the list open beside it, the command buffer the list goes on in past
		// their join; and every list forked off it, kept until its frame has ended (boundInUnfinishedList).
		std::vector<VkListStretch> stretches;
		uint64_t after = 0;
		CommandListHandle forked{};
		VkCommandBuffer joined = VK_NULL_HANDLE;
		std::vector<CommandListHandle> besides;
		bool beside = false; // a forked list itself

		// Nothing bound any more: what another command buffer starts from.
		void forgetBound() {
			boundLayout = VK_NULL_HANDLE;
			boundPipeline = BoundSets::kNone;
			pointPipeline = { BoundSets::kNone, BoundSets::kNone };
			bound = {};
			drawChecked = {};
			indexOffset = 0;
			pixelCostLayout = VK_NULL_HANDLE;
			pixelCostCmd = VK_NULL_HANDLE;
		}
	};

	struct VkShaderModuleResource {
		VkShaderModule module = VK_NULL_HANDLE;
		ShaderModuleDesc desc{}; // its source let go of once compiled
		uint64_t text = 0;       // shaderTextKey of it
		// Modules are shared per SPIR-V name; every create is one reference, every destroy drops one.
		uint32_t refs = 0;
		// What its SPIR-V binds and whether its entry point uses each (reflectSpirv): the layout and draw checks'.
		std::vector<SpirvResource> resources;
		// The locations its inputs take (SpirvReflection::inputLocations): a vertex shader's, the attributes a pipeline
		// with it is given -- one the layout names that it does not read is left out.
		std::vector<uint32_t> inputLocations;
		bool inputsKnown = false;
		uint32_t generation = 0;
		bool live = false;
	};

	struct VkGraphicsPipelineResource {
		VkPipeline pipeline = VK_NULL_HANDLE;
		VkPipelineLayout layout = VK_NULL_HANDLE;
		GraphicsPipelineDesc desc{};
		ComputePipelineDesc computeDesc{};
		RenderPassHandle ownedRenderPass{};
		const char* label = nullptr; // in the GPU's spans (pipelineLabel)
		bool isCompute = false;
		uint32_t setCount = 0;
		std::vector<uint32_t> compat; // LayoutCompat ids, one a set
		std::vector<SpirvResource> used; // its stages' used resources, one per (set, binding)
		// The same a bit a binding at each set index (BoundSets::usedMasks); usedMasked when that is all of them.
		std::array<BoundSets::Mask, BoundSets::kMaxSets> usedMask{};
		bool usedMasked = false;
		std::array<uint32_t, BoundSets::kMaxSets> complete{}; // per set index the set id last found complete (kNone)
		// Said once each, until the pipeline is made again: a bind past its sets, and a draw that cannot read what it uses.
		bool warnedSets = false;
		bool warnedDraw = false;
		bool warnedBeside = false; // an attachment it reaches on a forked list, not made to be (checkBeside)
		// Its shaders declare the pixel cost view's set (kPixelCostSet): its layout has it, empty sets before it.
		bool pixelCost = false;
		// Asked for and not made yet (VulkanRHI::makeTogether): of what it will be only its desc and which kind it is.
		bool asked = false;
		uint32_t generation = 0;
		bool live = false;
	};

	struct VkRenderPassResource {
		VkRenderPass renderPass = VK_NULL_HANDLE;
		VkRenderPass keepsRest = VK_NULL_HANDLE; // the same over a part of a framebuffer, made once it is asked for (makeRenderPass)
		RenderPassDesc desc{};
		uint32_t generation = 0;
		bool live = false;
	};

		struct VkFramebufferResource {
		VkFramebuffer framebuffer = VK_NULL_HANDLE;
		VkRenderPass vkRenderPass = VK_NULL_HANDLE;
		FramebufferDesc desc{};
		RenderPassHandle ownedRenderPass{};
		// Views onto a single array layer, created when an attachment pins one. The texture's own
		// view covers the whole array, so rendering through it would ignore the requested layer.
		std::vector<VkImageView> ownedViews;
		uint32_t generation = 0;
		bool live = false;
	};

	class VulkanRHI final : public RenderHardwareInterface
	{
	public:
		VulkanRHI();
		~VulkanRHI() override;

		GraphicsBackend backend() const override { return GraphicsBackend::Vulkan; }
		void setPresentBlitSource(TextureHandle texture, SamplerHandle sampler) override;
		void setPixelCost(BufferHandle buffer, const std::vector<PixelCostRegion>& regions) override;
		bool shaderClock() const override { return m_shaderClock; }
		TextureHandle presentSourceTexture() const override { return m_presentBlitTexture; }
		void beginFrame() override;
		uint32_t frameInFlight() const override { return m_currentFrame; }
		uint32_t framesInFlight() const override { return kMaxFramesInFlight; }

		[[nodiscard]] bool init() override;
		// The surface, the debug messenger and the instance let go of: cleanup's last, and all of it where the device was
		// never made.
		void destroyInstance();
		void cleanup() override;
		void waitIdle() override;
		GpuMemory gpuMemory() const override;
		std::vector<DriverGroup> driverGroups() const override;

		PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc& desc) override;
		PipelineHandle createComputePipeline(const ComputePipelineDesc& desc) override;
		size_t reloadShaders() override;
		void makeTogether(const std::function<void()>& make) override;
		PipelineMade pipelineMade(PipelineHandle pipeline) const override;
		void destroyGraphicsPipeline(PipelineHandle pipeline) override;
		TextureHandle createTexture(const TextureDesc& desc, const void* data = nullptr) override;
		TextureHandle createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) override;
		void destroyTexture(TextureHandle texture) override;
		void exchangeTextures(TextureHandle texture, TextureHandle other) override;
		SamplerHandle createSampler(const SamplerDesc& desc) override;
		void destroySampler(SamplerHandle sampler) override;
		ShaderModuleHandle createShaderModule(const ShaderModuleDesc& desc) override;
		void destroyShaderModule(ShaderModuleHandle handle) override;
		FramebufferHandle createFramebuffer(const FramebufferDesc& desc) override;
		void destroyFramebuffer(FramebufferHandle framebuffer) override;
		BufferHandle createBuffer(const BufferDesc& desc, const void* initialData = nullptr) override;
		void destroyBuffer(BufferHandle handle) override;
		void updateBuffer(BufferHandle handle, size_t offset = 0, size_t size = 0, const void* data = nullptr) override;
		void* mapBuffer(BufferHandle handle, MapMode mode) override;
		TransientAllocation allocTransient(size_t size) override;
		void unmapBuffer(BufferHandle handle) override;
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
		bool worksBeside() const override { return m_computeQueue != VK_NULL_HANDLE; }
		void cmdBindPipeline(CommandListHandle cmd, PipelineHandle pipeline) override;
		void cmdBindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle handle, uint32_t offset = 0) override;
		void cmdBindIndexBuffer(CommandListHandle cmd, BufferHandle handle, IndexType type, uint32_t offset = 0) override;
		void cmdBindDescriptorSets(CommandListHandle cmd, PipelineHandle layout, uint32_t firstSet, const DescriptorSetHandle* sets, uint32_t setCount,
			const uint32_t* dynamicOffsets = nullptr, uint32_t dynamicOffsetCount = 0) override;
		void cmdPushConstants(CommandListHandle cmd, PipelineHandle pipeline, ShaderStage stages, const void* data, uint32_t size) override;
		void cmdDraw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount = 1, uint32_t firstVertex = 0, uint32_t firstInstance = 0) override;
		void cmdDrawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0, int32_t vertexOffset = 0, uint32_t firstInstance = 0) override;
		void cmdDrawIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0, uint32_t drawCount = 1, uint32_t stride = 16) override;
		void cmdDrawIndexedIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0, uint32_t drawCount = 1, uint32_t stride = 20) override;
		void cmdDrawIndexedIndirectCount(CommandListHandle cmd, BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride = 20) override;
		void cmdDispatch(CommandListHandle cmd, uint32_t groupCountX, uint32_t groupCountY = 1, uint32_t groupCountZ = 1) override;
		void cmdDispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0) override;
		void cmdBlit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask = BlitMask::Color, BlitFilter filter = BlitFilter::Nearest) override;
		void cmdSetScissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height) override;
		void cmdSetDepthBias(CommandListHandle cmd, float constant, float slope, float clamp) override;
		void cmdPipelineBarrier(CommandListHandle cmd, const PipelineBarrier& barrier) override;
		void cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, size_t offset, size_t size, const void* data) override;
		void cmdCopyBuffer(CommandListHandle cmd, BufferHandle src, BufferHandle dst, size_t srcOffset, size_t dstOffset, size_t size) override;
		void cmdCopyBufferRegions(CommandListHandle cmd, BufferHandle src, BufferHandle dst, const BufferCopy* regions, size_t count) override;
		void cmdCopyTexture(CommandListHandle cmd, TextureHandle src, TextureHandle dst, const TextureCopy* copies, size_t count) override;
		void submit(CommandListHandle list) override;
		void present() override;
		double lastGpuMs() const override { return mLastGpuMs; }
		bool timesGpu() const override { return m_timestampPool != VK_NULL_HANDLE; }
		void writeGpuMark(CommandListHandle cmd, const char* label, bool endsPass) override;
		void cmdBeginRegion(CommandListHandle cmd, const char* name) override;
		void cmdEndRegion(CommandListHandle cmd) override;
		const char* deviceName() const override { return m_deviceName.c_str(); }
		uint32_t shadingRateTexel() const override { return m_shadingRateTexel; }
		const char* upscaler() const override { return m_upscalerDevice && !m_upscaler.refused() ? "DLSS" : nullptr; }
		void useUpscaler(bool on) override;
		bool upscalerReady() const override { return m_upscaler.ready(); }
		// The inputs as every pass leaves what it drew (SHADER_READ_ONLY_OPTIMAL), the output taken to GENERAL for it and
		// given back; what NGX binds is forgotten after, so the list binds again before its next draw (VulkanUpscaler.cpp).
		bool cmdUpscale(CommandListHandle cmd, const UpscaleDesc& desc) override;
		void updateTexture(TextureHandle tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt, const void* data, uint32_t mip, uint32_t layer) override;
		void updateCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const void* data) override;
		void updateCubeMip(TextureHandle tex, uint32_t mip, const void* packed6Faces, size_t faceBytes) override;
		uint64_t getNativeTextureId(TextureHandle tex) const override;

	protected:
		bool readTexture(TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer) override;

	private:
		// Ids carry the slot's generation (see handleSlot): descriptor writes are cached by id, and a set written
		// for a destroyed resource must not look up to date for the one that reuses its slot. Any thread (HandlePool).
		template<typename T>
		static uint32_t storeResource(HandlePool<T>& pool, T value) { return pool.store(std::move(value)); }
		template<typename T>
		static T* getLive(const HandlePool<T>& pool, uint32_t id) { return pool.get(id); }
		template<typename T>
		static bool recycleResource(HandlePool<T>& pool, uint32_t id) { return pool.recycle(id); }

		// A resource's first contents -- the data it was made with, or zeros, and the layout an image rests in -- recorded
		// by the device's thread ahead of the first list that may read it (takeInits: the command buffer submitted just
		// before the frame's list, or the frame's own when it has none), never a submit waited for as it is made: that
		// waited for all the GPU had been given before it, the frame in flight, on whatever thread made it. Past
		// kPendingInitBytes waiting, the thread making more sends them all on a command buffer of its own (sendInits), in
		// the order made, before any list that could read them is submitted.
		struct PendingInit {
			enum class Kind : uint8_t { CopyBuffer, ZeroBuffer, UploadImage, ClearImage };
			Kind kind = Kind::ZeroBuffer;
			uint32_t id = UINT32_MAX; // the buffer's or texture's handle
			VkBuffer staging = VK_NULL_HANDLE;
			VmaAllocation stagingMemory = VK_NULL_HANDLE;
			size_t bytes = 0;
			std::vector<VkBufferImageCopy> regions; // UploadImage: each copied from the staging buffer
			bool mips = false;                      // UploadImage: the levels past the first blitted down from it
			VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; // where an image is left, as its resource says it is
			uint32_t levels = 1;                    // an image's, as made (createImageObjects)
			uint32_t layers = 1;
			bool image() const { return kind == Kind::UploadImage || kind == Kind::ClearImage; }
		};
		static constexpr size_t kPendingInitBytes = 64u << 20;
		std::mutex m_initsMutex;
		std::vector<PendingInit> m_inits;
		size_t m_initBytes = 0;
		void queueInit(PendingInit init);
		void recordInits(VkCommandBuffer cmd, const std::vector<PendingInit>& inits);
		// Device thread: the pending ones recorded into `cmd`, their staging buffers freed once the slot's frame has ended.
		// Whether there were any.
		bool takeInits(VkCommandBuffer cmd);
		// Any thread: the pending ones submitted on a command buffer of this call's own and waited for.
		void sendInits();
		// A resource let go of (a texture's when `image`): its contents still pending dropped.
		void dropInits(uint32_t id, bool image);

		// The writes and releases asked for off the device's thread, done by it before the next list it begins
		// (drainPosted: beginFrame, beginCommandList, a readback, waitIdle) and before a write or release of its own, in
		// the order asked.
		DeviceMailbox m_mailbox;
		void post(std::function<void()> call) { m_mailbox.post(std::move(call)); }
		void drainPosted() { m_mailbox.drain(); }
		// Held shared while shaders and pipelines are made, exclusively by reloadShaders, which remakes them in place.
		std::shared_mutex m_pipelinesMutex;
		// m_shaderByName and the shaders' refs.
		std::mutex m_shadersMutex;
		// What was asked for inside makeTogether and is not made yet, in the order asked. The device's thread only: another
		// thread's are made as it asks, and it is not given these by their names.
		struct Asked {
			std::vector<ShaderModuleHandle> modules;
			std::vector<std::string> texts; // the modules'
			std::map<std::string, ShaderModuleHandle, std::less<>> byName;
			std::vector<PipelineHandle> pipelines;
		};
		Asked m_asked;
		bool m_together = false;
		// All of it made now, the modules first.
		void makeAsked();
		// The pipeline a command names, or null; one only asked for till now is made first.
		VkGraphicsPipelineResource* pipelineToUse(PipelineHandle pipeline);
		std::mutex m_layoutCompatMutex;
		std::mutex m_pixelCostLayoutMutex;
		// The descriptor pools: a set allocated or freed, a pool added.
		std::mutex m_descriptorPoolMutex;

		uint32_t findMemoryType(uint32_t typeFilter, VkMemoryPropertyFlags properties) const;
		void destroyBufferInternal(VkBufferResource& buffer, uint32_t id);
		// The image and its views, and its first contents to be queued once it has a handle (queueInit). Any thread.
		PendingInit createImage(VkTextureResource& out, const TextureDesc& desc, const void* data);
		// The image and its view, nothing in them yet. Any thread.
		void createImageObjects(VkTextureResource& out, const TextureDesc& desc, uint32_t& mipLevels, uint32_t& arrayLayers);
		void destroyTextureInternal(VkTextureResource& texture);
		void transitionImageLayout(VkCommandBuffer cmd, VkImage image, VkFormat format, VkImageLayout oldLayout, VkImageLayout newLayout, uint32_t layerCount = 1, uint32_t mipLevels = 1);
		void ensureTextureLayout(VkCommandBuffer cmd, VkTextureResource& texture, VkImageLayout newLayout);
		// Several at once, in one barrier.
		void transitionTextures(VkCommandBuffer cmd, const std::vector<VkTextureResource*>& textures, VkImageLayout newLayout);
		void generateMipmaps(VkCommandBuffer cmd, VkTextureResource& texture);
		void copyBufferToImage(VkCommandBuffer cmd, VkBuffer buffer, VkImage image, uint32_t width, uint32_t height, uint32_t layer = 0, uint32_t mip = 0);
		void blitToSwapchain(VkCommandBuffer cmd, VkTextureResource& src);
		// False, said, where the index buffer is bound at an offset: an indexed indirect draw takes indices from the buffer's
		// start on every backend (cmdBindIndexBuffer).
		static bool indexedIndirectAllowed(const VkRecordedCommandList& list, const char* command);
		// What was made and not yet sent (sendInits), then `fn` recorded into a one-off command buffer and waited for on the
		// graphics queue (a readback). The device's thread.
		void executeImmediate(const std::function<void(VkCommandBuffer)>& fn);
		// `record` into a command buffer of its own, submitted to the graphics queue and waited for; `afterSubmit` runs as
		// soon as it is on the queue, before the wait. Any thread: each call takes a pool, buffer and fence no other holds
		// from the immediates (made the first time more threads want one at once than there are), and puts them back.
		void submitImmediate(const std::function<void(VkCommandBuffer)>& record, const std::function<void()>& afterSubmit = {});
		void destroyImmediates();
		bool createDescriptorPool();
		void destroyDescriptorPool();
		// A dead handle becomes the empty layout: a hole, so set N of the desc stays set N of the shaders.
		void expandSetLayouts(const std::vector<DescriptorSetLayoutHandle>& handles, std::vector<VkDescriptorSetLayout>& out) const;
		// What the live stages use that the set layouts do not give them, said in one line at the pipeline's build
		// (layoutMismatches). `vertex` and `fragment` name the pipeline (fragment nullptr for a compute one).
		void checkLayout(const char* vertex, const char* fragment, std::initializer_list<const VkShaderModuleResource*> stages,
			const std::vector<DescriptorSetLayoutHandle>& sets) const;
		// At the first draw or dispatch after a pipeline or a set was bound: what the bound pipeline uses that the list
		// has not bound compatibly, or bound unwritten (BoundSets::missing), said once a pipeline.
		void checkDraw(VkRecordedCommandList& list, bool compute);
		// A command a forked list does not take (cmdFork): said, true to drop it.
		static bool refusedBeside(const VkRecordedCommandList& list, const char* command);
		// The attachments the forked list's pipeline reads or writes that were not made to be (TextureUsage::Beside): said.
		void checkBeside(const VkRecordedCommandList& list, VkGraphicsPipelineResource& pipeline) const;
		// Whether both queues have the texture as it is (share).
		static bool sharedTexture(const TextureDesc& desc) {
			return !(desc.usage & (TextureUsage::ColorAttachment | TextureUsage::DepthStencilAttachment)) || (desc.usage & TextureUsage::Beside);
		}
		// A dispatch, of the counts given or (`indirect` not null) of those the GPU reads from it at `offset`: the storage
		// images the bound sets write taken to be written and given back after, as every dispatch is.
		void dispatchWith(CommandListHandle cmd, const char* name, VkBuffer indirect, VkDeviceSize offset, uint32_t groupCountX,
			uint32_t groupCountY, uint32_t groupCountZ);
		// What it writes on a pipeline, from the threads parts are recorded on.
		std::mutex m_drawCheckMutex;
		uint32_t inferFramebufferLayers(const FramebufferDesc& desc) const;
		bool realizeFramebuffer(VkFramebufferResource& fb, VkRenderPass vkPass);
		VkRenderPass makeRenderPass(const RenderPassDesc& desc, bool keepsRest);
		RenderPassHandle synthesizeGraphicsRenderPass(const GraphicsPipelineDesc& desc);
		VkBuffer createStagingBuffer(size_t size, VmaAllocation& allocation, const void* data);
		void destroyStagingBuffer(VkBuffer buffer, VmaAllocation allocation);
		bool createAllocator();
		void destroyAllocator();
		bool createUploadRings();
		void destroyUploadRings();
		void waitForInFlightFrame();
		bool createTimestampQueries();
		void destroyTimestampQueries();
		void collectGpuTimestamp();
		void collectBesideMarks();
		// SFE_PASS_COUNTS=<file>: a pipeline statistics query a pass (VulkanRHIResources.cpp), read as its slot comes round.
		void collectPassCounts();
		static bool countingPasses();
		void destroyPassCounts();
		void queueBufferUpload(uint32_t bufferId, size_t offset, size_t size, const void* data);
		void queueTextureUpload(uint32_t textureId, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t mip, uint32_t layer,
			const void* data, size_t size);
		// A write asked off the device's thread, its bytes copied by the asking thread into `slice` of m_offThreadUploads
		// (at `within` for a texture's region): the copy queued as queueBufferUpload's and queueTextureUpload's are. The
		// device's thread copies none of its bytes. queueBufferCopy gives the slice back; a texture's writer does, by
		// giveBackOffThread, once every region of the slice is queued.
		void queueBufferCopy(uint32_t bufferId, VkDeviceSize offset, const UploadArena::Slice& slice);
		void queueTextureCopy(uint32_t textureId, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t mip, uint32_t layer,
			const UploadArena::Slice& slice, VkDeviceSize within);
		void giveBackOffThread(const UploadArena::Slice& slice);
		// The asking thread's half: `size` bytes of `data` into a slice of m_offThreadUploads, flushed. Empty when there is
		// no memory for it (said).
		UploadArena::Slice stageOffThread(const void* data, size_t size);
		// `ops` recorded into `cmd` and cleared.
		void recordTextureUploads(VkCommandBuffer cmd, std::vector<PendingTextureUpload>& ops);
		void flushBufferUploads(VkCommandBuffer cmd);

		bool createInstance();
		void setupDebugMessenger();
		bool createSurface();
		bool pickPhysicalDevice();
		bool createDevice();
		bool createSwapchain();
		bool createImageViews();
		bool createSwapchainRenderPass();
		bool createFramebuffers();
		bool createCommandPool();
		bool createSyncObjects();
		bool createSwapchainSyncObjects();
		void destroySwapchainSyncObjects();
		bool createCommandBuffers();
		bool createSceneCommandPool();
		bool createBlitPipeline();
		void destroyBlitPipeline();
		void recordPresentBlit(VkCommandBuffer cmd, uint32_t imageIndex);
		void recycleSceneList(CommandListHandle handle);
		bool prepareInlinePresent();
		void submitInlinePresent(const std::vector<VkListStretch>& stretches, VkCommandBuffer late);
		// The next swapchain image into `imageIndex`, and whatever drew into it last finished.
		VkResult acquireSwapchainImage(uint32_t& imageIndex);
		// What the window shows where nothing is drawn: the swapchain image cleared to it.
		static constexpr VkClearColorValue kClearColor{ { 0.05f, 0.08f, 0.22f, 1.f } };
		// The swapchain image cleared to kClearColor, by the swapchain's render pass.
		void recordSwapchainClear(VkCommandBuffer cmd, uint32_t imageIndex);
		// `stretches` submitted, `late` (if any) just before them, the last after the acquire's semaphore and ending the
		// slot's fence, and `imageIndex` presented after them; the next frame's slot taken. What drawFrame and
		// submitInlinePresent share.
		void submitAndPresent(const std::vector<VkListStretch>& stretches, VkCommandBuffer late, uint32_t imageIndex);
		// The stretches of a list handed to their queues, each queue's in one submit, `late` (if any) ahead of the first;
		// the last waits for `acquired` too, tells `finished` and ends `fence` (none: VK_NULL_HANDLE). With the queue held
		// (m_queueMutex).
		VkResult submitStretches(const std::vector<VkListStretch>& stretches, VkCommandBuffer late, VkSemaphore acquired,
			VkSemaphore finished, VkFence fence);
		// Every present asked for done with what it waits on (its semaphore, its image): before they or the swapchain are
		// let go of. By the present fences where the device has them, else by the present queue gone idle.
		void waitPresents();
		void cleanupSwapchain();
		// The swapchain made again at the window's size; false, and nothing done, while the window has none (minimized):
		// there is nothing to present into, and it is made again the first frame the window has a size.
		bool recreateSwapchain();
		void drawFrame();
		// A frame ended with nothing presented (the window minimized): its work done on the GPU, the next frame's slot
		// taken, so what waitForInFlightFrame frees and resets each frame is freed and reset as ever.
		void endUnpresented();

		bool m_inited = false;
		bool m_framebufferResized = false;
		bool m_samplerAnisotropy = false;
		float m_maxAnisotropy = 1.f;
		bool m_fillModeNonSolid = false;
		bool m_depthBiasClamp = false;
		bool m_pipelineStatistics = false; // the device counts a pipeline's work (pipelineStatisticsQuery)
		bool m_negativeOneToOneDepth = false;
		// VK_KHR_fragment_shading_rate's pipeline and attachment rates, a rate image's texel this many pixels a side; 0 without.
		uint32_t m_shadingRateTexel = 0;
		// VK_KHR_shader_clock's subgroup clock: the pixel cost view's.
		bool m_shaderClock = false;
		// The device tells what the process has taken of its memory (VK_EXT_memory_budget), and of the driver's own
		// allocations where it was asked to (SFE_ALLOCATION_TRACE).
		bool m_memoryBudget = false;
		std::unique_ptr<VulkanMemoryReport> m_memoryReport;
		// DLSS (VulkanUpscaler): the instance and then the device made with the extensions it asks for, and NGX on it.
		VulkanUpscaler m_upscaler;
		bool m_upscalerInstance = false;
		bool m_upscalerDevice = false;
		// The pixel cost view (setPixelCost): its buffer and regions; the set layout of kPixelCostSet, made as a pipeline
		// first needs it (pixelCostLayout); a set of it per frame slot and the buffer each was last written with.
		BufferHandle m_pixelCostBuffer{};
		std::vector<PixelCostRegion> m_pixelCostRegions;
		DescriptorSetLayoutHandle m_pixelCostLayout{};
		std::vector<DescriptorSetHandle> m_pixelCostSets;
		std::vector<uint32_t> m_pixelCostSetBuffer;
		VkDescriptorSetLayout pixelCostLayout();
		// Before a draw of a pipeline made with kPixelCostSet: the region of the list's render pass bound, if not already.
		void bindPixelCost(VkRecordedCommandList& list);
		uint32_t m_currentFrame = 0;

		VkInstance m_instance = VK_NULL_HANDLE;
		VkDebugUtilsMessengerEXT m_debugMessenger = VK_NULL_HANDLE;
		VulkanValidationSeen m_validationSeen;
		VkSurfaceKHR m_surface = VK_NULL_HANDLE;
		VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
		std::string m_deviceName;
		VkDevice m_device = VK_NULL_HANDLE;
		VmaAllocator m_allocator = VK_NULL_HANDLE;
		VkQueue m_graphicsQueue = VK_NULL_HANDLE;
		VkQueue m_presentQueue = VK_NULL_HANDLE;
		std::mutex m_queueMutex;
		// vkDeviceWaitIdle with the queue held, as every submit holds it (any thread may be sending what it made).
		void waitDeviceIdle();
		uint32_t m_graphicsQueueFamily = 0;
		uint32_t m_presentQueueFamily = 0;
		// The queue of a family that computes and does not draw, what cmdFork's lists run on; none where the device has no
		// such family, or SFE_NO_COMPUTE_QUEUE is set. The stretches of the lists order themselves by one timeline
		// semaphore, m_stretchTime the last value given out: one fork open at a time, so its values are told in order.
		VkQueue m_computeQueue = VK_NULL_HANDLE;
		uint32_t m_computeQueueFamily = 0;
		std::array<uint32_t, 2> m_sharedFamilies{}; // graphics, compute
		VkSemaphore m_stretchTimeline = VK_NULL_HANDLE;
		uint64_t m_stretchTime = 0;
		// A buffer's or an image's sharing: by both queues where there are two, so what work beside the drawing touches
		// needs no handing over; `shared` false keeps it the drawing's alone.
		template <typename Info>
		void share(Info& info, const bool shared = true) const {
			info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			if (shared && m_computeQueue != VK_NULL_HANDLE) {
				info.sharingMode = VK_SHARING_MODE_CONCURRENT;
				info.queueFamilyIndexCount = static_cast<uint32_t>(m_sharedFamilies.size());
				info.pQueueFamilyIndices = m_sharedFamilies.data();
			}
		}

		VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
		VkFormat m_swapchainFormat = VK_FORMAT_B8G8R8A8_SRGB;
		VkExtent2D m_swapchainExtent{};
		std::vector<VkImage> m_swapchainImages;
		std::vector<VkImageView> m_swapchainImageViews;
		std::vector<VkFramebuffer> m_swapchainFramebuffers;

		VkRenderPass m_swapchainRenderPass = VK_NULL_HANDLE;
		VkCommandPool m_commandPool = VK_NULL_HANDLE;
		VkCommandPool m_sceneCommandPool = VK_NULL_HANDLE;
		VkCommandBuffer m_sceneCmds[2]{};
		bool m_swapchainTransferDst = false;
		VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
		// No bindings: what a pipeline layout has at a set index its desc leaves without a live layout.
		VkDescriptorSetLayout m_emptySetLayout = VK_NULL_HANDLE;
		// Compat ids of every pipeline layout built, for the draw check.
		LayoutCompat m_layoutCompat;
		std::vector<VkCommandBuffer> m_commandBuffers;
		// submitImmediate's: each its own pool, buffer and fence, the fence unsignalled while it is free.
		struct Immediate {
			VkCommandPool pool = VK_NULL_HANDLE;
			VkCommandBuffer cmd = VK_NULL_HANDLE;
			VkFence fence = VK_NULL_HANDLE;
		};
		std::mutex m_immediatesMutex;
		std::vector<Immediate> m_immediates;

		VkPipeline m_blitPipeline = VK_NULL_HANDLE;
		VkPipelineLayout m_blitPipelineLayout = VK_NULL_HANDLE;
		VkDescriptorSetLayout m_blitSetLayout = VK_NULL_HANDLE;
		// One per frame slot: the other slot's present can still be pending while this one is rewritten.
		VkDescriptorSet m_blitDescriptorSets[2]{};
		VkSampler m_defaultSampler = VK_NULL_HANDLE;
		TextureHandle m_presentBlitTexture{};
		SamplerHandle m_presentBlitSampler{};
		// The frame's list submitted with no fence of its own, when it presents on no screen: present() hands it to its slot
		// (m_inflightSceneCmd), whose fence the present's own submit ends after it; a second list in the frame waits for it.
		bool m_hasPendingScene = false;
		CommandListHandle m_pendingSceneCmd{};
		CommandListHandle m_inflightSceneCmd[2]{};
		uint32_t m_acquiredImageIndex = 0;
		bool m_swapchainAcquired = false;
		bool m_inlinePresent = false;
		bool m_presentedThisFrame = false;
		bool m_swapchainBlitted = false;
		bool m_frameWaited = false;
		std::vector<VkImageLayout> m_swapchainLayouts;

		static constexpr int kMaxFramesInFlight = 2;
		// The secondary command buffers of the render passes recorded in parts (beginParts), by frame slot: the first pool
		// for the lists' own commands between their parts, the rest each a part's while it is open (Vulkan's pools are for
		// one thread at a time), given back as its pass ends; all reset once the slot's frame has ended.
		struct PartPool {
			VkCommandPool pool = VK_NULL_HANDLE;
			std::vector<VkCommandBuffer> buffers;
			uint32_t used = 0;
			bool taken = false;
		};
		std::vector<PartPool> m_partPools[kMaxFramesInFlight];
		// The stretches of the slot's lists past their first (cmdFork), the drawing's and the compute queue's, the same way.
		std::array<PartPool, 2> m_stretchPools[kMaxFramesInFlight];
		// The next command buffer of `pool`, of `level`, not begun; the pool (of `family`) and the buffer made where there
		// is none left. VK_NULL_HANDLE, said, where the device gives none.
		VkCommandBuffer nextBuffer(PartPool& pool, uint32_t family, VkCommandBufferLevel level);
		// A command buffer for a stretch, begun.
		VkCommandBuffer beginStretch(bool beside);
		// A secondary of the slot's pool `pool` (made when there is none), begun in the render pass `list` records in parts.
		VkCommandBuffer beginPartBuffer(size_t pool, const VkRecordedCommandList& list);
		// A free pool of the slot's past the first, taken; made when all are.
		size_t takePartPool();
		void resetPartPools();
		void destroyPartPools();
		static constexpr uint32_t kTimestampsPerFrame = 2;
		static constexpr VkDeviceSize kUploadRingSize = 8 * 1024 * 1024;
		VkQueryPool m_timestampPool = VK_NULL_HANDLE;
		// cmdGpuMark's timestamps: kMaxGpuMarks a frame slot, how many the slot's frame wrote, and what each one ends.
		VkQueryPool m_markPool = VK_NULL_HANDLE;
		uint32_t m_markCount[kMaxFramesInFlight]{};
		GpuMarkLabel m_markLabels[kMaxFramesInFlight][kMaxGpuMarks]{};
		// The forked lists' own (cmdFork), written and reset on their queue, whose clock need not be the drawing's: spans
		// alone are read of them. None where that queue has no timestamps.
		VkQueryPool m_besideMarkPool = VK_NULL_HANDLE;
		uint32_t m_besideMarkCount[kMaxFramesInFlight]{};
		GpuMarkLabel m_besideMarkLabels[kMaxFramesInFlight][kMaxBesideMarks]{};
		float m_timestampPeriod = 0.f;
		uint32_t m_timestampValidBits = 0;
		uint32_t m_besideValidBits = 0;
		bool m_timestampPending[kMaxFramesInFlight]{};
		// Sets replaced while still bound, freed once the frame that bound them has finished.
		std::vector<std::pair<VkDescriptorPool, VkDescriptorSet>> m_retiredSets[kMaxFramesInFlight];
		// Pools are added when the newest one is full; sets are allocated from the newest.
		std::vector<VkDescriptorPool> m_descriptorPools;
		VkDescriptorSet allocateVkDescriptorSet(VkDescriptorSetLayout layout, VkDescriptorPool& pool);
		// Destroyed buffers an in-flight frame may still bind: freed after every frame recorded before the destroy
		// has finished, which takes one wait per frame slot.
		struct RetiredBuffer {
			VkBuffer buffer = VK_NULL_HANDLE;
			VmaAllocation allocation = VK_NULL_HANDLE;
			int waitsLeft = 0;
		};
		std::vector<RetiredBuffer> m_retiredBuffers;
		// Writes asked off the device's thread (stageOffThread), in 4 MB chunks of mapped staging memory; m_slotWaits counts
		// the waits on frame slots (waitForInFlightFrame), the marks its slices are given back with: a copy recorded after
		// the wait counted W is done once W + kMaxFramesInFlight have been, as a retired buffer is.
		std::unique_ptr<UploadArena> m_offThreadUploads;
		uint64_t m_slotWaits = 0;
		// Destroyed textures, the same way: a set an in-flight frame binds may still hold the image.
		struct RetiredTexture {
			VkTextureResource texture;
			int waitsLeft = 0;
		};
		std::vector<RetiredTexture> m_retiredTextures;
		// Every other kind destroyed -- pipelines, render passes, framebuffers, samplers, set layouts, sets and shader
		// modules -- the same way: what the destroy does to the device, done once every frame recorded before it has
		// finished. The handle's slot is handed out again at once, under a new generation. Before init, or with nothing
		// in flight (cleanup), at once.
		struct RetiredObject {
			std::function<void()> destroy;
			int waitsLeft = 0;
		};
		std::vector<RetiredObject> m_retiredObjects;
		void retire(std::function<void()> destroy);
		// updateDescriptorSets' working storage. Where each accepted write's infos begin: the pointers are filled
		// in only after every push_back, since an array descriptor pushes several infos and the vectors can grow.
		struct DescriptorWriteScratch {
			struct InfoSpan {
				size_t first = 0;
				bool images = false;
			};
			std::vector<VkWriteDescriptorSet> writes;
			std::vector<VkDescriptorBufferInfo> buffers;
			std::vector<VkDescriptorImageInfo> images;
			std::vector<InfoSpan> spans;
		} m_writeScratch;
		// allocTransient: one mapped buffer with a region per frame slot, so a set written for it once stays
		// valid while each frame writes its own region. An allocation that does not fit gets a buffer of its
		// own, destroyed when the slot comes round again, and the region grows to the peak at that point.
		BufferHandle m_transientBuffer{};
		VkDeviceSize m_transientRegion = 0;
		VkDeviceSize m_transientAlign = 16;
		VkDeviceSize m_transientPeak = 0;
		VkDeviceSize m_transientUsed[kMaxFramesInFlight]{};
		std::vector<BufferHandle> m_transientOverflow[kMaxFramesInFlight];
		BufferHandle createTransientBuffer(VkDeviceSize size);
		bool inDeviceMemory(VmaAllocation allocation) const;
		void resetTransient();
		// Several lists can run in one frame; the frame keeps the first list's start and the last one's end.
		bool m_timestampStartWritten[kMaxFramesInFlight]{};
		bool m_timestampEndWritten[kMaxFramesInFlight]{};
		// A slot's queries (its timestamps, marks and pass counts) are reset in its first list after the slot's wait, in the
		// queue, never from the host: a host reset is refused while any list naming the pool may still run.
		bool m_queriesToReset[kMaxFramesInFlight]{};
		double mLastGpuMs = 0.0;
		VkBuffer m_uploadRing[kMaxFramesInFlight]{};
		VmaAllocation m_uploadRingAlloc[kMaxFramesInFlight]{};
		void* m_uploadRingMapped[kMaxFramesInFlight]{};
		VkDeviceSize m_uploadRingUsed = 0;
		bool m_uploadsFlushed = false;
		std::vector<PendingBufferUpload> m_uploadOps;
		// Device-local buffers written after the frame's list began: copied by a command buffer of the slot's own, submitted
		// just before the list in the same submit (recordLateUploads; none: VK_NULL_HANDLE).
		std::vector<PendingBufferUpload> m_lateUploadOps;
		VkCommandBuffer m_lateUploadCmds[kMaxFramesInFlight]{};
		VkCommandBuffer recordLateUploads();
		std::vector<PendingTextureUpload> m_textureUploadOps;
		// Textures written after the frame's list began: copied in the same command buffer as the late buffers'.
		std::vector<PendingTextureUpload> m_lateTextureUploadOps;

		std::vector<VkSemaphore> m_imageAvailableSemaphores;
		std::vector<VkSemaphore> m_renderFinishedSemaphores;
		std::vector<VkFence> m_inFlightFences;
		std::vector<VkFence> m_imagesInFlight;
		// VK_KHR/EXT_swapchain_maintenance1's present fences, one a frame slot: signalled once the present asked in that
		// slot is done with its semaphore and image (vkDeviceWaitIdle does not wait for a present). Pending: asked for and
		// not yet waited on. Empty where the device has no present fences.
		std::vector<VkFence> m_presentFences;
		std::vector<bool> m_presentFencePending;
		// The instance made with VK_KHR / VK_EXT_surface_maintenance1, what the swapchain's maintenance of the same name
		// needs; the device then with present fences (m_presentFences made).
		bool m_surfaceMaintenanceKhr = false;
		bool m_surfaceMaintenanceExt = false;
		bool m_hasPresentFences = false;

		HandlePool<VkBufferResource> m_buffers;
		HandlePool<VkTextureResource> m_textures;
		HandlePool<VkSamplerResource> m_samplers;
		HandlePool<VkDescriptorSetLayoutResource> m_descriptorSetLayouts;
		HandlePool<VkDescriptorSetResource> m_descriptorSets;
		HandlePool<VkRecordedCommandList> m_commandLists;
		CommandListHandle m_openCommandList{};
		VkRecordedCommandList* listInPass(CommandListHandle cmd, const char* command);
		void finishPendingScene();
		// The frame's pending list given to its slot, to be let go when the slot's fence has ended.
		void handPendingScene();
		bool swapchainOutOfDate() const;
		std::vector<uint32_t> compileShader(ShaderStage stage, const std::string& name, const std::string& source);
		// A module of `text`, stored nowhere: `out` filled but for its refs. False where it does not compile.
		bool buildShaderModule(ShaderStage stage, const std::string& name, const std::string& text, VkShaderModuleResource& out);
		// A pipeline's device objects from its desc, stored nowhere: what create and reloadShaders both make.
		bool buildGraphicsPipeline(const GraphicsPipelineDesc& desc, VkGraphicsPipelineResource& out);
		bool buildComputePipeline(const ComputePipelineDesc& desc, VkGraphicsPipelineResource& out);
		bool boundInUnfinishedList(VkDescriptorSet set) const;
		void detachBoundSet(VkDescriptorSetResource& set, const VkDescriptorSetLayoutResource& layout);
		HandlePool<VkShaderModuleResource> m_shaders;
		std::unordered_map<std::string, ShaderModuleHandle> m_shaderByName;
		HandlePool<VkGraphicsPipelineResource> m_pipelines;
		HandlePool<VkRenderPassResource> m_renderPasses;
		HandlePool<VkFramebufferResource> m_framebuffers;
	};
}

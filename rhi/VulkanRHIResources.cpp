#include "rhi/VulkanRHI.h"
#include "rhi/VulkanNoticed.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

#include "rhi/VulkanRHIVkUtil.h"
#include "rhi/RhiLog.h"

using namespace SFE::Render::VulkanVkUtil;

namespace SFE::Render {
	namespace {
		// Whether what takes `bytes` of the device's memory has an allocation of its own, given back to the driver the moment
		// it goes; what is smaller shares blocks, given back only once nothing is in them. All of it shared, the few levels
		// kept of each streamed texture lay strewn over every block its finer ones had filled, and over a gigabyte stood
		// taken and empty. Not past half the allocations a device allows (4096 at the least).
		VmaAllocationCreateFlags allocationOfItsOwn(const VmaAllocator allocator, const uint64_t bytes) {
			constexpr uint64_t kFrom = 1u << 20;
			if (bytes < kFrom) {
				return 0;
			}
			const VkPhysicalDeviceProperties* device = nullptr;
			vmaGetPhysicalDeviceProperties(allocator, &device);
			VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
			vmaGetHeapBudgets(allocator, budgets);
			uint32_t taken = 0;
			for (const auto& budget : budgets) {
				taken += budget.statistics.blockCount;
			}
			return taken < device->limits.maxMemoryAllocationCount / 2 ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0;
		}
	}

	namespace {
		// SFE_PASS_COUNTS=<file>: what each pass gave the GPU to do, by a pipeline statistics query from the mark before it to
		// its own, written to the file every kFrames frames as a mean a frame. Begun and ended only where no render pass is
		// open (a query begun outside one must end outside one): a pass whose mark falls inside one is counted with the
		// next, named "a + b".
		struct PassCounts {
			static constexpr uint32_t kQueries = 128; // a frame slot's
			static constexpr uint32_t kFrames = 120;
			static constexpr uint32_t kCounts = 7;
			static constexpr VkQueryPipelineStatisticFlags kFlags = VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT
				| VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT
				| VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT
				| VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT
				| VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
			// In the flags' bit order, as the results come.
			static constexpr const char* kNames[kCounts] = { "primitives in", "vertices shaded", "primitives clipped",
				"primitives out", "fragments shaded", "tessellated vertices", "compute runs" };
			const char* path = std::getenv("SFE_PASS_COUNTS");
			VkQueryPool pool = VK_NULL_HANDLE;
			uint32_t begun[2]{};
			bool open[2]{};
			std::string counting[2]; // the passes the open query has counted
			std::vector<std::string> ended[2];
			std::vector<std::pair<std::string, std::array<double, kCounts>>> sums; // in the frame's order
			uint32_t frames = 0;

			void begin(const VkCommandBuffer cmd, const uint32_t slot) {
				if (begun[slot] >= kQueries) {
					return;
				}
				vkCmdBeginQuery(cmd, pool, slot * kQueries + begun[slot], 0);
				++begun[slot];
				open[slot] = true;
			}
			void end(const VkCommandBuffer cmd, const uint32_t slot) {
				vkCmdEndQuery(cmd, pool, slot * kQueries + begun[slot] - 1);
				ended[slot].push_back(std::move(counting[slot]));
				counting[slot].clear();
				open[slot] = false;
			}
			void mark(const VkCommandBuffer cmd, const uint32_t slot, const char* label, const bool endsPass, const bool first,
				const bool inPass) {
				if (pool == VK_NULL_HANDLE || inPass) {
					if (pool != VK_NULL_HANDLE && endsPass && label) {
						counting[slot] += counting[slot].empty() ? label : std::string(" + ") + label;
					}
					return;
				}
				if (first && !open[slot]) {
					begin(cmd, slot);
					return;
				}
				if (!endsPass || !label || !open[slot]) {
					return;
				}
				counting[slot] += counting[slot].empty() ? label : std::string(" + ") + label;
				end(cmd, slot);
				begin(cmd, slot);
			}
			void write() const {
				std::FILE* file = std::fopen(path, "w");
				if (!file) {
					return;
				}
				std::fprintf(file, "pass");
				for (const char* name : kNames) {
					std::fprintf(file, "\t%s", name);
				}
				std::fprintf(file, "\n");
				for (const auto& [name, sum] : sums) {
					std::fprintf(file, "%s", name.c_str());
					for (const double value : sum) {
						std::fprintf(file, "\t%.0f", value / frames);
					}
					std::fprintf(file, "\n");
				}
				std::fclose(file);
			}
		};
		PassCounts gPassCounts;

		// SFE_GPU_TRAIL set: which of the frame's parts the GPU was at when the device was lost, a driver's reset saying nothing
		// of whose work took too long. A thread of its own looks how many of the frame's marks (cmdGpuMark: a pass, a part of
		// one, and with SFE_GPU_TRAIL=shaders each pipeline) have their times, which end in the frame's order, and keeps the
		// number: once the device is lost they can no longer be asked for.
		class GpuTrail {
		public:
			static GpuTrail& instance() {
				static GpuTrail trail;
				return trail;
			}
			void watch(VkDevice device, VkQueryPool pool, std::function<const char*(uint32_t slot, uint32_t mark)> labels, const uint32_t* counts, uint32_t slots, uint32_t marks) {
				static const bool asked = std::getenv("SFE_GPU_TRAIL") != nullptr;
				if (!asked || mWatcher.joinable() || pool == VK_NULL_HANDLE) {
					return;
				}
				mLabels = std::move(labels);
				mCounts = counts;
				mMarks = marks;
				mReached = std::vector<std::atomic<uint32_t>>(slots);
				gWhenLost = [] { instance().say(); };
				mWatcher = std::jthread([this, device, pool](const std::stop_token stop) {
					std::vector<uint64_t> stamps(size_t{ mMarks } * 2);
					while (!stop.stop_requested() && !isGraphicsLost()) {
						for (uint32_t slot = 0; slot < mReached.size(); ++slot) {
							// Those with no time yet: NOT_READY, each with a 0 after its place.
							const VkResult result = vkGetQueryPoolResults(device, pool, slot * mMarks, mMarks, stamps.size() * sizeof(uint64_t),
								stamps.data(), 2 * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
							if (result != VK_SUCCESS && result != VK_NOT_READY) {
								return;
							}
							uint32_t reached = 0;
							while (reached < mMarks && stamps[size_t{ reached } * 2 + 1] != 0) {
								++reached;
							}
							mReached[slot].store(reached, std::memory_order_relaxed);
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(20));
					}
				});
			}
			void end() {
				gWhenLost = nullptr;
				mWatcher = {};
			}

		private:
			void say() const {
				for (uint32_t slot = 0; slot < mReached.size(); ++slot) {
					const uint32_t reached = mReached[slot].load(std::memory_order_relaxed);
					const uint32_t count = mCounts[slot];
					if (reached >= count) {
						continue;
					}
					const auto name = [&](const uint32_t mark) {
						const char* label = mark < count ? mLabels(slot, mark) : nullptr;
						return label ? label : "what is between";
					};
					RhiLog::error("VulkanRHI: the device was lost with %u of a frame's %u parts done: the last \"%s\", then on \"%s\"%s", reached, count,
						reached > 0 ? name(reached - 1) : "none", name(reached), reached == 0 ? " or what was sent before it" : "");
				}
			}

			std::function<const char*(uint32_t slot, uint32_t mark)> mLabels;
			const uint32_t* mCounts = nullptr;
			uint32_t mMarks = 0;
			std::vector<std::atomic<uint32_t>> mReached;
			std::jthread mWatcher;
		};
	}

	uint32_t VulkanRHI::findMemoryType(const uint32_t typeFilter, const VkMemoryPropertyFlags properties) const {
		VkPhysicalDeviceMemoryProperties memProperties{};
		vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memProperties);
		auto match = [&](const VkMemoryPropertyFlags required) -> uint32_t {
			for (uint32_t i = 0; i < memProperties.memoryTypeCount; ++i) {
				if ((typeFilter & (1u << i)) && (memProperties.memoryTypes[i].propertyFlags & required) == required) {
					return i;
				}
			}
			return UINT32_MAX;
		};
		// Prefer ReBAR (DEVICE_LOCAL | HOST_VISIBLE) so GPU-read SSBOs/UBOs stay in VRAM.
		if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
			if (const uint32_t id = match(properties | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT); id != UINT32_MAX) {
				return id;
			}
		}
		if (const uint32_t id = match(properties); id != UINT32_MAX) {
			return id;
		}
		RhiLog::fatal("VulkanRHI: failed to find suitable memory type");
		return 0;
	}

	VkBuffer VulkanRHI::createStagingBuffer(const size_t size, VmaAllocation& allocation, const void* data) {
		allocation = VK_NULL_HANDLE;
		VkBuffer stagingBuffer = VK_NULL_HANDLE;
		VkBufferCreateInfo bufferInfo{};
		bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bufferInfo.size = size < 16 ? 16 : size;
		bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo allocInfo{};
		allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
		allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo mapped{};
		if (vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &stagingBuffer, &allocation, &mapped) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: failed to create staging buffer");
		}
		if (data && mapped.pMappedData) {
			std::memcpy(mapped.pMappedData, data, size);
			vmaFlushAllocation(m_allocator, allocation, 0, size);
		}
		return stagingBuffer;
	}

	void VulkanRHI::destroyStagingBuffer(VkBuffer buffer, VmaAllocation allocation) {
		if (buffer != VK_NULL_HANDLE) {
			vmaDestroyBuffer(m_allocator, buffer, allocation);
		}
	}

	bool VulkanRHI::createUploadRings() {
		for (int i = 0; i < kMaxFramesInFlight; ++i) {
			VkBufferCreateInfo bufferInfo{};
			bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
			bufferInfo.size = kUploadRingSize;
			bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
			bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			VmaAllocationCreateInfo allocInfo{};
			allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
			allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
			VmaAllocationInfo mapped{};
			if (vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &m_uploadRing[i], &m_uploadRingAlloc[i], &mapped) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to create upload ring");
				return false;
			}
			m_uploadRingMapped[i] = mapped.pMappedData;
		}
		return true;
	}

	void VulkanRHI::destroyUploadRings() {
		for (int i = 0; i < kMaxFramesInFlight; ++i) {
			if (m_uploadRing[i] != VK_NULL_HANDLE) {
				vmaDestroyBuffer(m_allocator, m_uploadRing[i], m_uploadRingAlloc[i]);
				m_uploadRing[i] = VK_NULL_HANDLE;
				m_uploadRingAlloc[i] = VK_NULL_HANDLE;
				m_uploadRingMapped[i] = nullptr;
			}
		}
		m_uploadOps.clear();
		m_textureUploadOps.clear();
		m_lateTextureUploadOps.clear();
		m_uploadRingUsed = 0;
	}

	void VulkanRHI::waitForInFlightFrame() {
		if (m_frameWaited) {
			return;
		}
		if (m_currentFrame < m_inFlightFences.size() && m_inFlightFences[m_currentFrame] != VK_NULL_HANDLE) {
			noticedWaitForFences(m_device, 1, &m_inFlightFences[m_currentFrame], VK_TRUE, UINT64_MAX);
			// The swapchain's images the slot's last frame drew into are done with by the GPU now. Left marked with the
			// slot's fence, which goes on to the next frame put in the slot, an image acquired later waited for that
			// frame too: the device's thread held till the GPU had drawn the frame before, the next recorded only then
			// and the GPU idle meanwhile -- a third of the frames, 1.2 ms each, with three images and two frames in
			// flight (2026-12-03).
			for (auto& imageFence : m_imagesInFlight) {
				if (imageFence == m_inFlightFences[m_currentFrame]) {
					imageFence = VK_NULL_HANDLE;
				}
			}
		}
		recycleSceneList(m_inflightSceneCmd[m_currentFrame]);
		m_inflightSceneCmd[m_currentFrame] = {};
		resetPartPools();
		collectGpuTimestamp();
		collectPassCounts();
		if (!m_retiredSets[m_currentFrame].empty()) {
			std::lock_guard lock(m_descriptorPoolMutex);
			for (const auto& [pool, set] : m_retiredSets[m_currentFrame]) {
				vkFreeDescriptorSets(m_device, pool, 1, &set);
			}
		}
		m_retiredSets[m_currentFrame].clear();
		std::erase_if(m_retiredBuffers, [this](RetiredBuffer& retired) {
			if (--retired.waitsLeft > 0) {
				return false;
			}
			vmaDestroyBuffer(m_allocator, retired.buffer, retired.allocation);
			return true;
		});
		// The off-thread writes' staging, by the same count of waits.
		++m_slotWaits;
		if (m_offThreadUploads) {
			m_offThreadUploads->collect(m_slotWaits);
		}
		// The framebuffers among these before the images under them.
		std::erase_if(m_retiredObjects, [](RetiredObject& retired) {
			if (--retired.waitsLeft > 0) {
				return false;
			}
			retired.destroy();
			return true;
		});
		std::erase_if(m_retiredTextures, [this](RetiredTexture& retired) {
			if (--retired.waitsLeft > 0) {
				return false;
			}
			destroyTextureInternal(retired.texture);
			return true;
		});
		// After the retired buffers: what this retires must wait its own full round.
		resetTransient();
		m_timestampStartWritten[m_currentFrame] = false;
		m_timestampEndWritten[m_currentFrame] = false;
		m_markCount[m_currentFrame] = 0;
		m_besideMarkCount[m_currentFrame] = 0;
		m_queriesToReset[m_currentFrame] = true;
		m_uploadRingUsed = 0;
		m_uploadOps.clear();
		m_lateUploadOps.clear();
		m_textureUploadOps.clear();
		m_lateTextureUploadOps.clear();
		m_uploadsFlushed = false;
		m_frameWaited = true;
	}

	void VulkanRHI::queueBufferUpload(const uint32_t bufferId, size_t offset, size_t size, const void* data) {
		auto* buffer = getLive(m_buffers, bufferId);
		if (!buffer || !buffer->buffer || !data || size == 0) {
			return;
		}
		waitForInFlightFrame();
		buffer = getLive(m_buffers, bufferId);
		if (!buffer || !buffer->buffer) {
			return;
		}
		// The bytes wait for their copy in the frame's upload ring, or in a staging buffer of their own when it is full, freed
		// once the frame that copies them has ended. Written before the frame's list began, the copy goes at its start
		// (flushBufferUploads); after, in a command buffer of the slot's own submitted just before the list
		// (recordLateUploads), the same order on the GPU. Neither waits: both used to be a copy submitted on the spot and
		// waited for, and with it all the GPU had been given -- the frame before's whole work, the CPU idle meanwhile (a
		// pass writing its casters' list for each shadow cascade as it drew them, 5 ms of a frame).
		const VkDeviceSize aligned = (static_cast<VkDeviceSize>(size) + 3u) & ~VkDeviceSize{ 3 };
		PendingBufferUpload op{ bufferId, static_cast<VkDeviceSize>(offset), 0, static_cast<VkDeviceSize>(size) };
		if (m_uploadRingMapped[m_currentFrame] && m_uploadRingUsed + aligned <= kUploadRingSize) {
			std::memcpy(static_cast<uint8_t*>(m_uploadRingMapped[m_currentFrame]) + m_uploadRingUsed, data, size);
			op.srcOffset = m_uploadRingUsed;
			m_uploadRingUsed += aligned;
		}
		else {
			VmaAllocation stagingMemory = VK_NULL_HANDLE;
			op.source = createStagingBuffer(size, stagingMemory, data);
			// Freed at this slot's next wait, the copy ended by then.
			m_retiredBuffers.push_back({ op.source, stagingMemory, kMaxFramesInFlight });
		}
		(m_uploadsFlushed ? m_lateUploadOps : m_uploadOps).push_back(op);
	}

	VkCommandBuffer VulkanRHI::recordLateUploads() {
		bool inits = false;
		{
			std::lock_guard lock(m_initsMutex);
			inits = !m_inits.empty();
		}
		if (!inits && m_lateUploadOps.empty() && m_lateTextureUploadOps.empty()) {
			return VK_NULL_HANDLE;
		}
		VkCommandBuffer& cmd = m_lateUploadCmds[m_currentFrame];
		if (cmd == VK_NULL_HANDLE) {
			VkCommandBufferAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			allocInfo.commandPool = m_sceneCommandPool;
			allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			allocInfo.commandBufferCount = 1;
			if (vkAllocateCommandBuffers(m_device, &allocInfo, &cmd) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to allocate the late uploads' command buffer");
				return VK_NULL_HANDLE;
			}
		}
		// The slot's previous use has ended: its fence was waited for at this frame's start.
		vkResetCommandBuffer(cmd, 0);
		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(cmd, &beginInfo);
		if (m_uploadRingAlloc[m_currentFrame] != VK_NULL_HANDLE && m_uploadRingUsed > 0) {
			vmaFlushAllocation(m_allocator, m_uploadRingAlloc[m_currentFrame], 0, m_uploadRingUsed);
		}
		// What was made since the last list first: the writes after are to what it holds.
		takeInits(cmd);
		recordTextureUploads(cmd, m_lateTextureUploadOps);
		for (const auto& op : m_lateUploadOps) {
			const auto* dst = getLive(m_buffers, op.dstId);
			if (!dst || !dst->buffer || op.size == 0) {
				continue;
			}
			const VkBufferCopy region{ op.srcOffset, op.dstOffset, op.size };
			vkCmdCopyBuffer(cmd, op.source ? op.source : m_uploadRing[m_currentFrame], dst->buffer, 1, &region);
		}
		// Before whatever of the list after it reads them, at any stage: a buffer of the frame's may be read as vertices,
		// indices, indirect draws or by any shader.
		VkMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr,
			0, nullptr);
		vkEndCommandBuffer(cmd);
		m_lateUploadOps.clear();
		return cmd;
	}

	// A texture written on the device thread goes the way a device-local buffer does: into this frame's upload ring, copied
	// at the start of the frame's list when written before it began, or after, in the command buffer of the slot's own
	// submitted just before the list (recordLateUploads). The other way, a submit waited for on the spot, waits for all
	// the GPU was given before it: the frames in flight, and the loading threads' texture copies (a 1024 x 1024 map
	// rewritten every frame waited out the GPU's frame before; the sky's colours baked again every tenth of a second while
	// the sun moves, 5 ms a time, and each level of the sky's light, 0.5-1 ms). Textures take the ring up to half, so the
	// frame's buffers still find room; past that, a staging buffer of its own, freed once the frame has ended. A write after
	// the list began lands on the GPU before all of the list, where the copy waited for went too, its layouts taken as
	// they are at the frame's submit: right for a texture the list only samples, as all the CPU writes are.
	void VulkanRHI::queueTextureUpload(const uint32_t textureId, const uint32_t x, const uint32_t y, const uint32_t w,
		const uint32_t h, const uint32_t mip, const uint32_t layer, const void* data, const size_t size) {
		waitForInFlightFrame();
		// Where a copy may start: on a whole texel of any format (RGBA32F's 16 bytes).
		const VkDeviceSize offset = (m_uploadRingUsed + 15u) & ~VkDeviceSize{ 15 };
		PendingTextureUpload op{ textureId, offset, x, y, w, h, mip, layer };
		if (m_uploadRingMapped[m_currentFrame] && offset + size <= kUploadRingSize / 2) {
			std::memcpy(static_cast<uint8_t*>(m_uploadRingMapped[m_currentFrame]) + offset, data, size);
			m_uploadRingUsed = (offset + size + 3u) & ~VkDeviceSize{ 3 };
		}
		else {
			VmaAllocation stagingMemory = VK_NULL_HANDLE;
			op.srcOffset = 0;
			op.source = createStagingBuffer(size, stagingMemory, data);
			m_retiredBuffers.push_back({ op.source, stagingMemory, kMaxFramesInFlight });
		}
		(m_uploadsFlushed ? m_lateTextureUploadOps : m_textureUploadOps).push_back(op);
	}

	UploadArena::Slice VulkanRHI::stageOffThread(const void* data, const size_t size) {
		auto slice = m_offThreadUploads ? m_offThreadUploads->take(size, 16) : UploadArena::Slice{};
		if (!slice) {
			RhiLog::error("VulkanRHI: no staging memory for a write of %zu bytes off the device's thread", size);
			return {};
		}
		std::memcpy(slice.data, data, size);
		vmaFlushAllocation(m_allocator, static_cast<VmaAllocation>(slice.allocation), slice.offset, size);
		return slice;
	}

	void VulkanRHI::queueBufferCopy(const uint32_t bufferId, const VkDeviceSize offset, const UploadArena::Slice& slice) {
		auto* buffer = getLive(m_buffers, bufferId);
		if (buffer && buffer->buffer) {
			waitForInFlightFrame();
			buffer = getLive(m_buffers, bufferId);
		}
		if (buffer && buffer->buffer) {
			if (buffer->mapped) {
				// Mapped by its owner on this thread meanwhile (mapBuffer): written as a write on this thread is.
				std::memcpy(static_cast<uint8_t*>(buffer->mapped) + offset, slice.data, slice.size);
				if (buffer->allocation != VK_NULL_HANDLE) {
					vmaFlushAllocation(m_allocator, buffer->allocation, offset, slice.size);
				}
			}
			else {
				PendingBufferUpload op{ bufferId, offset, static_cast<VkDeviceSize>(slice.offset), static_cast<VkDeviceSize>(slice.size),
					static_cast<VkBuffer>(slice.native) };
				(m_uploadsFlushed ? m_lateUploadOps : m_uploadOps).push_back(op);
			}
		}
		giveBackOffThread(slice);
	}

	void VulkanRHI::queueTextureCopy(const uint32_t textureId, const uint32_t x, const uint32_t y, const uint32_t w, const uint32_t h,
		const uint32_t mip, const uint32_t layer, const UploadArena::Slice& slice, const VkDeviceSize within)
	{
		if (getLive(m_textures, textureId)) {
			waitForInFlightFrame();
			PendingTextureUpload op{ textureId, static_cast<VkDeviceSize>(slice.offset) + within, x, y, w, h, mip, layer };
			op.source = static_cast<VkBuffer>(slice.native);
			(m_uploadsFlushed ? m_lateTextureUploadOps : m_textureUploadOps).push_back(op);
		}
	}

	void VulkanRHI::giveBackOffThread(const UploadArena::Slice& slice) {
		waitForInFlightFrame();
		m_offThreadUploads->giveBack(slice, m_slotWaits + kMaxFramesInFlight);
	}

	// The texture writes waiting in the ring recorded into `cmd`, ahead of whatever comes after them: at the start of
	// the frame, just before it (the late ones), or before a readback, so all land in the order they were asked for.
	void VulkanRHI::recordTextureUploads(const VkCommandBuffer cmd, std::vector<PendingTextureUpload>& ops) {
		if (ops.empty()) {
			return;
		}
		vmaFlushAllocation(m_allocator, m_uploadRingAlloc[m_currentFrame], 0, m_uploadRingUsed);
		// Every texture written turned to be copied into in one barrier, the copies, and every one turned back in another:
		// a barrier stops the GPU until all before it is done, and the ground's marks alone are a hundred tiles a frame.
		std::vector<VkTextureResource*> written;
		for (const auto& op : ops) {
			auto* texture = getLive(m_textures, op.dstId);
			if (texture && texture->image && std::find(written.begin(), written.end(), texture) == written.end()) {
				written.push_back(texture);
			}
		}
		transitionTextures(cmd, written, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		for (const auto& op : ops) {
			auto* texture = getLive(m_textures, op.dstId);
			if (!texture || !texture->image) {
				continue;
			}
			VkBufferImageCopy region{};
			region.bufferOffset = op.srcOffset;
			region.imageSubresource.aspectMask = aspectMaskForFormat(texture->format);
			region.imageSubresource.mipLevel = op.mip;
			region.imageSubresource.baseArrayLayer = op.layer;
			region.imageSubresource.layerCount = 1;
			region.imageOffset = { static_cast<int32_t>(op.x), static_cast<int32_t>(op.y), 0 };
			region.imageExtent = { op.w, op.h, 1 };
			vkCmdCopyBufferToImage(cmd, op.source ? op.source : m_uploadRing[m_currentFrame], texture->image,
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
		}
		transitionTextures(cmd, written, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		ops.clear();
	}

	void VulkanRHI::flushBufferUploads(const VkCommandBuffer cmd) {
		if (cmd == VK_NULL_HANDLE) {
			return;
		}
		if (m_uploadOps.empty() && m_textureUploadOps.empty()) {
			m_uploadsFlushed = true;
			return;
		}
		if (m_uploadRingAlloc[m_currentFrame] != VK_NULL_HANDLE && m_uploadRingUsed > 0) {
			vmaFlushAllocation(m_allocator, m_uploadRingAlloc[m_currentFrame], 0, m_uploadRingUsed);
		}
		for (const auto& op : m_uploadOps) {
			const auto* dst = getLive(m_buffers, op.dstId);
			if (!dst || !dst->buffer || op.size == 0) {
				continue;
			}
			VkBufferCopy copyRegion{};
			copyRegion.srcOffset = op.srcOffset;
			copyRegion.dstOffset = op.dstOffset;
			copyRegion.size = op.size;
			vkCmdCopyBuffer(cmd, op.source ? op.source : m_uploadRing[m_currentFrame], dst->buffer, 1, &copyRegion);
		}
		recordTextureUploads(cmd, m_textureUploadOps);
		VkMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
			| VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
			0, 1, &barrier, 0, nullptr, 0, nullptr);
		m_uploadOps.clear();
		m_uploadsFlushed = true;
	}

	void VulkanRHI::executeImmediate(const std::function<void(VkCommandBuffer)>& fn) {
		// What was made and not yet sent goes first: a resource's tracked layout is already the one its first contents
		// leave it in, so work on it submitted ahead of them would start from a layout the image is not in yet.
		sendInits();
		submitImmediate(fn);
	}

	void VulkanRHI::submitImmediate(const std::function<void(VkCommandBuffer)>& record, const std::function<void()>& afterSubmit) {
		Immediate immediate;
		{
			std::lock_guard lock(m_immediatesMutex);
			if (!m_immediates.empty()) {
				immediate = m_immediates.back();
				m_immediates.pop_back();
			}
		}
		if (immediate.pool == VK_NULL_HANDLE) {
			VkCommandPoolCreateInfo poolInfo{};
			poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
			poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
			poolInfo.queueFamilyIndex = m_graphicsQueueFamily;
			VkCommandBufferAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			allocInfo.commandBufferCount = 1;
			VkFenceCreateInfo fenceInfo{};
			fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
			if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &immediate.pool) != VK_SUCCESS
				|| (allocInfo.commandPool = immediate.pool, vkAllocateCommandBuffers(m_device, &allocInfo, &immediate.cmd)) != VK_SUCCESS
				|| vkCreateFence(m_device, &fenceInfo, nullptr, &immediate.fence) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: no command buffer for an immediate submit");
				if (immediate.fence != VK_NULL_HANDLE) {
					vkDestroyFence(m_device, immediate.fence, nullptr);
				}
				if (immediate.pool != VK_NULL_HANDLE) {
					vkDestroyCommandPool(m_device, immediate.pool, nullptr);
				}
				if (afterSubmit) {
					afterSubmit();
				}
				return;
			}
		}
		vkResetCommandPool(m_device, immediate.pool, 0);
		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		vkBeginCommandBuffer(immediate.cmd, &beginInfo);
		record(immediate.cmd);
		vkEndCommandBuffer(immediate.cmd);

		VkSubmitInfo submitInfo{};
		submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
		submitInfo.commandBufferCount = 1;
		submitInfo.pCommandBuffers = &immediate.cmd;
		bool submitted = false;
		{
			std::lock_guard lock(m_queueMutex);
			const VkResult result = noticedQueueSubmit(m_graphicsQueue, 1, &submitInfo, immediate.fence);
			submitted = result == VK_SUCCESS;
			if (!submitted) {
				RhiLog::fatal("VulkanRHI: an immediate submit failed (%d)", static_cast<int>(result));
			}
		}
		if (afterSubmit) {
			afterSubmit();
		}
		if (submitted) {
			noticedWaitForFences(m_device, 1, &immediate.fence, VK_TRUE, UINT64_MAX);
			vkResetFences(m_device, 1, &immediate.fence);
		}
		std::lock_guard lock(m_immediatesMutex);
		m_immediates.push_back(immediate);
	}

	void VulkanRHI::destroyImmediates() {
		std::lock_guard lock(m_immediatesMutex);
		for (const auto& immediate : m_immediates) {
			vkDestroyFence(m_device, immediate.fence, nullptr);
			vkDestroyCommandPool(m_device, immediate.pool, nullptr);
		}
		m_immediates.clear();
	}

	bool VulkanRHI::createDescriptorPool() {
		const std::array<VkDescriptorPoolSize, 6> poolSizes{ {
			{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2048 },
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048 },
			{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048 },
			{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 512 },
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 512 },
			{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256 },
		} };

		VkDescriptorPoolCreateInfo poolInfo{};
		poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
		poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
		poolInfo.maxSets = 2048;
		poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
		poolInfo.pPoolSizes = poolSizes.data();

		VkDescriptorPool pool = VK_NULL_HANDLE;
		if (vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &pool) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: failed to create descriptor pool");
			return false;
		}
		m_descriptorPools.push_back(pool);
		m_descriptorPool = pool;
		return true;
	}

	void VulkanRHI::destroyDescriptorPool() {
		for (const auto pool : m_descriptorPools) {
			vkDestroyDescriptorPool(m_device, pool, nullptr);
		}
		m_descriptorPools.clear();
		m_descriptorPool = VK_NULL_HANDLE;
	}

	VkDescriptorSet VulkanRHI::allocateVkDescriptorSet(const VkDescriptorSetLayout layout, VkDescriptorPool& pool) {
		std::lock_guard lock(m_descriptorPoolMutex);
		for (int attempt = 0; attempt < 2; ++attempt) {
			VkDescriptorSetAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
			allocInfo.descriptorPool = m_descriptorPool;
			allocInfo.descriptorSetCount = 1;
			allocInfo.pSetLayouts = &layout;
			VkDescriptorSet set = VK_NULL_HANDLE;
			const VkResult result = vkAllocateDescriptorSets(m_device, &allocInfo, &set);
			if (result == VK_SUCCESS) {
				pool = m_descriptorPool;
				return set;
			}
			if (attempt > 0 || (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)) {
				RhiLog::error("VulkanRHI: descriptor set allocation failed (%d)", static_cast<int>(result));
				return VK_NULL_HANDLE;
			}
			RhiLog::info("VulkanRHI: descriptor pool %zu is full, adding another", m_descriptorPools.size());
			if (!createDescriptorPool()) {
				return VK_NULL_HANDLE;
			}
		}
		return VK_NULL_HANDLE;
	}

	void VulkanRHI::destroyBufferInternal(VkBufferResource& buffer, const uint32_t id) {
		if (buffer.buffer != VK_NULL_HANDLE) {
			std::erase_if(m_uploadOps, [id](const PendingBufferUpload& op) { return op.dstId == id; });
			if (m_inited) {
				m_retiredBuffers.push_back({ buffer.buffer, buffer.allocation, kMaxFramesInFlight });
			}
			else {
				vmaDestroyBuffer(m_allocator, buffer.buffer, buffer.allocation);
			}
		}
	}

	bool VulkanRHI::inDeviceMemory(VmaAllocation allocation) const {
		VkMemoryPropertyFlags flags = 0;
		vmaGetAllocationMemoryProperties(m_allocator, allocation, &flags);
		return (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0;
	}

	RenderHardwareInterface::GpuMemory VulkanRHI::gpuMemory() const {
		auto memory = RenderHardwareInterface::gpuMemory();
		if (m_allocator != VK_NULL_HANDLE) {
			const VkPhysicalDeviceMemoryProperties* properties = nullptr;
			vmaGetMemoryProperties(m_allocator, &properties);
			VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
			vmaGetHeapBudgets(m_allocator, budgets);
			for (uint32_t heap = 0; heap < properties->memoryHeapCount; ++heap) {
				if (properties->memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
					memory.reserved += budgets[heap].statistics.blockBytes;
					memory.device = (std::max)(memory.device, static_cast<uint64_t>(properties->memoryHeaps[heap].size));
				}
			}
		}
		if (m_memoryBudget) {
			VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
			VkPhysicalDeviceMemoryProperties2 all{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 };
			all.pNext = &budget;
			vkGetPhysicalDeviceMemoryProperties2(m_physicalDevice, &all);
			for (uint32_t heap = 0; heap < all.memoryProperties.memoryHeapCount; ++heap) {
				(all.memoryProperties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? memory.taken : memory.takenHost) += budget.heapUsage[heap];
			}
		}
		return memory;
	}

	std::vector<RenderHardwareInterface::DriverGroup> VulkanRHI::driverGroups() const {
		return m_memoryReport ? m_memoryReport->groups(m_physicalDevice) : std::vector<DriverGroup>{};
	}

	BufferHandle VulkanRHI::createTransientBuffer(const VkDeviceSize size) {
		// Not createBuffer: that puts a large storage buffer in device-local memory, and this one is written
		// through its mapping.
		VkBufferResource resource{};
		resource.desc.size = size;
		resource.desc.usage = BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::Vertex | BufferUsage::Index;
		resource.desc.cpuAccess = CpuAccess::Write;
		resource.desc.debugName = "Transient";
		resource.desc.always = "what a frame writes for itself goes through it";
		resource.live = true;

		VkBufferCreateInfo bufferInfo{};
		bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bufferInfo.size = size;
		bufferInfo.usage = toVkBufferUsage(resource.desc.usage);
		share(bufferInfo);
		VmaAllocationCreateInfo allocInfo{};
		allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
		allocInfo.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo mapped{};
		if (vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &resource.buffer, &resource.allocation, &mapped) != VK_SUCCESS
			|| !mapped.pMappedData) {
			RhiLog::fatal("VulkanRHI: a mapped transient buffer of %zu bytes could not be created", static_cast<size_t>(size));
			return {};
		}
		resource.mapped = mapped.pMappedData;
		resource.persistentMapped = true;
		resource.inHostMemory = !inDeviceMemory(resource.allocation);
		trackBufferMemory(resource.desc, true, !resource.inHostMemory);
		BufferHandle handle{};
		handle.id = storeResource(m_buffers, std::move(resource));
		return handle;
	}

	void VulkanRHI::resetTransient() {
		// This slot's previous frame has finished: its region and overflow buffers are free again.
		for (const auto overflow : m_transientOverflow[m_currentFrame]) {
			destroyBuffer(overflow);
		}
		m_transientOverflow[m_currentFrame].clear();
		m_transientUsed[m_currentFrame] = 0;
		if (!m_transientBuffer || m_transientPeak <= m_transientRegion) {
			return;
		}
		// Too small last time. The other slot's frame may still read the old buffer; destroyBuffer keeps it
		// until that has finished, and the next allocation creates one sized to the peak.
		destroyBuffer(m_transientBuffer);
		m_transientBuffer = {};
		m_transientRegion = 0;
	}

	TransientAllocation VulkanRHI::allocTransient(const size_t size) {
		if (size == 0) {
			return {};
		}
		waitForInFlightFrame();
		if (!getLive(m_buffers, m_transientBuffer.id)) {
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
			m_transientAlign = (std::max)({ props.limits.minUniformBufferOffsetAlignment, props.limits.minStorageBufferOffsetAlignment, VkDeviceSize{ 16 } });
			VkDeviceSize region = VkDeviceSize{ 1 } << 20;
			while (region < m_transientPeak) {
				region *= 2;
			}
			m_transientBuffer = createTransientBuffer(region * kMaxFramesInFlight);
			m_transientRegion = m_transientBuffer ? region : 0;
			for (auto& used : m_transientUsed) {
				used = 0;
			}
		}

		auto& used = m_transientUsed[m_currentFrame];
		const VkDeviceSize offset = (used + m_transientAlign - 1) & ~(m_transientAlign - 1);
		m_transientPeak = (std::max)(m_transientPeak, offset + size);
		if (offset + size > m_transientRegion) {
			const auto overflow = createTransientBuffer(size);
			const auto* buffer = getLive(m_buffers, overflow.id);
			if (!buffer) {
				return {};
			}
			m_transientOverflow[m_currentFrame].push_back(overflow);
			return { overflow, 0, buffer->mapped };
		}
		used = offset + size;
		const VkDeviceSize base = m_currentFrame * m_transientRegion + offset;
		const auto* buffer = getLive(m_buffers, m_transientBuffer.id);
		return { m_transientBuffer, static_cast<uint32_t>(base), static_cast<uint8_t*>(buffer->mapped) + base };
	}

	BufferHandle VulkanRHI::createBuffer(const BufferDesc& desc, const void* initialData) {
		VkBufferResource resource{};
		resource.desc = desc;
		resource.live = true;

		VkBufferCreateInfo bufferInfo{};
		bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
		bufferInfo.size = desc.size < 16 ? 16 : desc.size;
		bufferInfo.usage = toVkBufferUsage(desc.usage);
		// A large storage buffer the CPU only writes lives in the GPU's memory, written through uploads. One the CPU reads
		// (Read, ReadWrite) is mapped, however large: in the GPU's memory mapBuffer had nothing to give for it.
		const bool gpuStorage = (desc.usage & BufferUsage::Storage) && desc.cpuAccess == CpuAccess::Write
			&& desc.size >= (1u << 20);
		// Always: a CpuAccess::None buffer is still written through updateBuffer's queued upload, and
		// cmdCopyBuffer can name any buffer as either end.
		bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		share(bufferInfo);

		VmaAllocationCreateInfo allocInfo{};
		// Read counts as host access too. Leaving it out put a buffer the caller declared it would read
		// into device-local memory, where vmaMapMemory cannot reach it -- so the one CpuAccess value
		// that names a GPU-to-CPU transfer was the one that could not be mapped.
		const bool hostMapped = !gpuStorage && desc.cpuAccess != CpuAccess::None;
		if (gpuStorage) {
			allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
			resource.deviceLocal = true;
		}
		else if (hostMapped) {
			allocInfo.usage = VMA_MEMORY_USAGE_AUTO;
			// One the CPU reads that the GPU fills by copies alone (a read back): memory the CPU caches. Asked as written in
			// order, it was given memory the CPU reads a word at a time across the bus -- a scene's need, 8500 words, read in
			// 5 ms. One a shader writes stays where the GPU writes it fast.
			const bool readBack = (desc.cpuAccess == CpuAccess::Read || desc.cpuAccess == CpuAccess::ReadWrite)
				&& !(desc.usage & BufferUsage::Storage);
			allocInfo.flags = (readBack ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)
				| VMA_ALLOCATION_CREATE_MAPPED_BIT;
		}
		else {
			allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
			resource.deviceLocal = true;
		}

		if (resource.deviceLocal) {
			allocInfo.flags |= allocationOfItsOwn(m_allocator, bufferInfo.size);
		}

		VmaAllocationInfo mapped{};
		VkResult allocResult = vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &resource.buffer, &resource.allocation, &mapped);
		if (allocResult != VK_SUCCESS && hostMapped) {
			allocInfo = {};
			allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
			resource.deviceLocal = true;
			allocResult = vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &resource.buffer, &resource.allocation, &mapped);
		}
		if (allocResult != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vmaCreateBuffer failed (%d)", static_cast<int>(allocResult));
			return {};
		}
		if (hostMapped && mapped.pMappedData) {
			resource.mapped = mapped.pMappedData;
			resource.persistentMapped = true;
			resource.deviceLocal = false;
		}

		// Without initial data the buffer is zeroed (RenderHardwareInterface::createBuffer): its memory, a block VMA
		// hands on, holds what was there before, as OpenGL's glBufferData(nullptr) does (that backend clears it too). A
		// pass that read one before anything wrote it -- bones of a frame slot not yet computed -- drew uninitialised
		// memory, different on every run. Mapped, written here; in device memory, copied from a staging buffer of its
		// own, or zeroed where it is by the GPU (zeros sent up through a staging buffer as large as the buffer were most of
		// what growing a buffer of the meshes took, MeshVaoRegistry::grow, seconds of a load), ahead of the next list.
		PendingInit init;
		const bool inDevice = !resource.mapped;
		if (!inDevice) {
			if (initialData) {
				std::memcpy(resource.mapped, initialData, desc.size);
			}
			else {
				std::memset(resource.mapped, 0, desc.size);
			}
			if (resource.allocation != VK_NULL_HANDLE) {
				vmaFlushAllocation(m_allocator, resource.allocation, 0, desc.size);
			}
		}
		else if (initialData) {
			init.kind = PendingInit::Kind::CopyBuffer;
			init.bytes = desc.size;
			init.staging = createStagingBuffer(desc.size, init.stagingMemory, initialData);
		}

		resource.inHostMemory = !inDeviceMemory(resource.allocation);
		trackBufferMemory(resource.desc, true, !resource.inHostMemory);
		BufferHandle handle{};
		handle.id = storeResource(m_buffers, std::move(resource));
		if (inDevice) {
			init.id = handle.id;
			queueInit(std::move(init));
		}
		return handle;
	}

	void VulkanRHI::destroyBuffer(const BufferHandle handle) {
		if (!onDeviceThread()) {
			post([this, handle] { destroyBuffer(handle); });
			return;
		}
		drainPosted();
		if (auto* buffer = getLive(m_buffers, handle.id)) {
			dropInits(handle.id, false);
			destroyBufferInternal(*buffer, handle.id);
			trackBufferMemory(buffer->desc, false, !buffer->inHostMemory);
			recycleResource(m_buffers, handle.id);
		}
	}

	void VulkanRHI::updateBuffer(const BufferHandle handle, size_t offset, size_t size, const void* data) {
		auto* buffer = getLive(m_buffers, handle.id);
		if (!buffer || !data) {
			return;
		}
		if (size == 0) {
			size = buffer->desc.size;
		}

		// Mapped memory is written here from any thread, as it is by its owner on one; the rest by the device's thread.
		if (buffer->mapped && buffer->persistentMapped) {
			if (offset + size > buffer->desc.size) {
				RhiLog::error("VulkanRHI: updateBuffer OOB offset=%zu size=%zu cap=%zu",
					offset, size, static_cast<size_t>(buffer->desc.size));
				return;
			}
			std::memcpy(static_cast<uint8_t*>(buffer->mapped) + offset, data, size);
			if (buffer->allocation != VK_NULL_HANDLE) {
				vmaFlushAllocation(m_allocator, buffer->allocation, offset, size);
			}
			return;
		}
		if (!onDeviceThread()) {
			if (offset + size > buffer->desc.size) {
				RhiLog::error("VulkanRHI: updateBuffer OOB offset=%zu size=%zu cap=%zu",
					offset, size, static_cast<size_t>(buffer->desc.size));
				return;
			}
			if (const auto slice = stageOffThread(data, size)) {
				post([this, id = handle.id, offset, slice] { queueBufferCopy(id, offset, slice); });
			}
			return;
		}
		drainPosted();
		if (buffer->mapped) {
			if (offset + size > buffer->desc.size) {
				RhiLog::error("VulkanRHI: updateBuffer OOB offset=%zu size=%zu cap=%zu",
					offset, size, static_cast<size_t>(buffer->desc.size));
				return;
			}
			std::memcpy(static_cast<uint8_t*>(buffer->mapped) + offset, data, size);
			if (buffer->allocation != VK_NULL_HANDLE) {
				vmaFlushAllocation(m_allocator, buffer->allocation, offset, size);
			}
			return;
		}
		queueBufferUpload(handle.id, offset, size, data);
	}

	void* VulkanRHI::mapBuffer(const BufferHandle handle, const MapMode mode) {
		// The device's thread's, as on every backend (RenderHardwareInterface::mapBuffer), a buffer mapped for good too.
		if (!onDeviceThread()) {
			RhiLog::error("VulkanRHI: a buffer mapped off the device's thread");
			return nullptr;
		}
		auto* buffer = getLive(m_buffers, handle.id);
		if (!buffer) {
			return nullptr;
		}
		// Memory the CPU caches holds what it read before the GPU wrote, where it is not kept coherent by the device.
		if (mode != MapMode::Write && buffer->allocation != VK_NULL_HANDLE) {
			vmaInvalidateAllocation(m_allocator, buffer->allocation, 0, VK_WHOLE_SIZE);
		}
		if (buffer->mapped) {
			return buffer->mapped;
		}
		void* mapped = nullptr;
		vmaMapMemory(m_allocator, buffer->allocation, &mapped);
		buffer->mapped = mapped;
		return mapped;
	}

	void VulkanRHI::unmapBuffer(const BufferHandle handle) {
		if (!onDeviceThread()) {
			RhiLog::error("VulkanRHI: a buffer unmapped off the device's thread");
			return;
		}
		auto* buffer = getLive(m_buffers, handle.id);
		if (!buffer || !buffer->mapped) {
			return;
		}
		if (buffer->allocation != VK_NULL_HANDLE) {
			vmaFlushAllocation(m_allocator, buffer->allocation, 0, VK_WHOLE_SIZE);
		}
		if (buffer->persistentMapped) {
			return;
		}
		vmaUnmapMemory(m_allocator, buffer->allocation);
		buffer->mapped = nullptr;
	}

	namespace {
		VkAccessFlags accessForLayout(const VkImageLayout layout) {
			switch (layout) {
			case VK_IMAGE_LAYOUT_UNDEFINED:
			case VK_IMAGE_LAYOUT_PREINITIALIZED:
				return 0;
			case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
				return VK_ACCESS_TRANSFER_WRITE_BIT;
			case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
				return VK_ACCESS_TRANSFER_READ_BIT;
			case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
				return VK_ACCESS_SHADER_READ_BIT;
			case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
				return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
			case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
				return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
			case VK_IMAGE_LAYOUT_GENERAL:
				return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
			case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
				return 0;
			default:
				return VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
			}
		}

		VkPipelineStageFlags stagesForLayout(const VkImageLayout layout) {
			switch (layout) {
			case VK_IMAGE_LAYOUT_UNDEFINED:
			case VK_IMAGE_LAYOUT_PREINITIALIZED:
				return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
			case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
			case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
				return VK_PIPELINE_STAGE_TRANSFER_BIT;
			case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
				return VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
			case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
				return VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
				return VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
			case VK_IMAGE_LAYOUT_GENERAL:
				return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
			case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
				return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
			default:
				return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			}
		}
	}

	void VulkanRHI::transitionImageLayout(const VkCommandBuffer cmd, const VkImage image, const VkFormat format,
		const VkImageLayout oldLayout, const VkImageLayout newLayout, const uint32_t layerCount, const uint32_t mipLevels)
	{
		if (oldLayout == newLayout) {
			return;
		}

		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.oldLayout = oldLayout;
		barrier.newLayout = newLayout;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = image;
		barrier.subresourceRange.aspectMask = aspectMaskForFormat(format);
		barrier.subresourceRange.baseMipLevel = 0;
		barrier.subresourceRange.levelCount = (std::max)(1u, mipLevels);
		barrier.subresourceRange.baseArrayLayer = 0;
		barrier.subresourceRange.layerCount = (std::max)(1u, layerCount);

		barrier.srcAccessMask = accessForLayout(oldLayout);
		barrier.dstAccessMask = accessForLayout(newLayout);
		vkCmdPipelineBarrier(cmd, stagesForLayout(oldLayout), stagesForLayout(newLayout), 0, 0, nullptr, 0, nullptr, 1, &barrier);
	}

	void VulkanRHI::ensureTextureLayout(VkCommandBuffer cmd, VkTextureResource& texture, const VkImageLayout newLayout) {
		if (!texture.image || texture.layout == newLayout) {
			return;
		}
		const uint32_t layers = (texture.desc.dimension == TextureDimension::Cube) ? 6u
			: (texture.desc.dimension == TextureDimension::Array)
			? static_cast<uint32_t>((std::max)(1u, static_cast<uint32_t>(texture.desc.depth)))
			: 1u;
		const uint32_t mips = (std::max)(1u, texture.desc.mipLevels);
		transitionImageLayout(cmd, texture.image, texture.format, texture.layout, newLayout, layers, mips);
		texture.layout = newLayout;
	}

	void VulkanRHI::transitionTextures(const VkCommandBuffer cmd, const std::vector<VkTextureResource*>& textures, const VkImageLayout newLayout) {
		std::vector<VkImageMemoryBarrier> barriers;
		VkPipelineStageFlags from = 0;
		for (auto* texture : textures) {
			if (!texture->image || texture->layout == newLayout) {
				continue;
			}
			VkImageMemoryBarrier& barrier = barriers.emplace_back();
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.oldLayout = texture->layout;
			barrier.newLayout = newLayout;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = texture->image;
			barrier.subresourceRange.aspectMask = aspectMaskForFormat(texture->format);
			barrier.subresourceRange.levelCount = (std::max)(1u, texture->desc.mipLevels);
			barrier.subresourceRange.layerCount = (texture->desc.dimension == TextureDimension::Cube) ? 6u
				: (texture->desc.dimension == TextureDimension::Array) ? (std::max)(1u, static_cast<uint32_t>(texture->desc.depth)) : 1u;
			barrier.srcAccessMask = accessForLayout(texture->layout);
			barrier.dstAccessMask = accessForLayout(newLayout);
			from |= stagesForLayout(texture->layout);
			texture->layout = newLayout;
		}
		if (!barriers.empty()) {
			vkCmdPipelineBarrier(cmd, from, stagesForLayout(newLayout), 0, 0, nullptr, 0, nullptr,
				static_cast<uint32_t>(barriers.size()), barriers.data());
		}
	}

	void VulkanRHI::generateMipmaps(VkCommandBuffer cmd, VkTextureResource& texture) {
		const uint32_t mipLevels = (std::max)(1u, texture.desc.mipLevels);
		if (mipLevels <= 1 || !texture.image) {
			return;
		}
		const uint32_t layers = (texture.desc.dimension == TextureDimension::Cube) ? 6u
			: (texture.desc.dimension == TextureDimension::Array)
			? static_cast<uint32_t>((std::max)(1u, static_cast<uint32_t>(texture.desc.depth)))
			: 1u;

		ensureTextureLayout(cmd, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

		int32_t mipWidth = static_cast<int32_t>(texture.desc.width);
		int32_t mipHeight = static_cast<int32_t>(texture.desc.height);
		for (uint32_t i = 1; i < mipLevels; ++i) {
			VkImageMemoryBarrier barrier{};
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.image = texture.image;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.subresourceRange.aspectMask = aspectMaskForFormat(texture.format);
			barrier.subresourceRange.baseArrayLayer = 0;
			barrier.subresourceRange.layerCount = layers;
			barrier.subresourceRange.levelCount = 1;
			barrier.subresourceRange.baseMipLevel = i - 1;
			barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, 1, &barrier);

			VkImageBlit blit{};
			blit.srcOffsets[0] = { 0, 0, 0 };
			blit.srcOffsets[1] = { mipWidth, mipHeight, 1 };
			blit.srcSubresource.aspectMask = aspectMaskForFormat(texture.format);
			blit.srcSubresource.mipLevel = i - 1;
			blit.srcSubresource.baseArrayLayer = 0;
			blit.srcSubresource.layerCount = layers;
			blit.dstOffsets[0] = { 0, 0, 0 };
			blit.dstOffsets[1] = { mipWidth > 1 ? mipWidth / 2 : 1, mipHeight > 1 ? mipHeight / 2 : 1, 1 };
			blit.dstSubresource.aspectMask = aspectMaskForFormat(texture.format);
			blit.dstSubresource.mipLevel = i;
			blit.dstSubresource.baseArrayLayer = 0;
			blit.dstSubresource.layerCount = layers;
			vkCmdBlitImage(cmd, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

			barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
			barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				0, 0, nullptr, 0, nullptr, 1, &barrier);

			if (mipWidth > 1) mipWidth /= 2;
			if (mipHeight > 1) mipHeight /= 2;
		}

		VkImageMemoryBarrier barrier{};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.image = texture.image;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.subresourceRange.aspectMask = aspectMaskForFormat(texture.format);
		barrier.subresourceRange.baseMipLevel = mipLevels - 1;
		barrier.subresourceRange.levelCount = 1;
		barrier.subresourceRange.baseArrayLayer = 0;
		barrier.subresourceRange.layerCount = layers;
		barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			0, 0, nullptr, 0, nullptr, 1, &barrier);
		texture.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}

	void VulkanRHI::queueInit(PendingInit init) {
		std::unique_lock lock(m_initsMutex);
		m_initBytes += init.bytes;
		m_inits.push_back(std::move(init));
		const bool full = m_initBytes > kPendingInitBytes;
		lock.unlock();
		// A load making textures faster than frames take them (or with no frames at all, before the engine starts):
		// sent by the thread making them, so the staging buffers waiting stay bounded.
		if (full) {
			sendInits();
		}
	}

	void VulkanRHI::dropInits(const uint32_t id, const bool image) {
		std::lock_guard lock(m_initsMutex);
		std::erase_if(m_inits, [&](const PendingInit& init) {
			if (init.id != id || init.image() != image) {
				return false;
			}
			destroyStagingBuffer(init.staging, init.stagingMemory);
			m_initBytes -= init.bytes;
			return true;
		});
	}

	// All the images turned to be written in one barrier, the copies, clears and fills, each image's levels blitted down
	// where it asked, and every image turned to where it rests in one barrier more: a barrier stops the GPU until all
	// before it is done, and a load makes hundreds of textures between two frames.
	void VulkanRHI::recordInits(const VkCommandBuffer cmd, const std::vector<PendingInit>& inits) {
		const auto range = [](const VkTextureResource& texture, const PendingInit& init) {
			VkImageSubresourceRange subresources{};
			subresources.aspectMask = aspectMaskForFormat(texture.format);
			subresources.levelCount = init.levels;
			subresources.layerCount = init.layers;
			return subresources;
		};
		std::vector<VkImageMemoryBarrier> barriers;
		for (const auto& init : inits) {
			const auto* texture = init.image() ? getLive(m_textures, init.id) : nullptr;
			if (!texture || !texture->image) {
				continue;
			}
			VkImageMemoryBarrier& barrier = barriers.emplace_back();
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
			barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = texture->image;
			barrier.subresourceRange = range(*texture, init);
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		}
		if (!barriers.empty()) {
			vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr,
				static_cast<uint32_t>(barriers.size()), barriers.data());
		}
		barriers.clear();

		for (const auto& init : inits) {
			if (!init.image()) {
				const auto* buffer = getLive(m_buffers, init.id);
				if (!buffer || !buffer->buffer) {
					continue;
				}
				if (init.kind == PendingInit::Kind::CopyBuffer) {
					const VkBufferCopy region{ 0, 0, static_cast<VkDeviceSize>(init.bytes) };
					vkCmdCopyBuffer(cmd, init.staging, buffer->buffer, 1, &region);
				}
				else {
					vkCmdFillBuffer(cmd, buffer->buffer, 0, VK_WHOLE_SIZE, 0u);
				}
				continue;
			}
			const auto* texture = getLive(m_textures, init.id);
			if (!texture || !texture->image) {
				continue;
			}
			VkImageLayout at = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			if (init.kind == PendingInit::Kind::UploadImage) {
				vkCmdCopyBufferToImage(cmd, init.staging, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					static_cast<uint32_t>(init.regions.size()), init.regions.data());
				if (init.mips) {
					// On a copy of what the resource holds: its own layout is already where the image will rest.
					VkTextureResource levels{};
					levels.image = texture->image;
					levels.format = texture->format;
					levels.desc = texture->desc;
					levels.desc.mipLevels = init.levels;
					levels.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
					generateMipmaps(cmd, levels);
					at = levels.layout;
				}
			}
			else {
				const auto subresources = range(*texture, init);
				if (subresources.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
					// A block compressed image cannot be cleared; its levels are all written before it is read.
					if (!isBlockCompressed(texture->desc.format)) {
						const VkClearColorValue zero{};
						vkCmdClearColorImage(cmd, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &subresources);
					}
				}
				else {
					const VkClearDepthStencilValue zero{};
					vkCmdClearDepthStencilImage(cmd, texture->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &subresources);
				}
			}
			if (at == init.layout) {
				continue;
			}
			VkImageMemoryBarrier& barrier = barriers.emplace_back();
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.oldLayout = at;
			barrier.newLayout = init.layout;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = texture->image;
			barrier.subresourceRange = range(*texture, init);
			barrier.srcAccessMask = accessForLayout(at);
			barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		}
		// Before whatever reads or writes them after, at any stage.
		VkMemoryBarrier written{};
		written.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		written.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		written.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			0, 1, &written, 0, nullptr, static_cast<uint32_t>(barriers.size()), barriers.empty() ? nullptr : barriers.data());
	}

	bool VulkanRHI::takeInits(const VkCommandBuffer cmd) {
		std::lock_guard lock(m_initsMutex);
		if (m_inits.empty()) {
			return false;
		}
		recordInits(cmd, m_inits);
		for (const auto& init : m_inits) {
			if (init.staging != VK_NULL_HANDLE) {
				m_retiredBuffers.push_back({ init.staging, init.stagingMemory, kMaxFramesInFlight });
			}
		}
		m_inits.clear();
		m_initBytes = 0;
		return true;
	}

	void VulkanRHI::sendInits() {
		std::unique_lock lock(m_initsMutex);
		if (m_inits.empty() || m_device == VK_NULL_HANDLE) {
			return;
		}
		std::vector<PendingInit> inits;
		inits.swap(m_inits);
		m_initBytes = 0;
		// Submitted: a list submitted after it runs after it, so the lock is let go before the wait.
		submitImmediate([&](const VkCommandBuffer cmd) { recordInits(cmd, inits); }, [&] { lock.unlock(); });
		for (const auto& init : inits) {
			destroyStagingBuffer(init.staging, init.stagingMemory);
		}
	}

	void VulkanRHI::copyBufferToImage(const VkCommandBuffer cmd, const VkBuffer buffer, const VkImage image,
		const uint32_t width, const uint32_t height, const uint32_t layer, const uint32_t mip)
	{
		VkBufferImageCopy region{};
		region.bufferOffset = 0;
		region.bufferRowLength = 0;
		region.bufferImageHeight = 0;
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.mipLevel = mip;
		region.imageSubresource.baseArrayLayer = layer;
		region.imageSubresource.layerCount = 1;
		region.imageOffset = { 0, 0, 0 };
		region.imageExtent = { width, height, 1 };
		vkCmdCopyBufferToImage(cmd, buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}

	void VulkanRHI::createImageObjects(VkTextureResource& out, const TextureDesc& desc, uint32_t& mipLevels, uint32_t& arrayLayers) {
		out.desc = desc;
		out.format = vkFormatOf(desc.format);

		// The desc as made (vulkanTextureDesc: madeMipLevels), kept on the resource: every barrier and mip walk counts by it.
		mipLevels = desc.mipLevels;
		arrayLayers = 1;
		VkImageCreateFlags flags = 0;
		VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D;
		if (desc.dimension == TextureDimension::Cube) {
			arrayLayers = 6;
			flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
			viewType = VK_IMAGE_VIEW_TYPE_CUBE;
		}
		else if (desc.dimension == TextureDimension::Array) {
			arrayLayers = (std::max)(1u, static_cast<uint32_t>(desc.depth));
			viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		}
		const bool volume = desc.dimension == TextureDimension::Tex3D;
		if (volume) {
			viewType = VK_IMAGE_VIEW_TYPE_3D;
		}

		VkImageCreateInfo imageInfo{};
		imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
		imageInfo.flags = flags;
		imageInfo.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
		imageInfo.extent = { (std::max)(1u, desc.width), (std::max)(1u, desc.height), volume ? (std::max)(1u, desc.depth) : 1u };
		imageInfo.mipLevels = mipLevels;
		imageInfo.arrayLayers = arrayLayers;
		imageInfo.format = out.format;
		imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
		imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		// Transfer destination always: a texture created without data is cleared to zero below. Transfer
		// source always: mip generation blits from the level above, and readbackTexture copies or blits out
		// of any texture -- without it a stage dump of a G-buffer target was a validation error.
		imageInfo.usage = toVkImageUsage(desc.usage) | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		// Written by compute shaders only where the device can in this format: otherwise an error, and the texture as the
		// rest of its usage makes it (nothing then binds it to be written: updateDescriptorSets).
		if (imageInfo.usage & VK_IMAGE_USAGE_STORAGE_BIT) {
			VkFormatProperties formatProps{};
			vkGetPhysicalDeviceFormatProperties(m_physicalDevice, out.format, &formatProps);
			if (!(formatProps.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) || desc.sampleCount > 1) {
				RhiLog::error("VulkanRHI: texture format %u cannot be written by compute shaders here", static_cast<uint32_t>(desc.format));
				imageInfo.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
			}
		}
		imageInfo.samples = toVkSampleCount(desc.sampleCount);
		share(imageInfo, sharedTexture(desc));

		VmaAllocationCreateInfo allocInfo{};
		allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		allocInfo.flags = allocationOfItsOwn(m_allocator, textureBytes(desc));
		if (vmaCreateImage(m_allocator, &imageInfo, &allocInfo, &out.image, &out.allocation, nullptr) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vmaCreateImage failed");
		}

		VkImageViewCreateInfo viewInfo{};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = out.image;
		viewInfo.viewType = viewType;
		viewInfo.format = out.format;
		viewInfo.subresourceRange.aspectMask = aspectMaskForFormat(out.format);
		viewInfo.subresourceRange.baseMipLevel = 0;
		viewInfo.subresourceRange.levelCount = mipLevels;
		viewInfo.subresourceRange.baseArrayLayer = 0;
		viewInfo.subresourceRange.layerCount = arrayLayers;
		if (desc.swizzle == TextureSwizzle::Grey) {
			viewInfo.components = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE };
		}
		if (vkCreateImageView(m_device, &viewInfo, nullptr, &out.view) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkCreateImageView failed");
		}
		if (viewInfo.subresourceRange.aspectMask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
			viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			if (vkCreateImageView(m_device, &viewInfo, nullptr, &out.sampledView) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: vkCreateImageView failed for a depth texture's depth");
			}
		}
		// A storage image's levels, each a view of its own: a storage descriptor is one level, its texels as they are.
		if (imageInfo.usage & VK_IMAGE_USAGE_STORAGE_BIT) {
			viewInfo.subresourceRange.aspectMask = aspectMaskForFormat(out.format);
			viewInfo.subresourceRange.levelCount = 1;
			viewInfo.components = {};
			out.storageViews.assign(mipLevels, VK_NULL_HANDLE);
			for (uint32_t level = 0; level < mipLevels; ++level) {
				viewInfo.subresourceRange.baseMipLevel = level;
				if (vkCreateImageView(m_device, &viewInfo, nullptr, &out.storageViews[level]) != VK_SUCCESS) {
					RhiLog::fatal("VulkanRHI: vkCreateImageView failed for a storage image's level");
				}
			}
		}
	}

	VulkanRHI::PendingInit VulkanRHI::createImage(VkTextureResource& out, const TextureDesc& desc, const void* data) {
		PendingInit init;
		createImageObjects(out, desc, init.levels, init.layers);
		init.kind = PendingInit::Kind::UploadImage;
		init.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		if (data && desc.dimension == TextureDimension::Tex3D) {
			// A volume: its slices one after another, front to back, all copied in one region.
			const uint32_t depth = (std::max)(1u, desc.depth);
			init.bytes = imageBytes(desc.format, desc.width, desc.height) * depth;
			auto& region = init.regions.emplace_back();
			region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			region.imageSubresource.layerCount = 1;
			region.imageExtent = { desc.width, desc.height, depth };
		}
		else if (data && desc.dimension == TextureDimension::Tex2D && desc.sampleCount <= 1) {
			init.bytes = imageBytes(desc.format, desc.width, desc.height);
			auto& region = init.regions.emplace_back();
			region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			region.imageSubresource.layerCount = 1;
			region.imageExtent = { desc.width, desc.height, 1 };
			init.mips = init.levels > 1 && buildsMipChain(desc.format);
			if (init.levels > 1 && !init.mips) {
				// The levels past the first zero, as on every backend (buildsMipChain): copied from zeros after the first's
				// texels, each where a copy may start (a multiple of 4 and of its texel or block).
				const uint32_t texel = (std::max)(1u, bytesPerPixel(desc.format));
				const size_t step = std::lcm(std::lcm(size_t{ texel }, size_t{ 4 }), size_t{ 16 });
				for (uint32_t level = 1; level < init.levels; ++level) {
					const uint32_t w = (std::max)(1u, desc.width >> level);
					const uint32_t h = (std::max)(1u, desc.height >> level);
					const size_t offset = (init.bytes + step - 1) / step * step;
					auto& zero = init.regions.emplace_back();
					zero.bufferOffset = offset;
					zero.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
					zero.imageSubresource.mipLevel = level;
					zero.imageSubresource.layerCount = 1;
					zero.imageExtent = { w, h, 1 };
					init.bytes = offset + imageBytes(desc.format, w, h);
				}
			}
		}
		else {
			// Zero, as OpenGL drivers hand it back. Uninitialised memory read by a pass before anything rendered into it
			// made early frames differ between runs, and TAA kept the difference. Render passes leave their attachments
			// in SHADER_READ_ONLY, so a sampled texture rests there from the start. Otherwise one read before anything
			// renders into it -- a history buffer on its first frame -- is sampled while still in COLOR_ATTACHMENT.
			init.kind = PendingInit::Kind::ClearImage;
			init.layout = (desc.usage & TextureUsage::Sampled)
				? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
				: (desc.usage & TextureUsage::DepthStencilAttachment)
					? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
					: ((desc.usage & TextureUsage::ColorAttachment)
						? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
						: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		}
		if (init.bytes > 0 && out.image != VK_NULL_HANDLE) {
			const size_t given = desc.dimension == TextureDimension::Tex3D
				? imageBytes(desc.format, desc.width, desc.height) * (std::max)(1u, desc.depth)
				: imageBytes(desc.format, desc.width, desc.height);
			init.staging = createStagingBuffer(init.bytes, init.stagingMemory, given >= init.bytes ? data : nullptr);
			if (given < init.bytes) {
				// The first level's texels, zeros after them.
				VmaAllocationInfo info{};
				vmaGetAllocationInfo(m_allocator, init.stagingMemory, &info);
				if (info.pMappedData) {
					std::memcpy(info.pMappedData, data, given);
					std::memset(static_cast<uint8_t*>(info.pMappedData) + given, 0, init.bytes - given);
					vmaFlushAllocation(m_allocator, init.stagingMemory, 0, init.bytes);
				}
			}
		}
		// Where the image rests once its contents are in: what every list recorded after its handle is given finds it in,
		// the contents going on the GPU ahead of them.
		out.layout = init.layout;
		return init;
	}

	void VulkanRHI::destroyTextureInternal(VkTextureResource& texture) {
		if (texture.view != VK_NULL_HANDLE) {
			vkDestroyImageView(m_device, texture.view, nullptr);
		}
		for (const auto view : texture.storageViews) {
			if (view != VK_NULL_HANDLE) {
				vkDestroyImageView(m_device, view, nullptr);
			}
		}
		texture.storageViews.clear();
		if (texture.sampledView != VK_NULL_HANDLE) {
			vkDestroyImageView(m_device, texture.sampledView, nullptr);
		}
		if (texture.image != VK_NULL_HANDLE) {
			vmaDestroyImage(m_allocator, texture.image, texture.allocation);
		}
	}

	namespace {
		// The usage Vulkan needs on top of what the caller asked for.
		TextureDesc vulkanTextureDesc(const TextureDesc& desc, const bool hasData) {
			TextureDesc fixed = desc;
			fixed.mipLevels = madeMipLevels(desc);
			if (hasData || (fixed.usage & TextureUsage::Sampled)) {
				fixed.usage = fixed.usage | TextureUsage::TransferDst;
			}
			if (fixed.dimension == TextureDimension::Cube) {
				// Cubes are filled via updateCubeFace; always allow transfer + sampling.
				fixed.usage = fixed.usage | TextureUsage::TransferDst | TextureUsage::Sampled;
			}
			if (fixed.mipLevels > 1) {
				fixed.usage = fixed.usage | TextureUsage::TransferSrc | TextureUsage::TransferDst;
			}
			// Blit / layout transitions between passes need transfer usage on RT textures.
			if ((fixed.usage & TextureUsage::ColorAttachment) || (fixed.usage & TextureUsage::DepthStencilAttachment)) {
				fixed.usage = fixed.usage | TextureUsage::TransferSrc | TextureUsage::TransferDst;
			}
			if (!(fixed.usage & TextureUsage::Sampled) && !(fixed.usage & TextureUsage::ColorAttachment)
				&& !(fixed.usage & TextureUsage::DepthStencilAttachment)) {
				fixed.usage = fixed.usage | TextureUsage::Sampled;
			}
			return fixed;
		}
	}

	TextureHandle VulkanRHI::createTexture(const TextureDesc& desc, const void* asked) {
		const void* data = takesTexelsAtCreation(desc, asked) ? asked : nullptr;
		const TextureDesc fixed = vulkanTextureDesc(desc, data != nullptr);
		VkTextureResource resource{};
		auto init = createImage(resource, fixed, data);
		const bool made = resource.image != VK_NULL_HANDLE;
		if (made) {
			trackTextureMemory(resource.desc, true);
		}

		TextureHandle handle{};
		handle.id = storeResource(m_textures, std::move(resource));
		if (made) {
			init.id = handle.id;
			queueInit(std::move(init));
		}
		return handle;
	}

	// Every level in one staging buffer, one after another, copied in one go.
	TextureHandle VulkanRHI::createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) {
		const uint32_t levelCount = (std::max)(1u, desc.mipLevels);
		if (desc.dimension != TextureDimension::Tex2D || desc.sampleCount > 1 || levels.size() != levelCount
			|| std::find(levels.begin(), levels.end(), nullptr) != levels.end()) {
			return RenderHardwareInterface::createTextureLevels(desc, levels);
		}
		VkTextureResource resource{};
		PendingInit init;
		createImageObjects(resource, vulkanTextureDesc(desc, true), init.levels, init.layers);
		if (resource.image == VK_NULL_HANDLE) {
			return {};
		}
		init.kind = PendingInit::Kind::UploadImage;
		init.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		init.regions.resize(levelCount);
		std::vector<size_t> levelBytes(levelCount);
		for (uint32_t level = 0; level < levelCount; ++level) {
			const uint32_t w = (std::max)(1u, desc.width >> level);
			const uint32_t h = (std::max)(1u, desc.height >> level);
			auto& region = init.regions[level];
			region.bufferOffset = init.bytes;
			region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			region.imageSubresource.mipLevel = level;
			region.imageSubresource.layerCount = 1;
			region.imageExtent = { w, h, 1 };
			levelBytes[level] = imageBytes(desc.format, w, h);
			// A block compressed copy starts on a whole block, which the 16 bytes keep for both sizes.
			init.bytes += (levelBytes[level] + 15u) & ~size_t{ 15 };
		}
		init.staging = createStagingBuffer(init.bytes, init.stagingMemory, nullptr);
		void* mapped = nullptr;
		vmaMapMemory(m_allocator, init.stagingMemory, &mapped);
		for (uint32_t level = 0; level < levelCount; ++level) {
			std::memcpy(static_cast<char*>(mapped) + init.regions[level].bufferOffset, levels[level], levelBytes[level]);
		}
		vmaFlushAllocation(m_allocator, init.stagingMemory, 0, init.bytes);
		vmaUnmapMemory(m_allocator, init.stagingMemory);
		resource.layout = init.layout;

		trackTextureMemory(resource.desc, true);
		TextureHandle handle{};
		handle.id = storeResource(m_textures, std::move(resource));
		init.id = handle.id;
		queueInit(std::move(init));
		return handle;
	}

	void VulkanRHI::destroyTexture(const TextureHandle texture) {
		if (!onDeviceThread()) {
			post([this, texture] { destroyTexture(texture); });
			return;
		}
		drainPosted();
		if (auto* tex = getLive(m_textures, texture.id)) {
			dropInits(texture.id, true);
			if (tex->image != VK_NULL_HANDLE) {
				trackTextureMemory(tex->desc, false);
			}
			if (m_inited) {
				m_retiredTextures.push_back({ *tex, kMaxFramesInFlight });
			}
			else {
				destroyTextureInternal(*tex);
			}
			recycleResource(m_textures, texture.id);
		}
	}

	// The images and their views traded under the two slots, what is still to be written into either following its image,
	// and every set written with either written again: a set holds the view itself, not the handle.
	void VulkanRHI::exchangeTextures(const TextureHandle texture, const TextureHandle other) {
		if (!onDeviceThread()) {
			post([this, texture, other] { exchangeTextures(texture, other); });
			return;
		}
		drainPosted();
		const auto traded = [&](const uint64_t id) {
			return id == texture.id ? uint64_t{ other.id } : id == other.id ? uint64_t{ texture.id } : id;
		};
		{
			// The images traded under the lock the pending contents are recorded under: a thread sending them (sendInits)
			// finds each one's image by its handle, and an image traded halfway through its record took the other's
			// copies -- a whole chain copied into the few levels it replaced, past their end, and the device lost.
			std::lock_guard lock(m_initsMutex);
			auto* a = getLive(m_textures, texture.id);
			auto* b = getLive(m_textures, other.id);
			if (!a || !b || a == b) {
				return;
			}
			std::swap(a->image, b->image);
			std::swap(a->allocation, b->allocation);
			std::swap(a->view, b->view);
			std::swap(a->sampledView, b->sampledView);
			std::swap(a->storageViews, b->storageViews);
			std::swap(a->format, b->format);
			std::swap(a->layout, b->layout);
			std::swap(a->desc, b->desc);
			for (auto& init : m_inits) {
				if (init.image()) {
					init.id = static_cast<uint32_t>(traded(init.id));
				}
			}
		}
		for (auto* ops : { &m_textureUploadOps, &m_lateTextureUploadOps }) {
			for (auto& op : *ops) {
				op.dstId = static_cast<uint32_t>(traded(op.dstId));
			}
		}

		std::vector<VkWriteDescriptorSet> writes;
		std::vector<VkDescriptorImageInfo> infos;
		std::vector<size_t> firsts;
		m_descriptorSets.forEachLive([&](uint32_t, VkDescriptorSetResource& set) {
			const auto* layout = getLive(m_descriptorSetLayouts, set.layoutHandle.id);
			if (!layout) {
				return;
			}
			bool detached = false;
			for (const auto& [binding, contents] : set.written) {
				const auto declared = std::find_if(layout->desc.bindings.begin(), layout->desc.bindings.end(),
					[&](const DescriptorSetLayoutBinding& each) { return each.binding == binding; });
				if (declared == layout->desc.bindings.end()
					|| (declared->type != DescriptorType::CombinedImageSampler && declared->type != DescriptorType::StorageImage)) {
					continue;
				}
				// Two words an element: the texture and its sampler, or the texture and the level written.
				for (size_t element = 0; element + 1 < contents.size(); element += 2) {
					if (contents[element] != texture.id && contents[element] != other.id) {
						continue;
					}
					const auto* now = getLive(m_textures, static_cast<uint32_t>(contents[element]));
					if (!now) {
						continue;
					}
					VkDescriptorImageInfo info{};
					if (declared->type == DescriptorType::CombinedImageSampler) {
						const auto* sampler = getLive(m_samplers, static_cast<uint32_t>(contents[element + 1]));
						info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
						info.imageView = now->sampledView ? now->sampledView : now->view;
						info.sampler = sampler ? sampler->sampler : m_defaultSampler;
					}
					else {
						if (contents[element + 1] >= now->storageViews.size()) {
							continue;
						}
						info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
						info.imageView = now->storageViews[contents[element + 1]];
					}
					// Written once the frame that may still bind it has its own copy (detachBoundSet).
					if (!detached && boundInUnfinishedList(set.set)) {
						detachBoundSet(set, *layout);
					}
					detached = true;
					VkWriteDescriptorSet write{};
					write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					write.dstSet = set.set;
					write.dstBinding = binding;
					write.dstArrayElement = static_cast<uint32_t>(element / 2);
					write.descriptorCount = 1;
					write.descriptorType = toVkDescriptorType(declared->type);
					writes.push_back(write);
					firsts.push_back(infos.size());
					infos.push_back(info);
				}
			}
		});
		for (size_t i = 0; i < writes.size(); ++i) {
			writes[i].pImageInfo = infos.data() + firsts[i];
		}
		if (!writes.empty()) {
			vkUpdateDescriptorSets(m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
		}
	}

	void VulkanRHI::updateTexture(const TextureHandle tex, const uint32_t x, const uint32_t y,
		const uint32_t w, const uint32_t h, const TextureFormat, const void* data, const uint32_t mip, const uint32_t layer)
	{
		const auto* texture = getLive(m_textures, tex.id);
		if (!texture || !data || w == 0 || h == 0) {
			return;
		}
		if (!onDeviceThread()) {
			if (const auto slice = stageOffThread(data, imageBytes(texture->desc.format, w, h))) {
				post([=, this] {
					queueTextureCopy(tex.id, x, y, w, h, mip, layer, slice, 0);
					giveBackOffThread(slice);
				});
			}
			return;
		}
		drainPosted();
		queueTextureUpload(tex.id, x, y, w, h, mip, layer, data, imageBytes(texture->desc.format, w, h));
	}

	// A cube's face is its layer: written as any texture's region is (queueTextureUpload).
	void VulkanRHI::updateCubeFace(const TextureHandle tex, const uint32_t face, const uint32_t mip, const void* data) {
		const auto* texture = getLive(m_textures, tex.id);
		if (!texture || !data || texture->desc.dimension != TextureDimension::Cube || face > 5) {
			return;
		}
		const uint32_t w = (std::max)(texture->desc.width >> mip, 1u);
		const uint32_t h = (std::max)(texture->desc.height >> mip, 1u);
		if (!onDeviceThread()) {
			if (const auto slice = stageOffThread(data, static_cast<size_t>(w) * h * bytesPerPixel(texture->desc.format))) {
				post([=, this] {
					queueTextureCopy(tex.id, 0, 0, w, h, mip, face, slice, 0);
					giveBackOffThread(slice);
				});
			}
			return;
		}
		drainPosted();
		queueTextureUpload(tex.id, 0, 0, w, h, mip, face, data, static_cast<size_t>(w) * h * bytesPerPixel(texture->desc.format));
	}

	void VulkanRHI::updateCubeMip(const TextureHandle tex, const uint32_t mip, const void* packed6Faces, const size_t faceBytes) {
		const auto* texture = getLive(m_textures, tex.id);
		if (!texture || !packed6Faces || faceBytes == 0 || texture->desc.dimension != TextureDimension::Cube) {
			return;
		}
		const uint32_t w = (std::max)(texture->desc.width >> mip, 1u);
		const uint32_t h = (std::max)(texture->desc.height >> mip, 1u);
		if (!onDeviceThread()) {
			// One slice for the six faces, each face's copy from its part.
			if (const auto slice = stageOffThread(packed6Faces, faceBytes * 6)) {
				post([=, this] {
					for (uint32_t face = 0; face < 6; ++face) {
						queueTextureCopy(tex.id, 0, 0, w, h, mip, face, slice, static_cast<VkDeviceSize>(face * faceBytes));
					}
					giveBackOffThread(slice);
				});
			}
			return;
		}
		drainPosted();
		for (uint32_t face = 0; face < 6; ++face) {
			queueTextureUpload(tex.id, 0, 0, w, h, mip, face, static_cast<const uint8_t*>(packed6Faces) + face * faceBytes, faceBytes);
		}
	}

	uint64_t VulkanRHI::getNativeTextureId(const TextureHandle tex) const {
		if (const auto* texture = getLive(m_textures, tex.id)) {
			return reinterpret_cast<uint64_t>(texture->view);
		}
		return 0;
	}

	SamplerHandle VulkanRHI::createSampler(const SamplerDesc& desc) {
		VkSamplerCreateInfo samplerInfo{};
		samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
		samplerInfo.magFilter = toVkFilter(desc.magFilter);
		samplerInfo.minFilter = toVkFilter(desc.minFilter);
		// By parts, as every backend: the texel filter, whether the mips are read, and how between two of them.
		const bool wantMips = filterMips(desc.minFilter);
		samplerInfo.mipmapMode = filterMipLinear(desc.minFilter) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
		samplerInfo.minLod = 0.f;
		samplerInfo.maxLod = wantMips ? VK_LOD_CLAMP_NONE : 0.f;
		samplerInfo.addressModeU = toVkAddressMode(desc.addressU);
		samplerInfo.addressModeV = toVkAddressMode(desc.addressV);
		samplerInfo.addressModeW = toVkAddressMode(desc.addressW);
		const bool aniso = m_samplerAnisotropy && desc.maxAnisotropy > 1.f;
		samplerInfo.anisotropyEnable = aniso ? VK_TRUE : VK_FALSE;
		samplerInfo.maxAnisotropy = aniso ? (std::min)(desc.maxAnisotropy, m_maxAnisotropy) : 1.f;
		samplerInfo.borderColor = desc.borderColor == BorderColor::TransparentBlack ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
			: desc.borderColor == BorderColor::OpaqueWhite ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
			: VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
		samplerInfo.unnormalizedCoordinates = VK_FALSE;
		samplerInfo.compareEnable = desc.compareOp != CompareOp::None ? VK_TRUE : VK_FALSE;
		samplerInfo.compareOp = toVkCompareOp(desc.compareOp);

		VkSamplerResource resource{};
		resource.desc = desc;
		if (vkCreateSampler(m_device, &samplerInfo, nullptr, &resource.sampler) != VK_SUCCESS) {
			RhiLog::error("VulkanRHI: vkCreateSampler failed");
			return {};
		}
		resource.live = true;
		SamplerHandle handle{};
		handle.id = storeResource(m_samplers, std::move(resource));
		return handle;
	}

	void VulkanRHI::retire(std::function<void()> destroy) {
		if (m_inited) {
			m_retiredObjects.push_back({ std::move(destroy), kMaxFramesInFlight });
		}
		else {
			destroy();
		}
	}

	void VulkanRHI::destroySampler(const SamplerHandle sampler) {
		if (!onDeviceThread()) {
			post([this, sampler] { destroySampler(sampler); });
			return;
		}
		drainPosted();
		if (auto* samp = getLive(m_samplers, sampler.id)) {
			if (samp->sampler != VK_NULL_HANDLE) {
				retire([device = m_device, vkSampler = samp->sampler] { vkDestroySampler(device, vkSampler, nullptr); });
			}
			recycleResource(m_samplers, sampler.id);
		}
	}

	DescriptorSetLayoutHandle VulkanRHI::createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) {
		auto makeVkLayout = [&](const std::vector<DescriptorSetLayoutBinding>& src, VkDescriptorSetLayout& out) -> bool {
			std::vector<VkDescriptorSetLayoutBinding> bindings;
			bindings.reserve(src.size());
			for (const auto& binding : src) {
				VkDescriptorSetLayoutBinding vkBinding{};
				vkBinding.binding = binding.binding;
				vkBinding.descriptorType = toVkDescriptorType(binding.type);
				vkBinding.descriptorCount = binding.count;
				vkBinding.stageFlags = toVkShaderStage(binding.stageMask);
				bindings.push_back(vkBinding);
			}
			VkDescriptorSetLayoutCreateInfo layoutInfo{};
			layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
			layoutInfo.bindingCount = static_cast<uint32_t>(bindings.size());
			layoutInfo.pBindings = bindings.empty() ? nullptr : bindings.data();
			return vkCreateDescriptorSetLayout(m_device, &layoutInfo, nullptr, &out) == VK_SUCCESS;
		};

		// A repeated binding number used to be answered by splitting the layout into two Vulkan sets,
		// images in one and buffers in the other, which silently shifted the set index of every layout
		// after it: a shader written SFE_SET(1, ...) was then right on OpenGL and wrong on Vulkan.
		// Nothing ever used it -- every layout and every shader here keeps its binding numbers distinct
		// -- so the shape is rejected instead of quietly reinterpreted.
		if (descriptorLayoutHasDuplicateBinding(desc)) {
			RhiLog::error(
				"createDescriptorSetLayout: a binding number is declared twice; one binding, one descriptor");
			return {};
		}

		VkDescriptorSetLayoutResource resource{};
		resource.desc = desc;
		if (!makeVkLayout(desc.bindings, resource.layout)) {
			return {};
		}
		resource.storageImages = std::any_of(desc.bindings.begin(), desc.bindings.end(),
			[](const DescriptorSetLayoutBinding& b) { return b.type == DescriptorType::StorageImage; });

		resource.live = true;
		DescriptorSetLayoutHandle handle{};
		handle.id = storeResource(m_descriptorSetLayouts, std::move(resource));
		return handle;
	}

	void VulkanRHI::destroyDescriptorSetLayout(const DescriptorSetLayoutHandle layout) {
		if (!onDeviceThread()) {
			post([this, layout] { destroyDescriptorSetLayout(layout); });
			return;
		}
		drainPosted();
		makeAsked();
		if (auto* layoutObj = getLive(m_descriptorSetLayouts, layout.id)) {
			if (layoutObj->layout != VK_NULL_HANDLE) {
				retire([device = m_device, vkLayout = layoutObj->layout] { vkDestroyDescriptorSetLayout(device, vkLayout, nullptr); });
			}
			recycleResource(m_descriptorSetLayouts, layout.id);
		}
	}

	DescriptorSetHandle VulkanRHI::allocateDescriptorSet(const DescriptorSetLayoutHandle layout) {
		const auto* layoutObj = getLive(m_descriptorSetLayouts, layout.id);
		if (!layoutObj) {
			return {};
		}

		VkDescriptorSetResource resource{};
		resource.layoutHandle = layout;
		resource.set = allocateVkDescriptorSet(layoutObj->layout, resource.pool);
		if (resource.set == VK_NULL_HANDLE) {
			return {};
		}
		resource.live = true;
		DescriptorSetHandle handle{};
		handle.id = storeResource(m_descriptorSets, std::move(resource));
		return handle;
	}

	void VulkanRHI::freeDescriptorSet(const DescriptorSetHandle set) {
		if (!onDeviceThread()) {
			post([this, set] { freeDescriptorSet(set); });
			return;
		}
		drainPosted();
		if (auto* setObj = getLive(m_descriptorSets, set.id)) {
			if (setObj->set != VK_NULL_HANDLE) {
				retire([this, pool = setObj->pool, vkSet = setObj->set] {
					std::lock_guard lock(m_descriptorPoolMutex);
					vkFreeDescriptorSets(m_device, pool, 1, &vkSet);
				});
			}
			recycleResource(m_descriptorSets, set.id);
		}
	}

	bool VulkanRHI::boundInUnfinishedList(const VkDescriptorSet set) const {
		const auto binds = [&](const CommandListHandle handle) {
			const auto* list = getLive(m_commandLists, handle.id);
			if (!list) {
				return false;
			}
			if (std::find(list->boundSets.begin(), list->boundSets.end(), set) != list->boundSets.end()) {
				return true;
			}
			// And the parts of a render pass it has open (beginParts), and the lists forked off it (cmdFork).
			const auto bindsToo = [&](const CommandListHandle other) {
				const auto* each = getLive(m_commandLists, other.id);
				return each && std::find(each->boundSets.begin(), each->boundSets.end(), set) != each->boundSets.end();
			};
			return std::any_of(list->parts.begin(), list->parts.end(), bindsToo)
				|| std::any_of(list->besides.begin(), list->besides.end(), bindsToo);
		};
		if ((m_openCommandList && binds(m_openCommandList)) || (m_hasPendingScene && binds(m_pendingSceneCmd))) {
			return true;
		}
		for (const auto& inflight : m_inflightSceneCmd) {
			if (inflight && binds(inflight)) {
				return true;
			}
		}
		return false;
	}

	// Writing a set that is bound in an unfinished command buffer invalidates that buffer. Give the handle
	// a fresh copy instead: binds already recorded keep the old contents, later binds see the write --
	// what OpenGL does, since it captures a set's contents when the bind is recorded.
	void VulkanRHI::detachBoundSet(VkDescriptorSetResource& set, const VkDescriptorSetLayoutResource& layout) {
		VkDescriptorPool copyPool = VK_NULL_HANDLE;
		const VkDescriptorSet copy = allocateVkDescriptorSet(layout.layout, copyPool);
		if (copy == VK_NULL_HANDLE) {
			RhiLog::error("VulkanRHI: no descriptor set to detach into, writing a bound set in place");
			return;
		}

		std::vector<VkCopyDescriptorSet> copies;
		copies.reserve(layout.desc.bindings.size());
		for (const auto& binding : layout.desc.bindings) {
			VkCopyDescriptorSet c{};
			c.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
			c.srcSet = set.set;
			c.srcBinding = binding.binding;
			c.dstSet = copy;
			c.dstBinding = binding.binding;
			c.descriptorCount = (std::max)(1u, binding.count);
			copies.push_back(c);
		}
		vkUpdateDescriptorSets(m_device, 0, nullptr, static_cast<uint32_t>(copies.size()), copies.data());

		m_retiredSets[m_currentFrame].push_back({ set.pool, set.set });
		set.set = copy;
		set.pool = copyPool;
	}

	void VulkanRHI::updateDescriptorSets(const std::vector<WriteDescriptor>& writes) {
		// Whether a set is bound in a list being recorded is the device's thread's to know (detachBoundSet).
		if (!onDeviceThread()) {
			post([this, writes] { updateDescriptorSets(writes); });
			return;
		}
		drainPosted();
		// Scratch kept between calls, so a frame's writes do not allocate.
		auto& vkWrites = m_writeScratch.writes;
		auto& bufferInfos = m_writeScratch.buffers;
		auto& imageInfos = m_writeScratch.images;
		auto& spans = m_writeScratch.spans;
		vkWrites.clear();
		bufferInfos.clear();
		imageInfos.clear();
		spans.clear();

		for (const auto& write : writes) {
			auto* setObj = getLive(m_descriptorSets, write.set.id);
			if (!setObj) {
				continue;
			}

			// The layout fixes the descriptor type at every binding. Passing the caller's type straight
			// through meant a write that disagreed with the layout reached the driver, which then read
			// pImageInfo where the layout promised a buffer and took an access violation -- the same
			// input that OpenGL used to accept and silently ignore.
			const auto* layoutObj = getLive(m_descriptorSetLayouts, setObj->layoutHandle.id);
			if (!layoutObj) {
				continue;
			}
			// The layout defines the binding's type, and binding numbers are unique within it.
			const DescriptorSetLayoutBinding* declared = nullptr;
			for (const auto& b : layoutObj->desc.bindings) {
				if (b.binding == write.binding) {
					declared = &b;
					break;
				}
			}
			if (!declared) {
				RhiLog::error("updateDescriptorSets: set has no binding %u", write.binding);
				continue;
			}
			if (!writeFits(write, *declared)) {
				continue;
			}
			const DescriptorType type = declared->type;

			std::vector<uint64_t> contents;
			if (type == DescriptorType::CombinedImageSampler) {
				for (const auto& image : write.images) {
					contents.push_back(image.texture.id);
					contents.push_back(image.sampler.id);
				}
			}
			else if (type == DescriptorType::StorageImage) {
				for (const auto& image : write.images) {
					contents.push_back(image.texture.id);
					contents.push_back(image.mipLevel);
				}
			}
			else {
				for (const auto& buf : write.buffers) {
					contents.push_back(buf.buffer.id);
					contents.push_back(buf.offset);
					contents.push_back(buf.range);
				}
			}
			// Kept a fixed stride an element, so a write from an array element compares and replaces only its own.
			const size_t stride = type == DescriptorType::CombinedImageSampler || type == DescriptorType::StorageImage ? 2 : 3;
			const size_t from = static_cast<size_t>(write.arrayElement) * stride;
			auto written = std::find_if(setObj->written.begin(), setObj->written.end(),
				[&](const auto& entry) { return entry.first == write.binding; });
			if (written != setObj->written.end() && written->second.size() >= from + contents.size()
				&& std::equal(contents.begin(), contents.end(), written->second.begin() + static_cast<std::ptrdiff_t>(from))) {
				continue;
			}

			if (boundInUnfinishedList(setObj->set)) {
				detachBoundSet(*setObj, *layoutObj);
			}

			VkWriteDescriptorSet vkWrite{};
			vkWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			vkWrite.dstSet = setObj->set;
			vkWrite.dstBinding = write.binding;
			vkWrite.dstArrayElement = write.arrayElement;
			vkWrite.descriptorType = toVkDescriptorType(type);

			// The elements given in one write, from arrayElement upwards. A dead handle anywhere rejects the write rather
			// than shortening it, since a short write would leave an element after the gap never written, which is a
			// device loss on the first draw that reads it.
			if (type == DescriptorType::CombinedImageSampler) {
				if (write.images.empty()) {
					continue;
				}
				const size_t first = imageInfos.size();
				bool ok = true;
				for (const auto& image : write.images) {
					const auto* tex = getLive(m_textures, image.texture.id);
					if (!tex) {
						ok = false;
						break;
					}
					const auto* samp = getLive(m_samplers, image.sampler.id);
					VkDescriptorImageInfo info{};
					info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					info.imageView = tex->sampledView ? tex->sampledView : tex->view;
					info.sampler = samp ? samp->sampler : m_defaultSampler;
					imageInfos.push_back(info);
				}
				if (!ok) {
					imageInfos.resize(first);
					continue;
				}
				vkWrite.descriptorCount = static_cast<uint32_t>(imageInfos.size() - first);
				spans.push_back({ first, true });
			}
			// A level of a storage image, in the layout a dispatch writes it in (cmdDispatch).
			else if (type == DescriptorType::StorageImage) {
				if (write.images.empty()) {
					continue;
				}
				const size_t first = imageInfos.size();
				bool ok = true;
				for (const auto& image : write.images) {
					const auto* tex = getLive(m_textures, image.texture.id);
					if (!tex || image.mipLevel >= tex->storageViews.size()) {
						RhiLog::error("updateDescriptorSets: binding %u: %s", write.binding, !tex ? "no texture"
							: tex->storageViews.empty() ? "a texture made without TextureUsage::Storage" : "no such level");
						ok = false;
						break;
					}
					VkDescriptorImageInfo info{};
					info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
					info.imageView = tex->storageViews[image.mipLevel];
					imageInfos.push_back(info);
				}
				if (!ok) {
					imageInfos.resize(first);
					continue;
				}
				vkWrite.descriptorCount = static_cast<uint32_t>(imageInfos.size() - first);
				spans.push_back({ first, true });
			}
			else {
				if (write.buffers.empty()) {
					continue;
				}
				const size_t first = bufferInfos.size();
				bool ok = true;
				for (const auto& buf : write.buffers) {
					const auto* buffer = getLive(m_buffers, buf.buffer.id);
					if (!buffer) {
						ok = false;
						break;
					}
					if (isDynamicDescriptor(type) && buf.range == 0) {
						// The whole buffer plus a dynamic offset past zero would run off its end.
						RhiLog::error("updateDescriptorSets: dynamic binding %u needs a range", write.binding);
						ok = false;
						break;
					}
					VkDescriptorBufferInfo info{};
					info.buffer = buffer->buffer;
					info.offset = buf.offset;
					info.range = buf.range > 0 ? buf.range : buffer->desc.size;
					bufferInfos.push_back(info);
				}
				if (!ok) {
					bufferInfos.resize(first);
					continue;
				}
				vkWrite.descriptorCount = static_cast<uint32_t>(bufferInfos.size() - first);
				spans.push_back({ first, false });
			}
			vkWrites.push_back(vkWrite);
			if (written == setObj->written.end()) {
				setObj->written.emplace_back(write.binding, std::vector<uint64_t>{});
				written = std::prev(setObj->written.end());
				if (write.binding < BoundSets::kMaskBindings) {
					setObj->writtenMask.set(write.binding);
				}
			}
			if (written->second.size() < from + contents.size()) {
				written->second.resize(from + contents.size(), UINT64_MAX);
			}
			std::copy(contents.begin(), contents.end(), written->second.begin() + static_cast<std::ptrdiff_t>(from));
		}

		for (size_t i = 0; i < vkWrites.size(); ++i) {
			if (spans[i].images) {
				vkWrites[i].pImageInfo = imageInfos.data() + spans[i].first;
			}
			else {
				vkWrites[i].pBufferInfo = bufferInfos.data() + spans[i].first;
			}
		}

		if (!vkWrites.empty()) {
			vkUpdateDescriptorSets(m_device, static_cast<uint32_t>(vkWrites.size()), vkWrites.data(), 0, nullptr);
		}
	}

	CommandListHandle VulkanRHI::beginCommandList(const CommandListType type) {
		prepareInlinePresent();
		// Every list of a frame reuses m_sceneCmds[m_currentFrame]; resetting it while the previous
		// submit still executes is undefined.
		finishPendingScene();
		if (m_openCommandList) {
			RhiLog::error("beginCommandList: the previous command list was never submitted");
		}
		// What other threads asked of the device since: their writes go in at the list's start (flushBufferUploads).
		drainPosted();

		VkRecordedCommandList list{};
		list.type = type;
		list.recording = true;
		list.live = true;
		if (m_sceneCmds[m_currentFrame] != VK_NULL_HANDLE) {
			list.cmd = m_sceneCmds[m_currentFrame];
			vkResetCommandBuffer(list.cmd, 0);
		}
		else {
			VkCommandBufferAllocateInfo allocInfo{};
			allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
			allocInfo.commandPool = m_sceneCommandPool;
			allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			allocInfo.commandBufferCount = 1;
			if (vkAllocateCommandBuffers(m_device, &allocInfo, &list.cmd) != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: failed to allocate command buffer");
				return {};
			}
		}

		VkCommandBufferBeginInfo beginInfo{};
		beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
		beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (vkBeginCommandBuffer(list.cmd, &beginInfo) != VK_SUCCESS) {
			RhiLog::fatal("VulkanRHI: vkBeginCommandBuffer failed");
		}
		flushBufferUploads(list.cmd);
		if (m_queriesToReset[m_currentFrame]) {
			// In the queue, after every earlier list's use of these queries in its order.
			if (m_timestampPool != VK_NULL_HANDLE) {
				vkCmdResetQueryPool(list.cmd, m_timestampPool, m_currentFrame * kTimestampsPerFrame, kTimestampsPerFrame);
			}
			if (m_markPool != VK_NULL_HANDLE) {
				vkCmdResetQueryPool(list.cmd, m_markPool, m_currentFrame * kMaxGpuMarks, kMaxGpuMarks);
			}
			if (gPassCounts.pool != VK_NULL_HANDLE) {
				vkCmdResetQueryPool(list.cmd, gPassCounts.pool, m_currentFrame * PassCounts::kQueries, PassCounts::kQueries);
			}
			m_queriesToReset[m_currentFrame] = false;
		}
		if (m_timestampPool != VK_NULL_HANDLE && !m_timestampStartWritten[m_currentFrame]) {
			vkCmdWriteTimestamp(list.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				m_timestampPool, m_currentFrame * kTimestampsPerFrame);
			m_timestampStartWritten[m_currentFrame] = true;
		}

		CommandListHandle handle{};
		handle.id = storeResource(m_commandLists, std::move(list));
		m_openCommandList = handle;
		return handle;
	}

	void VulkanRHI::endCommandList(const CommandListHandle cmd) {
		if (auto* list = getLive(m_commandLists, cmd.id)) {
			cmdJoin(cmd, list->forked);
			if (list->recording && list->cmd != VK_NULL_HANDLE) {
				for (const auto& barrier : list->barriers) {
					VkMemoryBarrier memoryBarrier{};
					memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
					memoryBarrier.srcAccessMask = toVkAccess(barrier.srcAccess);
					memoryBarrier.dstAccessMask = toVkAccess(barrier.dstAccess);
					vkCmdPipelineBarrier(list->cmd,
						toVkPipelineStage(barrier.srcStage),
						toVkPipelineStage(barrier.dstStage),
						0,
						1, &memoryBarrier,
						0, nullptr,
						0, nullptr);
				}
				list->barriers.clear();
				if (list->activeFramebuffer) {
					vkCmdEndRenderPass(list->cmd);
					if (auto* fb = getLive(m_framebuffers, list->activeFramebuffer.id)) {
						for (const auto& color : fb->desc.colorAttachments) {
							if (auto* tex = getLive(m_textures, color.texture.id)) {
								tex->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
							}
						}
						if (fb->desc.depthStencilAttachment.has_value()) {
							if (auto* tex = getLive(m_textures, fb->desc.depthStencilAttachment->texture.id)) {
								tex->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
							}
						}
					}
					list->activeFramebuffer = {};
				}
				if (m_swapchainAcquired) {
					if (!m_swapchainBlitted) {
						recordPresentBlit(list->cmd, m_acquiredImageIndex);
						if (m_acquiredImageIndex < m_swapchainLayouts.size()) {
							m_swapchainLayouts[m_acquiredImageIndex] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
						}
						m_swapchainBlitted = true;
					}
					if (m_swapchainBlitted && m_acquiredImageIndex < m_swapchainImages.size()
						&& m_acquiredImageIndex < m_swapchainLayouts.size()) {
						auto& layout = m_swapchainLayouts[m_acquiredImageIndex];
						if (layout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
							transitionImageLayout(list->cmd, m_swapchainImages[m_acquiredImageIndex],
								m_swapchainFormat, layout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
							layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
						}
					}
					m_inlinePresent = true;
				}
				if (gPassCounts.open[m_currentFrame]) {
					if (gPassCounts.counting[m_currentFrame].empty()) {
						gPassCounts.counting[m_currentFrame] = "after the last pass";
					}
					gPassCounts.end(list->cmd, m_currentFrame);
				}
				if (m_timestampPool != VK_NULL_HANDLE) {
					// A query already written this frame is reset before it is written again, in the list, after the
					// earlier list's write in the queue's order: that list may still run (a list begun after the frame's
					// present, a shot's, waits for nothing), so a reset from the host raced it.
					if (m_timestampEndWritten[m_currentFrame]) {
						vkCmdResetQueryPool(list->cmd, m_timestampPool, m_currentFrame * kTimestampsPerFrame + 1, 1);
					}
					m_timestampEndWritten[m_currentFrame] = true;
					vkCmdWriteTimestamp(list->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
						m_timestampPool, m_currentFrame * kTimestampsPerFrame + 1);
					m_timestampPending[m_currentFrame] = true;
				}
				if (vkEndCommandBuffer(list->cmd) != VK_SUCCESS) {
					RhiLog::fatal("VulkanRHI: vkEndCommandBuffer failed");
				}
			}
			list->recording = false;
		}
	}

	void VulkanRHI::cmdPipelineBarrier(const CommandListHandle cmd, const PipelineBarrier& barrier) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (!list || !list->recording || list->cmd == VK_NULL_HANDLE) {
			return;
		}

		VkMemoryBarrier memoryBarrier{};
		memoryBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
		memoryBarrier.srcAccessMask = toVkAccess(barrier.srcAccess);
		memoryBarrier.dstAccessMask = toVkAccess(barrier.dstAccess);
		VkPipelineStageFlags from = toVkPipelineStage(barrier.srcStage);
		VkPipelineStageFlags to = toVkPipelineStage(barrier.dstStage);
		if (list->beside) {
			// Of the stages named those its queue has; the drawing's past the join wait for the whole list.
			constexpr VkPipelineStageFlags kStages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT
				| VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			constexpr VkAccessFlags kAccesses = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT
				| VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			from &= kStages;
			to &= kStages;
			if (from == 0 || to == 0) {
				return;
			}
			memoryBarrier.srcAccessMask &= kAccesses;
			memoryBarrier.dstAccessMask &= kAccesses;
		}
		vkCmdPipelineBarrier(list->cmd, from, to, 0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
	}

	void VulkanRHI::submit(const CommandListHandle handle) {
		if (handle.id == m_openCommandList.id) {
			m_openCommandList = {};
		}
		auto* list = getLive(m_commandLists, handle.id);
		if (!list || list->cmd == VK_NULL_HANDLE) {
			return;
		}

		// What was written into device-local buffers after the list began is copied just before it, in the same submit.
		const VkCommandBuffer late = recordLateUploads();
		auto stretches = list->stretches;
		stretches.push_back({ list->cmd, list->after });
		if (m_inlinePresent) {
			m_inflightSceneCmd[m_currentFrame] = handle;
			submitInlinePresent(stretches, late);
			list->submitted = true;
			return;
		}

		// No fence of its own: present() submits after it with the slot's (m_hasPendingScene).
		{
			std::lock_guard lock(m_queueMutex);
			const VkResult submitResult = submitStretches(stretches, late, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
			if (submitResult != VK_SUCCESS) {
				RhiLog::fatal("VulkanRHI: scene submit failed (%d)", static_cast<int>(submitResult));
			}
		}

		m_hasPendingScene = true;
		m_pendingSceneCmd = handle;
		list->submitted = true;
	}

	void VulkanRHI::cmdUpdateBuffer(const CommandListHandle cmd, const BufferHandle handle,
		const size_t offset, const size_t size, const void* data)
	{
		const auto* list = getLive(m_commandLists, cmd.id);
		const auto* buffer = getLive(m_buffers, handle.id);
		if (!list || !list->recording || !buffer || !data || size == 0) {
			return;
		}
		if (offset + size > buffer->desc.size) {
			RhiLog::error("VulkanRHI: cmdUpdateBuffer OOB offset=%zu size=%zu cap=%zu",
				offset, size, static_cast<size_t>(buffer->desc.size));
			return;
		}
		// Ahead of the list, as updateBuffer's writes go: after it began, in the command buffer submitted just before it
		// (recordLateUploads). A copy submitted on the spot and waited for went there too, after all the GPU had before it.
		updateBuffer(handle, offset, size, data);
	}

	void VulkanRHI::cmdCopyBuffer(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst,
		const size_t srcOffset, const size_t dstOffset, const size_t size)
	{
		const auto* list = getLive(m_commandLists, cmd.id);
		const auto* source = getLive(m_buffers, src.id);
		const auto* destination = getLive(m_buffers, dst.id);
		if (!list || !list->recording || !source || !destination || size == 0) {
			return;
		}
		if (srcOffset + size > source->desc.size || dstOffset + size > destination->desc.size) {
			RhiLog::error("VulkanRHI: cmdCopyBuffer OOB src=%zu dst=%zu size=%zu", srcOffset, dstOffset, size);
			return;
		}
		VkBufferCopy region{};
		region.srcOffset = srcOffset;
		region.dstOffset = dstOffset;
		region.size = size;
		vkCmdCopyBuffer(list->cmd, source->buffer, destination->buffer, 1, &region);
	}

	void VulkanRHI::cmdCopyBufferRegions(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst, const BufferCopy* regions,
		const size_t count)
	{
		const auto* list = getLive(m_commandLists, cmd.id);
		const auto* source = getLive(m_buffers, src.id);
		const auto* destination = getLive(m_buffers, dst.id);
		if (!list || !list->recording || !source || !destination || count == 0) {
			return;
		}
		std::vector<VkBufferCopy> copies;
		copies.reserve(count);
		for (size_t i = 0; i < count; ++i) {
			const auto& one = regions[i];
			if (one.size == 0) {
				continue;
			}
			const bool inside = one.srcOffset <= source->desc.size && one.size <= source->desc.size - one.srcOffset
				&& one.dstOffset <= destination->desc.size && one.size <= destination->desc.size - one.dstOffset;
			if (!inside) {
				RhiLog::error("VulkanRHI: cmdCopyBufferRegions OOB src=%zu dst=%zu size=%zu", one.srcOffset, one.dstOffset, one.size);
				continue;
			}
			copies.push_back({ one.srcOffset, one.dstOffset, one.size });
		}
		if (!copies.empty()) {
			vkCmdCopyBuffer(list->cmd, source->buffer, destination->buffer, static_cast<uint32_t>(copies.size()), copies.data());
		}
	}

	void VulkanRHI::cmdCopyTexture(const CommandListHandle cmd, const TextureHandle src, const TextureHandle dst, const TextureCopy* copies,
		const size_t count)
	{
		const auto* list = getLive(m_commandLists, cmd.id);
		auto* source = getLive(m_textures, src.id);
		auto* destination = getLive(m_textures, dst.id);
		if (!list || !list->recording || !source || !destination || !source->image || !destination->image) {
			return;
		}
		if (list->activeFramebuffer) {
			RhiLog::error("VulkanRHI: cmdCopyTexture inside a render pass; refused");
			return;
		}
		if (refusedBeside(*list, "cmdCopyTexture")) {
			return;
		}
		std::vector<VkImageCopy> regions;
		regions.reserve(count);
		for (size_t i = 0; i < count; ++i) {
			const auto& one = copies[i];
			if (!textureCopyFits(source->desc, destination->desc, one)) {
				continue;
			}
			auto& region = regions.emplace_back();
			region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, one.srcLevel, one.srcLayer, 1 };
			region.srcOffset = { static_cast<int32_t>(one.srcX), static_cast<int32_t>(one.srcY), 0 };
			region.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, one.dstLevel, one.dstLayer, 1 };
			region.dstOffset = { static_cast<int32_t>(one.dstX), static_cast<int32_t>(one.dstY), 0 };
			region.extent = { one.width, one.height, 1 };
		}
		if (regions.empty()) {
			return;
		}
		ensureTextureLayout(list->cmd, *source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		ensureTextureLayout(list->cmd, *destination, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		vkCmdCopyImage(list->cmd, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination->image,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, static_cast<uint32_t>(regions.size()), regions.data());
		ensureTextureLayout(list->cmd, *source, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		ensureTextureLayout(list->cmd, *destination, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	void VulkanRHI::collectPassCounts() {
		auto& counts = gPassCounts;
		if (!counts.path || !m_pipelineStatistics) {
			return;
		}
		static_assert(kMaxFramesInFlight == 2, "PassCounts keeps two frame slots");
		if (counts.pool == VK_NULL_HANDLE) {
			VkQueryPoolCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
			info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
			info.queryCount = kMaxFramesInFlight * PassCounts::kQueries;
			info.pipelineStatistics = PassCounts::kFlags;
			if (vkCreateQueryPool(m_device, &info, nullptr, &counts.pool) != VK_SUCCESS) {
				counts.path = nullptr;
			}
			return;
		}
		const uint32_t slot = m_currentFrame;
		const auto& ended = counts.ended[slot];
		if (!ended.empty()) {
			std::vector<uint64_t> values(ended.size() * PassCounts::kCounts);
			if (vkGetQueryPoolResults(m_device, counts.pool, slot * PassCounts::kQueries, static_cast<uint32_t>(ended.size()),
				values.size() * sizeof(uint64_t), values.data(), PassCounts::kCounts * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT)
				== VK_SUCCESS) {
				for (size_t q = 0; q < ended.size(); ++q) {
					auto it = std::find_if(counts.sums.begin(), counts.sums.end(), [&](const auto& sum) { return sum.first == ended[q]; });
					if (it == counts.sums.end()) {
						counts.sums.push_back({ ended[q], {} });
						it = counts.sums.end() - 1;
					}
					for (uint32_t c = 0; c < PassCounts::kCounts; ++c) {
						it->second[c] += static_cast<double>(values[q * PassCounts::kCounts + c]);
					}
				}
				if (++counts.frames >= PassCounts::kFrames) {
					counts.write();
					counts.sums.clear();
					counts.frames = 0;
				}
			}
		}
		counts.begun[slot] = 0;
		counts.open[slot] = false;
		counts.counting[slot].clear();
		counts.ended[slot].clear();
	}

	void VulkanRHI::destroyPassCounts() {
		GpuTrail::instance().end();
		if (gPassCounts.pool != VK_NULL_HANDLE) {
			vkDestroyQueryPool(m_device, gPassCounts.pool, nullptr);
			gPassCounts.pool = VK_NULL_HANDLE;
		}
	}

	bool VulkanRHI::countingPasses() {
		return gPassCounts.path != nullptr;
	}

	void VulkanRHI::writeGpuMark(const CommandListHandle cmd, const char* label, const bool endsPass) {
		auto* list = getLive(m_commandLists, cmd.id);
		if (list && list->beside) {
			auto& written = m_besideMarkCount[m_currentFrame];
			if (list->recording && m_besideMarkPool != VK_NULL_HANDLE && written < kMaxBesideMarks) {
				vkCmdWriteTimestamp(list->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_besideMarkPool, m_currentFrame * kMaxBesideMarks + written);
				m_besideMarkLabels[m_currentFrame][written++] = { label, endsPass };
			}
			return;
		}
		auto& count = m_markCount[m_currentFrame];
		if (list && list->cmd != VK_NULL_HANDLE && list->recording) {
			gPassCounts.mark(list->cmd, m_currentFrame, label, endsPass, count == 0, static_cast<bool>(list->activeFramebuffer));
			GpuTrail::instance().watch(m_device, m_markPool, [this](const uint32_t slot, const uint32_t mark) { return m_markLabels[slot][mark].label; }, m_markCount, kMaxFramesInFlight, kMaxGpuMarks);
		}
		if (!list || m_markPool == VK_NULL_HANDLE || count >= (endsPass ? kMaxGpuMarks : kGpuShaderMarks)) {
			return;
		}
		// SFE_GPU_SERIAL set: what comes after a pass waits for all of it to end, so a pass's span is its own work alone,
		// not shared with the passes it overlaps or a wait it falls on. The frame is slower so; only its parts are true.
		if (gpuSerial() && endsPass && !list->activeFramebuffer) {
			VkMemoryBarrier all{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
			all.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
			all.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
			vkCmdPipelineBarrier(list->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &all,
				0, nullptr, 0, nullptr);
		}
		vkCmdWriteTimestamp(list->cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_markPool, m_currentFrame * kMaxGpuMarks + count);
		m_markLabels[m_currentFrame][count] = { label, endsPass };
		++count;
	}

	void VulkanRHI::cmdBeginRegion(const CommandListHandle cmd, const char* name) {
		static const auto begin = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
			vkGetInstanceProcAddr(m_instance, "vkCmdBeginDebugUtilsLabelEXT"));
		auto* list = getLive(m_commandLists, cmd.id);
		if (begin && list && name) {
			VkDebugUtilsLabelEXT label{ VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT };
			label.pLabelName = name;
			begin(list->cmd, &label);
		}
	}

	void VulkanRHI::cmdEndRegion(const CommandListHandle cmd) {
		static const auto end = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
			vkGetInstanceProcAddr(m_instance, "vkCmdEndDebugUtilsLabelEXT"));
		if (auto* list = getLive(m_commandLists, cmd.id); end && list) {
			end(list->cmd);
		}
	}
}

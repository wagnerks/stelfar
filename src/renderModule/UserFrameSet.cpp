#include "renderModule/UserFrameSet.h"
#include "core/WorldState.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <optional>

#include "logsModule/logger.h"
#include "renderModule/DeviceThread.h"

namespace SFE::Render {
	namespace {
		bool isTexture(const UserFrameSet::Kind kind) {
			return kind == UserFrameSet::Kind::Texture2D || kind == UserFrameSet::Kind::Texture2DArray;
		}

		DescriptorType typeOf(const UserFrameSet::Kind kind) {
			switch (kind) {
			case UserFrameSet::Kind::StorageBuffer: return DescriptorType::StorageBuffer;
			case UserFrameSet::Kind::UniformBlock: return DescriptorType::UniformBuffer;
			default: return DescriptorType::CombinedImageSampler;
			}
		}

		// One texel of RGBA8, every channel `value`: a 2D texture given it at its making, an array's one layer written
		// after it (an array's initial data is not taken on Vulkan, VulkanRHIResources.cpp createImage).
		TextureHandle makeTexel(RenderHardwareInterface& rhi, const bool array, const uint8_t value) {
			TextureDesc desc;
			desc.width = 1;
			desc.height = 1;
			desc.format = TextureFormat::RGBA8;
			desc.usage = TextureUsage::Sampled | TextureUsage::TransferDst;
			desc.debugName = "Frame data plain texel";
			const uint8_t texel[4] = { value, value, value, value };
			if (!array) {
				return rhi.createTexture(desc, texel);
			}
			desc.dimension = TextureDimension::Array;
			const auto texture = rhi.createTexture(desc);
			rhi.updateTexture(texture, 0, 0, 1, 1, TextureFormat::RGBA8, texel);
			return texture;
		}
	}

	UserFrameSet& UserFrameSet::instance() {
		static UserFrameSet set;
		static const auto ofTheWorld = WorldState::by([] { set.forget(); });
		return set;
	}

	const UserFrameSet::Binding* UserFrameSet::find(const uint32_t binding) const {
		const auto it = std::lower_bound(mDeclared.begin(), mDeclared.end(), binding,
			[](const Binding& declared, const uint32_t number) { return declared.binding < number; });
		return it != mDeclared.end() && it->binding == binding ? &*it : nullptr;
	}

	void UserFrameSet::sayOnce(const uint32_t binding, const int what, const char* message) const {
		{
			std::lock_guard lock(mSaidMutex);
			if (!mSaid.insert({ binding, what }).second) {
				return;
			}
		}
		if (binding == kNone) {
			LogsModule::Logger::LOG_ERROR("UserFrameSet: %s", message);
		}
		else {
			LogsModule::Logger::LOG_ERROR("UserFrameSet: binding %u: %s", binding, message);
		}
	}

	void UserFrameSet::forget() {
		if (created()) {
			LogsModule::Logger::LOG_ERROR("UserFrameSet: what was declared not forgotten: the set is still there");
			return;
		}
		mDeclared.clear();
		{
			std::lock_guard lock(mSaidMutex);
			mSaid.clear();
		}
		std::lock_guard lock(mGivenMutex);
		mPublished = {};
		mBlock.clear();
		mFrameBlock.clear();
		mBlockBinding = kNone;
	}

	bool UserFrameSet::declare(const Binding& binding) {
		return declareWithin(binding, kFirstBinding, kLastBinding);
	}

	bool UserFrameSet::declareOwn(const Binding& binding) {
		// Its parts are made again with the device (Render::DeviceLife), what they declared kept.
		if (const auto* known = find(binding.binding); known && known->kind == binding.kind && known->bytes == binding.bytes) {
			return true;
		}
		return declareWithin(binding, kFirstOwn, kLastOwn);
	}

	bool UserFrameSet::declareWithin(const Binding& binding, const uint32_t first, const uint32_t last) {
		const auto refuse = [&](const std::string& why) {
			LogsModule::Logger::LOG_ERROR("UserFrameSet: binding %u (%s) not declared: %s", binding.binding, binding.name ? binding.name : "", why.c_str());
			return false;
		};
		if (created()) {
			return refuse("the set is made already; an application declares before the renderer is made");
		}
		if (binding.binding < first || binding.binding > last) {
			return refuse("outside " + std::to_string(first) + "-" + std::to_string(last));
		}
		if (find(binding.binding)) {
			return refuse("declared already");
		}
		if (binding.kind == Kind::UniformBlock && mBlockBinding != kNone) {
			return refuse("a second uniform block; the set has one, its producers writing their parts of it");
		}
		if ((binding.kind == Kind::UniformBlock || binding.kind == Kind::StorageBuffer) && (binding.bytes == 0 || binding.bytes % 16 != 0)) {
			return refuse("its bytes are 0 or not a multiple of 16");
		}
		const auto at = std::lower_bound(mDeclared.begin(), mDeclared.end(), binding.binding,
			[](const Binding& declared, const uint32_t number) { return declared.binding < number; });
		mDeclared.insert(at, binding);
		if (binding.kind == Kind::UniformBlock) {
			mBlockBinding = binding.binding;
			mBlock.assign(binding.bytes, 0);
			mFrameBlock.assign(binding.bytes, 0);
		}
		return true;
	}

	const std::vector<UserFrameSet::Binding>& UserFrameSet::declared() const {
		return mDeclared;
	}

	void UserFrameSet::create(RenderHardwareInterface& rhi, const uint32_t frameSlots) {
		if (created()) {
			LogsModule::Logger::LOG_ERROR("UserFrameSet: made a second time; the first stands");
			return;
		}
		mRhi = &rhi;
		mSlots = (std::max)(1u, frameSlots);

		mLayoutDesc.bindings.clear();
		for (const auto& binding : mDeclared) {
			// Every stage that draws: the ground drawn dense presses the application's marks in where its tessellation
			// makes its vertices (g_buffer_ground.tese); and a dispatch, which works out from them what the draws read.
			mLayoutDesc.bindings.push_back({ binding.binding, typeOf(binding.kind), ShaderStage::Vertex | ShaderStage::TessControl
				| ShaderStage::TessEval | ShaderStage::Geometry | ShaderStage::Fragment | ShaderStage::Compute });
		}
		mLayout = rhi.createDescriptorSetLayout(mLayoutDesc);
		mEmptyLayout = rhi.createDescriptorSetLayout(DescriptorSetLayoutDesc{});
		mSampler = rhi.createSampler(SamplerDesc{});

		// The fallbacks the declarations ask for: one texel a (kind, fill), one zero buffer a storage binding.
		for (const auto& binding : mDeclared) {
			const size_t index = binding.binding - kFirstBinding;
			if (isTexture(binding.kind)) {
				const bool array = binding.kind == Kind::Texture2DArray;
				auto& fallback = mFallbacks[array ? 1 : 0][binding.fill == Fill::White ? 1 : 0];
				if (!fallback) {
					fallback = makeTexel(rhi, array, static_cast<uint8_t>(binding.fill == Fill::White ? 255 : 0));
				}
			}
			else if (binding.kind == Kind::StorageBuffer) {
				BufferDesc desc;
				desc.size = binding.bytes;
				desc.usage = BufferUsage::Storage;
				desc.cpuAccess = CpuAccess::None;
				desc.debugName = "UserFrameSet fallback";
				const std::vector<uint8_t> zeros(binding.bytes, 0);
				mZeroBuffers[index] = rhi.createBuffer(desc, zeros.data());
			}
		}

		mSets.assign(mSlots, {});
		mBlockBuffers.assign(mSlots, {});
		mWritten.assign(mSlots, {});
		for (uint32_t slot = 0; slot < mSlots; ++slot) {
			mSets[slot] = rhi.allocateDescriptorSet(mLayout);
			if (mBlockBinding != kNone) {
				BufferDesc desc;
				desc.size = mBlock.size();
				desc.usage = BufferUsage::Uniform;
				desc.cpuAccess = CpuAccess::Write;
				desc.debugName = "UserFrameSet block";
				mBlockBuffers[slot] = rhi.createBuffer(desc, mBlock.data());
			}
		}
		for (uint32_t slot = 0; slot < mSlots; ++slot) {
			writeSlot(slot, {});
		}
	}

	void UserFrameSet::destroy() {
		if (!created()) {
			return;
		}
		for (const auto set : mSets) {
			if (set) {
				mRhi->freeDescriptorSet(set);
			}
		}
		for (const auto buffer : mBlockBuffers) {
			if (buffer) {
				mRhi->destroyBuffer(buffer);
			}
		}
		for (auto& buffer : mZeroBuffers) {
			if (buffer) {
				mRhi->destroyBuffer(buffer);
			}
			buffer = {};
		}
		for (auto& kind : mFallbacks) {
			for (auto& fallback : kind) {
				if (fallback) {
					mRhi->destroyTexture(fallback);
				}
				fallback = {};
			}
		}
		if (mSampler) {
			mRhi->destroySampler(mSampler);
		}
		if (mLayout) {
			mRhi->destroyDescriptorSetLayout(mLayout);
		}
		if (mEmptyLayout) {
			mRhi->destroyDescriptorSetLayout(mEmptyLayout);
		}
		mSampler = {};
		mLayout = {};
		mEmptyLayout = {};
		mLayoutDesc = {};
		{
			std::lock_guard lock(mGivenMutex);
			mPublished = {};
		}
		mSets.clear();
		mBlockBuffers.clear();
		mWritten.clear();
		mSlots = 0;
		mRhi = nullptr;
	}

	bool UserFrameSet::created() const {
		return mRhi != nullptr;
	}

	void UserFrameSet::extend(GraphicsPipelineDesc& desc) const {
		extendLayouts(desc.descriptorSetLayouts);
	}

	void UserFrameSet::extend(ComputePipelineDesc& desc) const {
		extendLayouts(desc.descriptorSetLayouts);
	}

	void UserFrameSet::extendLayouts(std::vector<DescriptorSetLayoutHandle>& layouts) const {
		if (!created()) {
			LogsModule::Logger::LOG_ERROR("UserFrameSet: a pipeline extended before the set was made; it is left without set 3");
			return;
		}
		if (layouts.size() > kSet) {
			if (layouts[kSet].id != mLayout.id) {
				LogsModule::Logger::LOG_ERROR("UserFrameSet: a pipeline with %zu sets of its own cannot take set 3; it is left as it was",
					layouts.size());
			}
			return;
		}
		// The indices it leaves free, its own sets' holes among them, padded with the layout of nothing.
		for (auto& layout : layouts) {
			if (!layout) {
				layout = mEmptyLayout;
			}
		}
		layouts.resize(kSet, mEmptyLayout);
		layouts.push_back(mLayout);
	}

	uint32_t UserFrameSet::slot() const {
		return mRhi->frameInFlight() % mSlots;
	}

	void UserFrameSet::bind(const CommandListHandle cmd, const PipelineHandle pipeline) const {
		if (!created()) {
			return;
		}
		const auto set = mSets[slot()];
		mRhi->cmdBindDescriptorSets(cmd, pipeline, kSet, &set, 1);
	}

	void UserFrameSet::publish(const uint32_t binding, const TextureHandle texture, const SamplerHandle sampler) {
		const auto* declared = find(binding);
		if (!declared) {
			sayOnce(binding, 0, "published, but not declared; ignored");
			return;
		}
		if (!isTexture(declared->kind)) {
			sayOnce(binding, 1, "a texture published on a binding declared as a buffer; ignored");
			return;
		}
		// A dead handle published is nothing published: the binding keeps a valid descriptor, its fallback.
		std::lock_guard lock(mGivenMutex);
		auto& published = mPublished[binding - kFirstBinding];
		published = {};
		published.texture = static_cast<bool>(texture);
		published.image = texture;
		published.sampler = sampler;
	}

	void UserFrameSet::publish(const uint32_t binding, const BufferHandle buffer, const size_t offset, const size_t range) {
		const auto* declared = find(binding);
		if (!declared) {
			sayOnce(binding, 0, "published, but not declared; ignored");
			return;
		}
		// The block's buffers are the set's own: its producers write their parts of it (writeBlock).
		if (declared->kind != Kind::StorageBuffer) {
			sayOnce(binding, 1, "a buffer published on a binding not declared as a storage buffer; ignored");
			return;
		}
		std::lock_guard lock(mGivenMutex);
		auto& published = mPublished[binding - kFirstBinding];
		published = {};
		published.buffer = static_cast<bool>(buffer);
		published.data = buffer;
		published.offset = offset;
		published.range = range;
	}

	void UserFrameSet::unpublish(const uint32_t binding) {
		if (!find(binding)) {
			sayOnce(binding, 0, "unpublished, but not declared; ignored");
			return;
		}
		std::lock_guard lock(mGivenMutex);
		mPublished[binding - kFirstBinding] = {};
	}

	void UserFrameSet::writeBlock(const size_t offset, const void* data, const size_t bytes) {
		if (mBlockBinding == kNone) {
			sayOnce(kNone, 3, "the block written, but none is declared; ignored");
			return;
		}
		if (!data || offset > mBlock.size() || bytes > mBlock.size() - offset) {
			sayOnce(mBlockBinding, 2, "a write past the block's end; ignored");
			return;
		}
		std::lock_guard lock(mGivenMutex);
		std::memcpy(mBlock.data() + offset, data, bytes);
		// A pass's prepare: into the frame being recorded as well, which was staged before it.
		if (DeviceThread::here() && mFrameBlock.size() == mBlock.size()) {
			std::memcpy(mFrameBlock.data() + offset, data, bytes);
		}
	}

	void UserFrameSet::stage() {
		std::lock_guard lock(mGivenMutex);
		mFrameBlock = mBlock;
	}

	void UserFrameSet::readBlock(const size_t offset, void* out, const size_t bytes) const {
		if (!out) {
			return;
		}
		if (mBlockBinding == kNone || offset > mBlock.size() || bytes > mBlock.size() - offset) {
			sayOnce(mBlockBinding, 4, "a read past the block's end, or of no block: zeros");
			std::memset(out, 0, bytes);
			return;
		}
		std::lock_guard lock(mGivenMutex);
		std::memcpy(out, mBlock.data() + offset, bytes);
	}

	UserFrameSet::Held UserFrameSet::target(const Binding& binding, const uint32_t slot, const Bindings& all) const {
		const size_t index = binding.binding - kFirstBinding;
		const auto& published = all[index];
		if (binding.kind == Kind::UniformBlock) {
			return { mBlockBuffers[slot].id };
		}
		if (binding.kind == Kind::StorageBuffer) {
			if (published.buffer) {
				return { published.data.id, kNone, published.offset, published.range };
			}
			return { mZeroBuffers[index].id };
		}
		if (published.texture) {
			// Read with the set's own sampler when it came without one: Vulkan takes no image without a sampler.
			return { published.image.id, published.sampler ? published.sampler.id : mSampler.id };
		}
		const bool array = binding.kind == Kind::Texture2DArray;
		return { mFallbacks[array ? 1 : 0][binding.fill == Fill::White ? 1 : 0].id, mSampler.id };
	}

	void UserFrameSet::writeSlot(const uint32_t slot, const Bindings& all) {
		std::vector<WriteDescriptor> writes;
		auto& written = mWritten[slot];
		for (const auto& binding : mDeclared) {
			const size_t index = binding.binding - kFirstBinding;
			const Held held = target(binding, slot, all);
			if (written[index] == held) {
				continue;
			}
			written[index] = held;
			WriteDescriptor write{ .set = mSets[slot], .binding = binding.binding };
			if (isTexture(binding.kind)) {
				write.images = { { TextureHandle{ held.id }, SamplerHandle{ held.sampler } } };
			}
			else {
				write.buffers = { { BufferHandle{ held.id }, held.offset, held.range } };
			}
			writes.push_back(std::move(write));
		}
		if (!writes.empty()) {
			mRhi->updateDescriptorSets(writes);
		}
	}

	void UserFrameSet::write() {
		if (!created()) {
			return;
		}
		const uint32_t current = slot();
		Bindings published;
		{
			std::lock_guard lock(mGivenMutex);
			published = mPublished;
			if (mBlockBinding != kNone && mBlockBuffers[current] && mFrameBlock.size() == mBlock.size()) {
				mRhi->updateBuffer(mBlockBuffers[current], 0, mFrameBlock.size(), mFrameBlock.data());
			}
		}
		writeSlot(current, published);
	}

	uint32_t UserFrameSet::writtenId(const uint32_t slot, const uint32_t binding) const {
		if (!created() || slot >= mSlots || !find(binding)) {
			return kNone;
		}
		return mWritten[slot][binding - kFirstBinding].id;
	}

	DescriptorSetLayoutHandle UserFrameSet::layout() const {
		return mLayout;
	}

	DescriptorSetLayoutHandle UserFrameSet::emptyLayout() const {
		return mEmptyLayout;
	}

	const DescriptorSetLayoutDesc& UserFrameSet::layoutDesc() const {
		return mLayoutDesc;
	}

	size_t UserFrameSet::ownedObjects() const {
		const auto live = [](const auto& handles) {
			return static_cast<size_t>(std::count_if(handles.begin(), handles.end(), [](const auto handle) { return static_cast<bool>(handle); }));
		};
		size_t owned = (mLayout ? 1u : 0u) + (mEmptyLayout ? 1u : 0u) + (mSampler ? 1u : 0u);
		for (const auto& kind : mFallbacks) {
			owned += live(kind);
		}
		return owned + live(mZeroBuffers) + live(mSets) + live(mBlockBuffers);
	}
}

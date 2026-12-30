#include "rhi/RenderHardwareInterface.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <string>

#include "rhi/RhiLog.h"
#include "rhi/RhiReadback.h"
#include <unordered_set>

namespace SFE::Render {
	ShaderModuleHandle RenderHardwareInterface::loadShader(const ShaderStage stage, const std::string_view path) {
		ShaderModuleDesc desc;
		desc.stage = stage;
		desc.name = std::string(path);
		if (m_host) {
			desc.source = m_host->loadShaderSource(path);
		}
		return createShaderModule(desc);
	}

	bool textureCopyFits(const TextureDesc& src, const TextureDesc& dst, const TextureCopy& copy) {
		const auto refused = [](const char* why) {
			RhiLog::error("cmdCopyTexture: %s; refused", why);
			return false;
		};
		for (const auto* desc : { &src, &dst }) {
			if (desc->sampleCount > 1 || isDepthFormat(desc->format) || desc->swizzle != TextureSwizzle::None
				|| (desc->dimension != TextureDimension::Tex2D && desc->dimension != TextureDimension::Array)) {
				return refused("a texture that is no plain one or an array of them");
			}
		}
		const bool blocks = isBlockCompressed(dst.format) && src.format != dst.format;
		if (blocks ? src.format != (imageBytes(dst.format, 4, 4) == 16 ? TextureFormat::RGBA32UI : TextureFormat::RG32UI)
			: src.format != dst.format) {
			return refused("the source's texels are neither the destination's nor its blocks");
		}
		const auto inside = [](const TextureDesc& desc, const uint32_t level, const uint32_t layer, const uint32_t x, const uint32_t y,
			const uint32_t w, const uint32_t h) {
			if (level >= madeMipLevels(desc) || layer >= (desc.dimension == TextureDimension::Array ? (std::max)(1u, desc.depth) : 1u)) {
				return false;
			}
			const uint32_t levelW = (std::max)(1u, desc.width >> level);
			const uint32_t levelH = (std::max)(1u, desc.height >> level);
			// The last blocks of a level no multiple of 4 reach past it.
			const uint32_t block = isBlockCompressed(desc.format) ? 4u : 1u;
			const auto up = [block](const uint32_t v) { return (v + block - 1) / block * block; };
			return w > 0 && h > 0 && x % block == 0 && y % block == 0 && w <= up(levelW) && x <= up(levelW) - w && h <= up(levelH)
				&& y <= up(levelH) - h && (w % block == 0 || x + w == levelW) && (h % block == 0 || y + h == levelH);
		};
		const uint32_t scale = blocks ? 4u : 1u;
		if (!inside(src, copy.srcLevel, copy.srcLayer, copy.srcX, copy.srcY, copy.width, copy.height)
			|| !inside(dst, copy.dstLevel, copy.dstLayer, copy.dstX, copy.dstY, copy.width * scale, copy.height * scale)) {
			return refused("a part past its level's edge, or no whole blocks");
		}
		return true;
	}

	void RenderHardwareInterface::cmdCopyBufferRegions(const CommandListHandle cmd, const BufferHandle src, const BufferHandle dst,
		const BufferCopy* regions, const size_t count) {
		for (size_t i = 0; i < count; ++i) {
			cmdCopyBuffer(cmd, src, dst, regions[i].srcOffset, regions[i].dstOffset, regions[i].size);
		}
	}

	void RenderHardwareInterface::cmdGpuMark(const CommandListHandle cmd, const char* label, const bool endsPass) {
		// SFE_GPU_TRAIL=shaders: the parts a slow frame tells (publishGpuSpans) by pipeline, from the first frame on.
		static const char* trail = std::getenv("SFE_GPU_TRAIL");
		static const bool byShader = trail && std::string_view(trail) == "shaders";
		if (byShader) {
			m_gpuShaderMarks.store(true, std::memory_order_relaxed);
		}
		// The pipeline drawn with since the last mark has its span closed first: a pass's own mark then ends its rest.
		if (endsPass && mMarkedShader) {
			writeGpuMark(cmd, mMarkedShader, false);
		}
		mMarkedShader = nullptr;
		mMarkedList = cmd;
		writeGpuMark(cmd, label, endsPass);
	}

	void RenderHardwareInterface::pipelineBound(const CommandListHandle cmd, const char* label) {
		if (!m_gpuShaderMarks.load(std::memory_order_relaxed) || cmd.id != mMarkedList.id || label == mMarkedShader) {
			return;
		}
		writeGpuMark(cmd, mMarkedShader, false);
		mMarkedShader = label;
	}

	const char* RenderHardwareInterface::pipelineLabel(const std::string_view first, const std::string_view second) {
		const auto bare = [](const std::string_view name) {
			const auto slash = name.find_last_of("/\\");
			return slash == std::string_view::npos ? name : name.substr(slash + 1);
		};
		std::string label(bare(first));
		if (!second.empty()) {
			label += " | ";
			label += bare(second);
		}
		static std::mutex mutex;
		static auto* kept = new std::unordered_set<std::string>; // a node each: the text stays where it is
		std::lock_guard lock(mutex);
		return kept->insert(std::move(label)).first->c_str();
	}

	namespace {
		// Kept for good, a node each so the text stays where it is: a description points at it while its texture or buffer
		// lives, and the groups are keyed by it.
		const char* keptName(std::string name) {
			static std::mutex mutex;
			static auto* kept = new std::unordered_set<std::string>;
			std::lock_guard lock(mutex);
			return kept->insert(std::move(name)).first->c_str();
		}

		thread_local int releasedWhenIdle = 0;

		// Why a thing just made stays on the device, as its group says it; none where it was not said.
		const char* keptBy(const char* always) {
			return always && *always ? keptName(always) : releasedWhenIdle > 0 ? "released when idle" : nullptr;
		}

		template<typename Groups, typename Key>
		void tallyOf(Groups& groups, const Key& key, const uint64_t bytes, const bool created, const char* kept) {
			if (created) {
				auto& tally = groups[key];
				++tally.count;
				tally.bytes += bytes;
				tally.kept = kept;
				tally.unsaid |= kept == nullptr;
				return;
			}
			const auto found = groups.find(key);
			if (found == groups.end()) {
				return;
			}
			if (found->second.count <= 1) {
				groups.erase(found);
				return;
			}
			--found->second.count;
			found->second.bytes -= (std::min)(found->second.bytes, bytes);
		}

		template<typename Group, typename Groups>
		std::vector<Group> largestFirst(const Groups& tallies) {
			std::vector<Group> groups;
			for (const auto& [key, tally] : tallies) {
				groups.push_back({ key.first ? key.first : "", key.second, tally.count, tally.bytes, tally.unsaid ? "" : tally.kept });
			}
			std::sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.bytes > b.bytes; });
			return groups;
		}
	}

	ReleasedWhenIdle::ReleasedWhenIdle() { ++releasedWhenIdle; }
	ReleasedWhenIdle::~ReleasedWhenIdle() { --releasedWhenIdle; }

	void RenderHardwareInterface::trackTextureMemory(TextureDesc& desc, const bool created) {
		const auto role = (desc.usage & TextureUsage::DepthStencilAttachment) ? TextureRole::Depth
			: (desc.usage & TextureUsage::ColorAttachment) ? TextureRole::Target : TextureRole::Sampled;
		const auto kind = role == TextureRole::Depth ? MemoryKind::Depth : role == TextureRole::Target ? MemoryKind::Targets : MemoryKind::Textures;
		const auto bytes = textureBytes(desc);
		track(kind, static_cast<int64_t>(bytes), created);
		if (created) {
			desc.debugName = keptName(desc.debugName && *desc.debugName ? std::string(desc.debugName)
				: "unnamed " + std::to_string(desc.width) + "x" + std::to_string(desc.height) + " format " + std::to_string(static_cast<int>(desc.format)));
		}
		std::lock_guard lock(m_groupsMutex);
		tallyOf(m_textureGroups, std::make_pair(desc.debugName, role), bytes, created, created ? keptBy(desc.always) : nullptr);
	}

	void RenderHardwareInterface::trackBufferMemory(BufferDesc& desc, const bool created, const bool onDevice) {
		const auto role = !onDevice ? BufferRole::Host
			: (desc.usage & (BufferUsage::Vertex | BufferUsage::Index)) ? BufferRole::Mesh : BufferRole::Buffer;
		const auto kind = role == BufferRole::Host ? MemoryKind::Host : role == BufferRole::Mesh ? MemoryKind::Meshes : MemoryKind::Buffers;
		track(kind, static_cast<int64_t>(desc.size), created);
		if (created) {
			desc.debugName = keptName(desc.debugName && *desc.debugName ? desc.debugName : "unnamed");
		}
		std::lock_guard lock(m_groupsMutex);
		tallyOf(m_bufferGroups, std::make_pair(desc.debugName, role), desc.size, created, created ? keptBy(desc.always) : nullptr);
	}

	std::vector<RenderHardwareInterface::TextureGroup> RenderHardwareInterface::textureGroups() const {
		std::lock_guard lock(m_groupsMutex);
		return largestFirst<TextureGroup>(m_textureGroups);
	}

	std::vector<RenderHardwareInterface::BufferGroup> RenderHardwareInterface::bufferGroups() const {
		std::lock_guard lock(m_groupsMutex);
		return largestFirst<BufferGroup>(m_bufferGroups);
	}

	void RenderHardwareInterface::publishGpuSpans(const GpuMarkLabel* labels, const double* atMs, const uint32_t count) {
		mGpuSpans.clear();
		for (uint32_t i = 1; i < count; ++i) {
			mGpuSpans.push_back({ labels[i].label, labels[i].endsPass, atMs[i] - atMs[i - 1] });
		}
		// SFE_GPU_TRAIL set: a frame the GPU took over a second for tells its longest parts, as a driver that takes a device
		// away does so for one part too long.
		static const bool trail = std::getenv("SFE_GPU_TRAIL") != nullptr;
		if (trail && count > 1 && atMs[count - 1] > 1000.0) {
			auto longest = mGpuSpans;
			const size_t told = (std::min)(longest.size(), size_t{ 12 });
			std::partial_sort(longest.begin(), longest.begin() + static_cast<std::ptrdiff_t>(told), longest.end(),
				[](const GpuSpan& a, const GpuSpan& b) { return a.ms > b.ms; });
			std::string parts;
			for (size_t i = 0; i < told; ++i) {
				parts += (i ? ", " : "") + std::string(longest[i].label ? longest[i].label : "between") + " "
					+ std::to_string(static_cast<long long>(longest[i].ms));
			}
			RhiLog::warning("RHI: a frame took the GPU %.0f ms: %s", atMs[count - 1], parts.c_str());
		}
	}

	void RenderHardwareInterface::publishBesideSpans(const GpuMarkLabel* labels, const double* atMs, const uint32_t count) {
		for (uint32_t i = 1; i < count; ++i) {
			if (labels[i].label) {
				mGpuSpans.push_back({ labels[i].label, labels[i].endsPass, atMs[i] - atMs[i - 1], true });
			}
		}
	}

	bool RenderHardwareInterface::computeQueueRefused() {
		static const bool refused = std::getenv("SFE_NO_COMPUTE_QUEUE") != nullptr;
		return refused;
	}

	bool RenderHardwareInterface::gpuSerial() {
		static const bool serial = std::getenv("SFE_GPU_SERIAL") != nullptr;
		return serial;
	}

	uint32_t madeMipLevels(const TextureDesc& desc) {
		const uint32_t asked = (std::max)(1u, desc.mipLevels);
		if (desc.sampleCount > 1) {
			return 1;
		}
		if (desc.dimension == TextureDimension::Tex3D) {
			if (asked > 1) {
				RhiLog::warning("RHI: a Tex3D texture is made with one mip level, not the %u asked for", asked);
			}
			return 1;
		}
		return asked;
	}

	bool isDepthFormat(const TextureFormat format) {
		switch (format) {
		case TextureFormat::DEPTH_COMPONENT16:
		case TextureFormat::DEPTH_COMPONENT24:
		case TextureFormat::DEPTH_COMPONENT32:
		case TextureFormat::DEPTH_COMPONENT32F:
		case TextureFormat::DEPTH24_STENCIL8:
		case TextureFormat::DEPTH32F_STENCIL8:
			return true;
		default:
			return false;
		}
	}

	bool hasStencil(const TextureFormat format) {
		return format == TextureFormat::DEPTH24_STENCIL8 || format == TextureFormat::DEPTH32F_STENCIL8;
	}

	bool isIntegerFormat(const TextureFormat format) {
		return integerFormat(format).channels > 0;
	}

	bool buildsMipChain(const TextureFormat format) {
		return !isIntegerFormat(format) && !isDepthFormat(format) && !isBlockCompressed(format) && format != TextureFormat::RGB9_E5;
	}

	bool takesTexelsAtCreation(const TextureDesc& desc, const void* data) {
		if (!data) {
			return false;
		}
		const bool taken = desc.dimension == TextureDimension::Tex3D || (desc.dimension == TextureDimension::Tex2D && desc.sampleCount <= 1);
		if (!taken) {
			RhiLog::error("RHI: texels given to createTexture are taken for a single-sampled 2D texture or a volume; %s",
				desc.sampleCount > 1 ? "a multisampled one is drawn into"
				: desc.dimension == TextureDimension::Cube ? "a cube's faces are written by updateCubeFace"
				: "an array's layers are written by updateTexture");
		}
		return taken;
	}

	bool writeFits(const WriteDescriptor& write, const DescriptorSetLayoutBinding& declared) {
		const size_t count = (std::max)(write.buffers.size(), write.images.size());
		if (static_cast<size_t>(write.arrayElement) + count <= (std::max)(1u, declared.count)) {
			return true;
		}
		RhiLog::error("updateDescriptorSets: binding %u: %zu elements from %u past its %u", write.binding, count, write.arrayElement,
			(std::max)(1u, declared.count));
		return false;
	}

	BlitKind blitKind(const TextureDesc& src, const uint32_t srcWidth, const uint32_t srcHeight, const TextureDesc& dst,
		const uint32_t dstWidth, const uint32_t dstHeight, const bool depth)
	{
		const bool sameSize = srcWidth == dstWidth && srcHeight == dstHeight;
		const uint32_t srcSamples = (std::max)(1u, src.sampleCount);
		const uint32_t dstSamples = (std::max)(1u, dst.sampleCount);
		if (sameSize && src.format == dst.format && srcSamples == dstSamples) {
			return BlitKind::Copy;
		}
		if (srcSamples > 1) {
			if (!depth && dstSamples == 1 && sameSize && src.format == dst.format) {
				return BlitKind::Resolve;
			}
			RhiLog::error("RHI: a blit from a multisampled %s is resolved only into one sample of its size and format", depth ? "depth" : "colour");
			return BlitKind::Refused;
		}
		if (dstSamples > 1) {
			RhiLog::error("RHI: a blit into a multisampled attachment is a copy of one of its size, format and samples");
			return BlitKind::Refused;
		}
		if (src.dimension != TextureDimension::Tex2D) {
			RhiLog::error("RHI: a scaled blit is from a plain 2D texture");
			return BlitKind::Refused;
		}
		if (isIntegerFormat(src.format) || isIntegerFormat(dst.format) || isBlockCompressed(src.format) || isBlockCompressed(dst.format)) {
			RhiLog::error("RHI: a scaled blit is of neither an integer nor a block compressed format");
			return BlitKind::Refused;
		}
		if (depth && src.format != dst.format) {
			RhiLog::error("RHI: a depth is blitted only into its own format");
			return BlitKind::Refused;
		}
		return BlitKind::Scale;
	}

	RhiRect passViewport(const RenderPassBeginInfo& info, const uint32_t fbWidth, const uint32_t fbHeight) {
		RhiRect rect;
		rect.x = info.x;
		rect.y = info.y;
		rect.width = info.width > 0 ? info.width : (std::max)(1, static_cast<int>(fbWidth) - info.x);
		rect.height = info.height > 0 ? info.height : (std::max)(1, static_cast<int>(fbHeight) - info.y);
		return rect;
	}

	RhiRect passArea(const RenderPassBeginInfo& info, const uint32_t fbWidth, const uint32_t fbHeight) {
		const RhiRect asked = passViewport(info, fbWidth, fbHeight);
		const int w = (std::max)(1, static_cast<int>(fbWidth));
		const int h = (std::max)(1, static_cast<int>(fbHeight));
		RhiRect rect;
		rect.x = std::clamp(asked.x, 0, w - 1);
		rect.y = std::clamp(asked.y, 0, h - 1);
		rect.width = std::clamp((std::min)(asked.x + asked.width, w) - rect.x, 1, w - rect.x);
		rect.height = std::clamp((std::min)(asked.y + asked.height, h) - rect.y, 1, h - rect.y);
		return rect;
	}

	bool RenderHardwareInterface::readbackTexture(const TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height,
		const uint32_t layer, const ReadbackRows rows)
	{
		if (!readTexture(tex, rgba, width, height, layer)) {
			return false;
		}
		if (rows == ReadbackRows::Image && width > 0 && height > 1) {
			const size_t rowBytes = static_cast<size_t>(width) * 4u;
			for (int top = 0, bottom = height - 1; top < bottom; ++top, --bottom) {
				std::swap_ranges(rgba.begin() + static_cast<ptrdiff_t>(rowBytes * static_cast<size_t>(top)),
					rgba.begin() + static_cast<ptrdiff_t>(rowBytes * static_cast<size_t>(top + 1)),
					rgba.begin() + static_cast<ptrdiff_t>(rowBytes * static_cast<size_t>(bottom)));
			}
		}
		return true;
	}

	TextureHandle RenderHardwareInterface::createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels) {
		const auto texture = createTexture(desc, nullptr);
		if (!texture) {
			return texture;
		}
		for (uint32_t mip = 0; mip < levels.size(); ++mip) {
			updateTexture(texture, 0, 0, (std::max)(1u, desc.width >> mip), (std::max)(1u, desc.height >> mip), desc.format, levels[mip], mip);
		}
		return texture;
	}

	void RenderHardwareInterface::updateCubeMip(const TextureHandle tex, const uint32_t mip, const void* packed6Faces, const size_t faceBytes) {
		if (!packed6Faces || faceBytes == 0) {
			return;
		}
		const auto* bytes = static_cast<const std::byte*>(packed6Faces);
		for (uint32_t face = 0; face < 6; ++face) {
			updateCubeFace(tex, face, mip, bytes + face * faceBytes);
		}
	}
}

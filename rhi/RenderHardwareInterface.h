#pragma once
#include <cstdint>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "rhi/GraphicsBackend.h"
#include "rhi/RhiTypes.h"

struct GLFWwindow;

namespace SFE::Render
{
// A handle is valid as a bool, and two are the same where their ids are: without its own ==, two handles compared would
// be two bools, equal whenever both are valid.
#define IS_VALID_FUNC(Handle) operator bool() const { return id != UINT32_MAX; } bool operator==(const Handle&) const = default;

	// A handle id is a pool slot in the low bits and the slot's generation in the high bits. Destroyed
	// slots are handed out again, but with a new generation, so an id cached for a destroyed resource never
	// equals the id of the one that took its slot.
	inline constexpr uint32_t kHandleSlotBits = 20;
	inline constexpr uint32_t kHandleSlotMask = (1u << kHandleSlotBits) - 1;
	inline constexpr uint32_t kHandleGenerationMask = (1u << (32 - kHandleSlotBits)) - 1;
	inline constexpr uint32_t handleSlot(uint32_t id) { return id & kHandleSlotMask; }
	inline constexpr uint32_t handleGeneration(uint32_t id) { return id >> kHandleSlotBits; }

	// Handles
	struct DescriptorSetLayoutHandle	{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(DescriptorSetLayoutHandle) };
	struct DescriptorSetHandle			{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(DescriptorSetHandle) };
	struct TextureHandle				{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(TextureHandle) };
	struct SamplerHandle				{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(SamplerHandle) };
	struct ShaderModuleHandle			{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(ShaderModuleHandle) };
	struct BufferHandle					{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(BufferHandle) };
	struct RenderPassHandle				{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(RenderPassHandle) };
	struct PipelineHandle				{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(PipelineHandle) };
	struct FramebufferHandle			{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(FramebufferHandle) };
	struct CommandListHandle			{ uint32_t id = UINT32_MAX; IS_VALID_FUNC(CommandListHandle) };

	// Enums
	enum class IndexType : uint8_t { Uint16, Uint32 };

	enum class ShaderStage : uint8_t { Vertex = 1 << 0, Fragment = 1 << 1, Geometry = 1 << 2, TessControl = 1 << 3, TessEval = 1 << 4, Compute = 1 << 5, };

	inline ShaderStage operator|(ShaderStage a, ShaderStage b) { return static_cast<ShaderStage>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b)); }
	inline bool operator&(ShaderStage a, ShaderStage b) { return (static_cast<uint8_t>(a) & static_cast<uint8_t>(b)) != 0; }

	enum class TextureDimension : uint8_t { Tex2D, Tex3D, Array, Cube };

	enum class TextureFormat : uint8_t {
		R8,
		R8_SNORM,
		R16,
		R16_SNORM,
		RG8,
		RG8_SNORM,
		RG16,
		RG16_SNORM,
		R3_G3_B2,
		RGB4,
		RGB5,
		RGB8,
		RGB8_SNORM,
		RGB10,
		RGB12,
		RGB16_SNORM,
		RGBA2,
		RGBA4,
		RGB5_A1,
		RGBA8,
		RGBA8_SNORM,
		RGB10_A2,
		RGB10_A2UI,
		RGBA12,
		RGBA16,
		SRGB8,
		SRGB8_ALPHA8,
		R16F,
		RG16F,
		RGB16F,
		RGBA16F,
		R32F,
		RG32F,
		RGB32F,
		RGBA32F,
		R11F_G11F_B10F,
		RGB9_E5,
		R8I,
		R8UI,
		R16I,
		R16UI,
		R32I,
		R32UI,
		RG8I,
		RG8UI,
		RG16I,
		RG16UI,
		RG32I,
		RG32UI,
		RGB8I,
		RGB8UI,
		RGB16I,
		RGB16UI,
		RGB32I,
		RGB32UI,
		RGBA8I,
		RGBA8UI,
		RGBA16I,
		RGBA16UI,
		RGBA32I,
		RGBA32UI,
		DEPTH_COMPONENT32F,
		DEPTH_COMPONENT16,
		DEPTH_COMPONENT24,
		DEPTH_COMPONENT32,
		DEPTH24_STENCIL8,
		DEPTH32F_STENCIL8,
		// Block compressed, 4x4 texels a block: sampled only, given level by level as blocks (imageBytes).
		BC4_UNORM, // red alone, 8 bytes a block
		BC7_UNORM, // RGBA, 16 bytes a block
		BC7_SRGB,  // the same, its colour kept in sRGB and read linear, as SRGB8_ALPHA8's
	};

	// What a sampled texture's channels read: as stored, or its red as grey -- r, g and b all the red, alpha 1.
	enum class TextureSwizzle : uint8_t { None, Grey };

	enum class TextureUsage : uint8_t {
		None = 0,
		Sampled = 1 << 0,
		ColorAttachment = 1 << 1,
		DepthStencilAttachment = 1 << 2,
		TransferSrc = 1 << 3,
		TransferDst = 1 << 4,
		// A pass's rate image (FramebufferDesc::shadingRate): R8UI, a texel a block of shadingRateTexel() pixels, each the
		// size of the fragments shaded there as (log2 width << 2) | log2 height -- 0 one pixel a fragment, 5 two by two.
		ShadingRate = 1 << 5,
		// Written by compute shaders, a level at a time (DescriptorType::StorageImage). Between dispatches it is as any
		// other: sampled, an attachment, a rate image.
		Storage = 1 << 6,
		// An attachment that work beside the drawing reads or writes (cmdFork): shared by the device's queues, which some
		// devices keep less tightly packed, so asked for by name. A texture that is no attachment is shared without it.
		Beside = 1 << 7,
	};

	inline TextureUsage operator|(TextureUsage a, TextureUsage b) { return static_cast<TextureUsage>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b)); }
	inline bool operator&(TextureUsage a, TextureUsage b) { return (static_cast<uint8_t>(a) & static_cast<uint8_t>(b)) != 0; }

	// A sampler's filter, as OpenGL names them: within a level by the nearest texel or the four around (Linear), and for a
	// minification filter the mip chain too, its nearest level (MipmapNearest) or the two around blended (MipmapLinear).
	// Without Mipmap only the first level is read. A magnification filter reads one level: a Mipmap mode there is its
	// within-level part. The same three parts on every backend (filterLinear, filterMips, filterMipLinear).
	enum class FilterMode : uint8_t { Nearest, Linear, LinearMipmapLinear, NearestMipmapNearest, LinearMipmapNearest, NearestMipmapLinear };

	inline bool filterLinear(const FilterMode f) {
		return f == FilterMode::Linear || f == FilterMode::LinearMipmapNearest || f == FilterMode::LinearMipmapLinear;
	}
	inline bool filterMips(const FilterMode f) {
		return f == FilterMode::LinearMipmapLinear || f == FilterMode::NearestMipmapNearest || f == FilterMode::LinearMipmapNearest
			|| f == FilterMode::NearestMipmapLinear;
	}
	inline bool filterMipLinear(const FilterMode f) {
		return f == FilterMode::LinearMipmapLinear || f == FilterMode::NearestMipmapLinear;
	}

	enum class AddressMode : uint8_t { Repeat, ClampToEdge, ClampToBorder, MirrorRepeat, MirrorClampToEdge };

	// Flags: a GPU-driven buffer is written by compute as Storage and read by the draw as Indirect.
	enum class BufferUsage : uint8_t {
		None = 0,
		Vertex = 1 << 0,
		Index = 1 << 1,
		Uniform = 1 << 2,
		Storage = 1 << 3,
		Indirect = 1 << 4,
	};

	inline BufferUsage operator|(BufferUsage a, BufferUsage b) { return static_cast<BufferUsage>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b)); }
	inline bool operator&(BufferUsage a, BufferUsage b) { return (static_cast<uint8_t>(a) & static_cast<uint8_t>(b)) != 0; }

	enum class CpuAccess : uint8_t {
		None,       // GPU-only
		Write,      // CPU → GPU
		Read,       // GPU → CPU
		ReadWrite
	};

	enum class MapMode : uint8_t { Read, Write, ReadWrite };

	enum class VertexFormat : uint8_t {
		Float,
		Float2,
		Float3,
		Float4,

		Int,
		Int2,
		Int3,
		Int4,

		UInt,
		UInt2,
		UInt3,
		UInt4,

		// Four 16-bit parts: signed, read as -1..1 floats; unsigned, read as 0..1 floats; signed, read as ints.
		Short4Norm,
		UShort4Norm,
		Short4
	};

	enum class CompareOp : uint8_t {
		None,
		Less,
		LessEqual,
		Greater,
		GreaterEqual,
		Equal,
		NotEqual,
		Always,
		Never,
	};

	// What a pixel's stencil becomes: kept, zero, or the reference (its writeMask's bits of it).
	enum class StencilOp : uint8_t { Keep, Zero, Replace };

	enum class VertexInputRate : uint8_t { PerVertex, PerInstance };

	enum class BlitMask : uint8_t { Color = 0x1, Depth = 0x2, Stencil = 0x4 };

	inline BlitMask operator|(BlitMask a, BlitMask b) { return static_cast<BlitMask>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b)); }
	inline bool operator&(BlitMask a, BlitMask b) { return (static_cast<uint8_t>(a) & static_cast<uint8_t>(b)) != 0; }

	enum class BlitFilter : uint8_t { Nearest, Linear };

	// DontCare: what the attachment holds is undefined at the pass's start (load) or after its end (store), on every backend
	// dropped where the device can drop it (Vulkan's own, OpenGL invalidates it, Direct3D discards it).
	enum class AttachmentLoadOp : uint8_t { Load, Clear, DontCare };

	enum class AttachmentStoreOp : uint8_t { Store, DontCare };

	// LineStrip rather than a line loop: Vulkan has no loop topology, so the closing segment is the
	// caller's job -- repeat the first vertex. The enum used to carry LineLoop, which OpenGL honoured
	// and Vulkan silently downgraded to a strip.
	enum class PrimitiveTopology : uint8_t { Triangles, TriangleStrip, Lines, Points, LineStrip, Patches };

	enum class CullMode : uint8_t { None, Front, Back };

	enum class FrontFace : uint8_t { ClockWise, CounterClockWise };

	enum class PolygonFillMode : uint8_t { Fill, Line };

	enum class BlendFactor : uint8_t { One, Zero, SrcAlpha, OneMinusSrcAlpha };
	
	enum class CommandListType : uint8_t { Graphics, Compute, Transfer };

	enum class PipelineStage : uint32_t {
		None = 0,
		DrawIndirect = 1u << 0,
		VertexInput = 1u << 1,
		VertexShader = 1u << 2,
		FragmentShader = 1u << 3,
		ColorAttachmentOutput = 1u << 4,
		LateFragmentTests = 1u << 5,
		Transfer = 1u << 6,
		Host = 1u << 7,
		AllGraphics = 1u << 8,
		AllCommands = 1u << 9,
		Compute = 1u << 10,
	};

	inline PipelineStage operator|(PipelineStage a, PipelineStage b) {
		return static_cast<PipelineStage>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
	}
	inline bool operator&(PipelineStage a, PipelineStage b) {
		return (static_cast<uint32_t>(a) & static_cast<uint32_t>(b)) != 0;
	}

	enum class AccessMask : uint32_t {
		None = 0,
		IndirectCommandRead = 1u << 0,
		IndexRead = 1u << 1,
		VertexAttributeRead = 1u << 2,
		UniformRead = 1u << 3,
		ShaderRead = 1u << 4,
		ShaderWrite = 1u << 5,
		ColorAttachmentRead = 1u << 6,
		ColorAttachmentWrite = 1u << 7,
		DepthStencilAttachmentRead = 1u << 8,
		DepthStencilAttachmentWrite = 1u << 9,
		TransferRead = 1u << 10,
		TransferWrite = 1u << 11,
		HostRead = 1u << 12,
		HostWrite = 1u << 13,
	};

	inline AccessMask operator|(AccessMask a, AccessMask b) {
		return static_cast<AccessMask>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
	}
	inline bool operator&(AccessMask a, AccessMask b) {
		return (static_cast<uint32_t>(a) & static_cast<uint32_t>(b)) != 0;
	}

	struct PipelineBarrier {
		PipelineStage srcStage = PipelineStage::AllCommands;
		PipelineStage dstStage = PipelineStage::AllCommands;
		AccessMask srcAccess = AccessMask::None;
		AccessMask dstAccess = AccessMask::None;
	};

	// The *Dynamic buffer types take their offset at cmdBindDescriptorSets instead of at the write, so a set
	// written once can point at a new allocTransient range every frame. Their write must give the range.
	// StorageImage: one level of a texture made with TextureUsage::Storage (DescriptorImageInfo's texture and mipLevel, no
	// sampler), read and written by a compute shader (imageLoad, imageStore). A dispatch with one bound waits for what read
	// that level before it, and whatever reads it after waits for the dispatch: no barrier is the caller's.
	enum class DescriptorType : uint8_t { UniformBuffer, StorageBuffer,	CombinedImageSampler, UniformBufferDynamic, StorageBufferDynamic,
		StorageImage, };

	inline bool isDynamicDescriptor(DescriptorType type) {
		return type == DescriptorType::UniformBufferDynamic || type == DescriptorType::StorageBufferDynamic;
	}

	// Descriptions
	struct ShaderModuleDesc {
		ShaderStage stage;
		std::string name;     // identifies the shader in messages and, on Vulkan, in the binary cache
		std::string source;   // include-expanded GLSL; both backends compile this text
	};

	struct TextureDesc {
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t depth = 1;   // a volume's slices; an array's layers
		uint32_t mipLevels = 1;
		uint32_t arrayLayers = 1; // read by no backend: an array has `depth` layers on every one

		TextureDimension dimension = TextureDimension::Tex2D;
		TextureFormat    format = TextureFormat::RGBA8;
		TextureUsage     usage = TextureUsage::Sampled;
		uint32_t         sampleCount = 1; // 1, 2, 4, or 8
		TextureSwizzle   swizzle = TextureSwizzle::None;
		// What the texture is, as the device's memory is counted by (RenderHardwareInterface::textureGroups): textures of
		// one name are one group. Any text the caller keeps or not: the RHI keeps its own copy. None: its size and format.
		const char*      debugName = nullptr;
		// Why it stays while nothing uses it, in a few words: what every frame reads, what cannot be made again. The rule is
		// the other way round -- what is not used is let go of by who made it (ReleasedWhenIdle) -- so what is made outside of
		// that and says nothing here is one nobody thought of: TextureGroup::kept, empty.
		const char*      always = nullptr;
	};

	inline bool isBlockCompressed(TextureFormat format) {
		return format == TextureFormat::BC4_UNORM || format == TextureFormat::BC7_UNORM || format == TextureFormat::BC7_SRGB;
	}

	// The levels a texture is made with on every backend, its desc's mipLevels as made: one for a multisampled texture and
	// for a volume (no backend builds or uploads a volume's chain; one asked for more is told so), at least one otherwise.
	uint32_t madeMipLevels(const TextureDesc& desc);

	bool isDepthFormat(TextureFormat format);
	bool hasStencil(TextureFormat format);
	bool isIntegerFormat(TextureFormat format);

	// Whether a texture's levels past the first are built from the texels given at its creation, on every backend: a
	// colour format every device can both filter and draw into -- not an integer, depth, block compressed or shared
	// exponent (RGB9_E5) one. Given texels in another format, the levels past the first are zero.
	bool buildsMipChain(TextureFormat format);

	// Whether createTexture takes the texels it is given, on every backend: a single-sampled 2D texture's first level or a
	// volume's slices. An array's layers and a cube's faces are written by updateTexture and updateCubeFace: texels given
	// for one, or for a multisampled texture, are refused with an error and the texture is made as without them.
	bool takesTexelsAtCreation(const TextureDesc& desc, const void* data);

	struct WriteDescriptor;
	struct DescriptorSetLayoutBinding;
	// Whether a write's elements, from its arrayElement, fall within its binding's array; said aloud where not.
	bool writeFits(const WriteDescriptor& write, const DescriptorSetLayoutBinding& declared);
	// A write's elements put into what a binding keeps, from `first`: the vector grown to them, the others kept.
	template<class T>
	void placeElements(std::vector<T>& kept, const uint32_t first, const std::vector<T>& given) {
		if (kept.size() < first + given.size()) {
			kept.resize(first + given.size());
		}
		std::copy(given.begin(), given.end(), kept.begin() + first);
	}

	// The order readbackTexture hands rows in. Image: the top of the picture first, as an image file holds it -- a
	// render target read upright on every backend (they all store row 0 at clip Y -1, the bottom). Texture: row 0 first,
	// as the texture holds it -- what an upload's first row was, so a texture written and read back is unchanged.
	enum class ReadbackRows : uint8_t { Image, Texture };

	// Bytes of one texel of the data a caller gives for this format: every channel at its size, packed formats whole. Each
	// format named, none left to a default: one left to it once was 4 bytes for R8UI, R16 and RGBA16UI alike, and an upload
	// of them read past or short of its data.
	inline uint32_t bytesPerPixel(TextureFormat format) {
		switch (format) {
		case TextureFormat::R8:
		case TextureFormat::R8_SNORM:
		case TextureFormat::R8I:
		case TextureFormat::R8UI: return 1;
		case TextureFormat::R16:
		case TextureFormat::R16_SNORM:
		case TextureFormat::R16F:
		case TextureFormat::R16I:
		case TextureFormat::R16UI:
		case TextureFormat::RG8:
		case TextureFormat::RG8_SNORM:
		case TextureFormat::RG8I:
		case TextureFormat::RG8UI:
		case TextureFormat::DEPTH_COMPONENT16: return 2;
		case TextureFormat::RGB8:
		case TextureFormat::RGB8_SNORM:
		case TextureFormat::SRGB8:
		case TextureFormat::RGB8I:
		case TextureFormat::RGB8UI: return 3;
		case TextureFormat::RG16:
		case TextureFormat::RG16_SNORM:
		case TextureFormat::RG16F:
		case TextureFormat::RG16I:
		case TextureFormat::RG16UI:
		case TextureFormat::RGBA8:
		case TextureFormat::RGBA8_SNORM:
		case TextureFormat::SRGB8_ALPHA8:
		case TextureFormat::RGBA8I:
		case TextureFormat::RGBA8UI:
		case TextureFormat::RGB10_A2:
		case TextureFormat::RGB10_A2UI:
		case TextureFormat::R11F_G11F_B10F:
		case TextureFormat::RGB9_E5:
		case TextureFormat::R32F:
		case TextureFormat::R32I:
		case TextureFormat::R32UI:
		case TextureFormat::DEPTH_COMPONENT24:
		case TextureFormat::DEPTH_COMPONENT32:
		case TextureFormat::DEPTH_COMPONENT32F:
		case TextureFormat::DEPTH24_STENCIL8: return 4;
		case TextureFormat::RGB16_SNORM:
		case TextureFormat::RGB16F:
		case TextureFormat::RGB16I:
		case TextureFormat::RGB16UI: return 6;
		case TextureFormat::RGBA16:
		case TextureFormat::RGBA16F:
		case TextureFormat::RGBA16I:
		case TextureFormat::RGBA16UI:
		case TextureFormat::RG32F:
		case TextureFormat::RG32I:
		case TextureFormat::RG32UI:
		case TextureFormat::DEPTH32F_STENCIL8: return 8;
		case TextureFormat::RGB32F:
		case TextureFormat::RGB32I:
		case TextureFormat::RGB32UI: return 12;
		case TextureFormat::RGBA32F:
		case TextureFormat::RGBA32I:
		case TextureFormat::RGBA32UI: return 16;
		// OpenGL's old formats, Direct3D having none of them: given as RGBA8 on every backend, made RGBA8 where missing.
		case TextureFormat::R3_G3_B2:
		case TextureFormat::RGB4:
		case TextureFormat::RGB5:
		case TextureFormat::RGBA2:
		case TextureFormat::RGBA4:
		case TextureFormat::RGB5_A1:
		case TextureFormat::RGB10:
		case TextureFormat::RGB12:
		case TextureFormat::RGBA12: return 4;
		// Given in blocks (imageBytes): a texel is no whole number of bytes.
		case TextureFormat::BC4_UNORM:
		case TextureFormat::BC7_UNORM:
		case TextureFormat::BC7_SRGB: return 0;
		}
		return 4;
	}

	// Bytes of one w x h image of this format, rows packed: whole 4x4 blocks for a block compressed one.
	inline uint64_t imageBytes(TextureFormat format, uint32_t w, uint32_t h) {
		if (isBlockCompressed(format)) {
			const uint64_t blocks = static_cast<uint64_t>((w + 3u) / 4u) * ((h + 3u) / 4u);
			return blocks * (format == TextureFormat::BC4_UNORM ? 8u : 16u);
		}
		return static_cast<uint64_t>(w) * h * bytesPerPixel(format);
	}

	// Bytes a texture of this description takes on the device, every level, layer and sample of it.
	inline uint64_t textureBytes(const TextureDesc& desc) {
		// An array gives its layers in depth or arrayLayers (usually both); depth also counts for a volume.
		const uint64_t layers = desc.dimension == TextureDimension::Cube ? 6u
			: desc.dimension == TextureDimension::Array ? (std::max)({ 1u, desc.depth, desc.arrayLayers })
			: desc.dimension == TextureDimension::Tex3D ? (std::max)(1u, desc.depth) : 1u;
		const uint32_t levels = desc.sampleCount > 1 ? 1u : (std::max)(1u, desc.mipLevels);
		uint64_t bytes = 0;
		for (uint32_t level = 0; level < levels; ++level) {
			bytes += imageBytes(desc.format, (std::max)(1u, desc.width >> level), (std::max)(1u, desc.height >> level));
		}
		return bytes * layers * (std::max)(1u, desc.sampleCount);
	}

	// Full mip chain for a texture of this size. Both backends build the levels from level 0 when the
	// description asks for more than one.
	inline uint32_t mipLevelsFor(uint32_t width, uint32_t height) {
		uint32_t levels = 1;
		for (uint32_t side = (std::max)(width, height); side > 1u; side >>= 1) {
			++levels;
		}
		return levels;
	}

	// What ClampToBorder reads past a texture's edge: the colours every backend has (Vulkan has no other without an
	// extension).
	enum class BorderColor : uint8_t { TransparentBlack, OpaqueBlack, OpaqueWhite };

	struct SamplerDesc {
		FilterMode  minFilter = FilterMode::Linear;
		FilterMode  magFilter = FilterMode::Linear;
		AddressMode addressU = AddressMode::ClampToEdge; //wrap.S
		AddressMode addressV = AddressMode::ClampToEdge; //wrap.T
		AddressMode addressW = AddressMode::ClampToEdge; //wrap.R
		CompareOp   compareOp = CompareOp::None;
		float       maxAnisotropy = 1.f;
		BorderColor borderColor = BorderColor::OpaqueBlack;
	};

	struct FramebufferAttachmentDesc {
		TextureHandle		texture;
		uint32_t            mipLevel = 0;
		uint32_t            layer = 0;   // for 2D-array / 3D / cubemap; UINT32_MAX = all layers (gl_Layer)
	};

	struct FramebufferDesc {
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t layers = 1;
		RenderPassHandle renderPass = {}; // Vulkan: compatible render pass

		std::vector<FramebufferAttachmentDesc> colorAttachments;
		std::optional<FramebufferAttachmentDesc> depthStencilAttachment;
		// The rate image of a pass that has one (RenderPassDesc::shadingRate), a texture made with TextureUsage::ShadingRate.
		std::optional<FramebufferAttachmentDesc> shadingRate;
	};

	// A part of one texture's level and layer copied into another's (RenderHardwareInterface::cmdCopyTexture): where from
	// in the source's texels, where to in the destination's, how large in the source's.
	struct TextureCopy {
		uint32_t srcLevel = 0, srcLayer = 0, srcX = 0, srcY = 0;
		uint32_t dstLevel = 0, dstLayer = 0, dstX = 0, dstY = 0;
		uint32_t width = 0, height = 0;
	};
	// Whether that copy can be made, by one rule on every backend, said why not in the log: both textures of a sample a
	// texel, no depth, volume, cube or grey among them; both parts inside their levels; and one format -- or, into a block
	// compressed one, texels that are its blocks: RGBA32UI into those of 16 bytes, RG32UI into those of 8, a texel a block
	// (what a compute shader packs, which can write no compressed texture itself). Parts of a compressed texture are whole
	// blocks.
	bool textureCopyFits(const TextureDesc& src, const TextureDesc& dst, const TextureCopy& copy);

	// How cmdBlit moves one attachment into another, the same on every backend (the rule at cmdBlit). Copy: as it is.
	// Resolve: a multisampled colour's samples averaged into one. Scale: drawn over the destination by the filter, a
	// depth by Nearest. Refused: not moved, said by an error.
	enum class BlitKind : uint8_t { Copy, Resolve, Scale, Refused };
	BlitKind blitKind(const TextureDesc& src, uint32_t srcWidth, uint32_t srcHeight, const TextureDesc& dst, uint32_t dstWidth,
		uint32_t dstHeight, bool depth);

	struct BufferDesc {
		size_t size = 0;
		BufferUsage usage = BufferUsage::Vertex;
		CpuAccess cpuAccess = CpuAccess::Write;
		const char* debugName = nullptr;
		const char* always = nullptr; // as TextureDesc::always
	};

	// While one is there, what this thread makes on the device is let go of by its maker once nothing has used it for a while.
	class ReleasedWhenIdle {
	public:
		ReleasedWhenIdle();
		~ReleasedWhenIdle();
		ReleasedWhenIdle(const ReleasedWhenIdle&) = delete;
		ReleasedWhenIdle& operator=(const ReleasedWhenIdle&) = delete;
	};

	struct VertexAttributeDesc {
		std::uint32_t location = 0;
		std::uint32_t binding = 0;
		VertexFormat  format = VertexFormat::Float3;
		std::uint32_t offset = 0;
		bool          normalized = false; // for openGL only
	};

	struct VertexBindingDesc {
		std::uint32_t binding = 0;   
		std::uint32_t stride = 0; // sizeof(Vertex)
		VertexInputRate inputRate = VertexInputRate::PerVertex;
	};

	struct VertexLayoutDesc {
		std::vector<VertexBindingDesc>   bindings;
		std::vector<VertexAttributeDesc> attributes;
	};

	struct RenderPassColorAttachmentDesc {
		AttachmentLoadOp  loadOp = AttachmentLoadOp::Clear;
		AttachmentStoreOp storeOp = AttachmentStoreOp::Store;
		RhiVec4           clearColor{ 0.f, 0.f, 0.f, 1.f };
		TextureFormat     format = TextureFormat::RGBA8; // Vulkan: attachment format
	};

	struct RenderPassDepthAttachmentDesc {
		AttachmentLoadOp  loadOp = AttachmentLoadOp::Clear;
		AttachmentStoreOp storeOp = AttachmentStoreOp::Store;
		float             clearDepth = 1.f;
		uint8_t           clearStencil = 0;
		bool              hasStencil = false;
		TextureFormat     format = TextureFormat::DEPTH_COMPONENT24;
		// The depth its pipelines write is their clip z of 0..1 as it is, not OpenGL's -1..1 halved into 0..1: a depth
		// kept reversed (1 near, 0 far) is worth keeping so for a float's fineness near 0, which the halving would lose.
		// Every pipeline drawing in the pass alike, whatever its compare op; a pipeline takes it from the pass it is made for
		// (GraphicsPipelineDesc::renderPass), so it draws in passes that say the same.
		bool              clipZeroToOne = false;
	};

	struct RenderPassDesc {
		uint32_t						colorAttachmentCount = 0;
		RenderPassColorAttachmentDesc	colorAttachments[8];
		bool							hasDepthStencil = false;
		RenderPassDepthAttachmentDesc	depthAttachment;
		uint32_t						sampleCount = 1;
		// Its pipelines that shade coarsely (GraphicsPipelineDesc::coarseShading) shade each block of pixels at the rate an
		// image tells (FramebufferDesc::shadingRate). Only where the device has it (shadingRateTexel() > 0); else ignored.
		bool							shadingRate = false;
	};

	struct RenderPassBeginInfo {
		RenderPassHandle   renderPass;
		FramebufferHandle  framebuffer;
		int                x = 0, y = 0;
		int                width = 0, height = 0;

		// The clear colours of the first attachments, in order, in place of the pass's: one for each it gives, the pass's
		// own for the rest.
		std::span<const RhiVec4> overrideClearColors;
		const float* overrideClearDepth = nullptr;
		const uint8_t* overrideClearStencil = nullptr;
		// Its draws may be recorded in parts, each on a thread of its own (beginParts).
		bool parts = false;
	};

	// What a render pass covers of its framebuffer (fbWidth x fbHeight), the same on every backend: from (x, y), the width
	// and height RenderPassBeginInfo asks, one of 0 reaching the framebuffer's edge. Its draws start with that as their
	// viewport (passViewport); its clears cover, and its draws are cut to, that held inside the framebuffer, at least a
	// pixel (passArea).
	struct RhiRect {
		int x = 0;
		int y = 0;
		int width = 0;
		int height = 0;
	};
	RhiRect passViewport(const RenderPassBeginInfo& info, uint32_t fbWidth, uint32_t fbHeight);
	RhiRect passArea(const RenderPassBeginInfo& info, uint32_t fbWidth, uint32_t fbHeight);

	// The stencil's test and writes, the same for both faces: a pixel passes where (reference & compareMask) compareOp
	// (its stencil & compareMask); its stencil's writeMask bits then become what the op for the outcome says.
	struct StencilStateDesc {
		bool      enabled = false;
		CompareOp compareOp = CompareOp::Always;
		StencilOp failOp = StencilOp::Keep;      // the stencil test failed
		StencilOp depthFailOp = StencilOp::Keep; // it passed, the depth test failed
		StencilOp passOp = StencilOp::Keep;      // both passed
		uint8_t   reference = 0;
		uint8_t   compareMask = 0xFF;
		uint8_t   writeMask = 0xFF;
	};

	// depthTest false: every fragment passes and no depth is written, whatever depthWrite says (as every API takes it; a
	// depth written for every fragment is a test by Always). CompareOp::None passes every fragment, as Always.
	struct DepthStencilStateDesc {
		bool      depthTest = true;
		bool      depthWrite = true;
		CompareOp depthCompareOp = CompareOp::Less;
		// Only with a depth attachment that has a stencil (RenderPassDepthAttachmentDesc::hasStencil).
		StencilStateDesc stencil;
	};

	// The depth test a backend sets for `desc`, the same on every one (DepthStencilStateDesc): written only where it is
	// tested, by Always where it names no comparison.
	struct DepthRule {
		bool test = false;
		bool write = false;
		CompareOp compare = CompareOp::Always;
	};
	inline DepthRule depthRule(const DepthStencilStateDesc& desc) {
		DepthRule rule;
		rule.test = desc.depthTest;
		rule.write = desc.depthTest && desc.depthWrite;
		rule.compare = desc.depthCompareOp == CompareOp::None ? CompareOp::Always : desc.depthCompareOp;
		return rule;
	}

	struct BlendStateDesc {
		bool       enabled = false;
		BlendFactor srcColor = BlendFactor::SrcAlpha;
		BlendFactor dstColor = BlendFactor::OneMinusSrcAlpha;
		// The alpha's own factors; unset, it is blended as the colour is.
		std::optional<BlendFactor> srcAlpha;
		std::optional<BlendFactor> dstAlpha;
	};

	struct PipelineShaders {
		ShaderModuleHandle vertex;
		ShaderModuleHandle fragment;
		ShaderModuleHandle geometry;     // optional
		ShaderModuleHandle tessControl;  // optional
		ShaderModuleHandle tessEval;     // optional
		// compute separately in ComputePipelineDesc
	};

	struct ComputePipelineDesc {
		ShaderModuleHandle compute;
		std::vector<DescriptorSetLayoutHandle> descriptorSetLayouts;
		uint32_t pushConstantSize = 0;
	};

	struct GraphicsPipelineDesc {
		PipelineShaders shaders;

		VertexLayoutDesc		layout;

		PrimitiveTopology		topology = PrimitiveTopology::Triangles;
		CullMode				cullMode = CullMode::Back;
		FrontFace				frontFace = FrontFace::CounterClockWise;
		PolygonFillMode			fillMode = PolygonFillMode::Fill;
		DepthStencilStateDesc	depthStencilState;
		BlendStateDesc			blend;
		// False: nothing reaches the colour attachments, only the depth -- a depth pre-pass inside a pass that has them.
		// A fragment shader with no colour outputs does not leave them as they were: what it writes there is undefined.
		bool					colorWrite = true;
		// True: the depth it writes is pushed further off by cmdSetDepthBias, set after binding it (a shadow map's casters).
		bool					depthBias = false;
		// True: in a pass with a rate image (RenderPassDesc::shadingRate), each block shaded at the rate it gives there, a
		// fragment then covering up to its size in pixels, its outputs theirs (its depth too, where it writes one); the
		// tests still each pixel's. False, or in a pass without one: a fragment a pixel.
		bool					coarseShading = false;

		// For openGL backend it can be ignored.
		// For Vulkan backend: which render pass and subpass this pipeline is compatible with.
		RenderPassHandle		renderPass = {};
		uint32_t				subpassIndex = 0; // meanwhile only 0
		std::vector<DescriptorSetLayoutHandle> descriptorSetLayouts; // Vulkan pipeline layout
		uint32_t				pushConstantSize = 0;
		ShaderStage				pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
		uint32_t				sampleCount = 1;
		uint32_t				patchControlPoints = 3;
	};

	// Where the pixel cost view's timed fragment shaders find their cycles' words (setPixelCost, Render::PixelCost): the
	// set on Vulkan, past any a pass's pipeline has, and the storage buffer binding on OpenGL, past any shader's.
	inline constexpr uint32_t kPixelCostSet = 7;
	inline constexpr uint32_t kPixelCostBinding = 63;

	// A region of the pixel cost view's buffer: what a render pass `width` x `height` adds to, `offset` bytes into the
	// buffer (a multiple of 256), `size` long. Its first four words are its width and height, then the pixels' cycles a row
	// at a time; written by the view, read by the shaders.
	struct PixelCostRegion {
		uint32_t width = 0;
		uint32_t height = 0;
		size_t offset = 0;
		size_t size = 0;
	};

	struct DescriptorBufferInfo {
		BufferHandle buffer;
		size_t       offset = 0;
		size_t       range = 0; // 0 - whole buffer
	};

	struct DescriptorImageInfo {
		TextureHandle  texture;
		SamplerHandle  sampler;       // none: linear between texels and levels, clamped to the edge, every level read
		uint32_t       mipLevel = 0; // the level a storage image is (StorageImage); a sampled one reads them all
	};

	// No type here: the set's layout fixes one DescriptorType per binding, and a binding number appears
	// at most once in a layout, so (set, binding) already names the descriptor. Carrying a second copy
	// of the type only allowed the caller to contradict the layout -- which OpenGL silently ignored and
	// Vulkan handed to the driver, where it read pImageInfo through a buffer descriptor and faulted.
	// Memory that lives for one frame: per-pass constants, vertices drawn once. Write it through `data`
	// before the list that reads it is submitted; it stays valid until that frame has finished on the GPU,
	// while the next frame writes elsewhere. Bind it as a *Dynamic descriptor (written once with
	// range = size, `offset` passed to cmdBindDescriptorSets) or as a vertex or index buffer at `offset`.
	struct TransientAllocation {
		BufferHandle buffer;
		uint32_t     offset = 0;
		void*        data = nullptr;
		explicit operator bool() const { return data != nullptr; }
	};

	struct WriteDescriptor {
		DescriptorSetHandle set; // in which set to write
		uint32_t            binding = 0; // binding in shader layout

		std::vector<DescriptorBufferInfo> buffers;
		std::vector<DescriptorImageInfo>  images;
		// The binding's array element the first of `buffers` or `images` goes to, the rest after it; the elements outside
		// keep what they had. A write past the array's end (the layout's count) is refused aloud (writeFits). Last, so a
		// write made by its fields in order needs none.
		uint32_t            arrayElement = 0;
	};

	struct DescriptorSetLayoutBinding {
		uint32_t		binding = 0;
		DescriptorType	type;
		ShaderStage		stageMask;          // which shader stages will access this binding
		uint32_t		count = 1;          // for texture arrays
	};

	struct DescriptorSetLayoutDesc {
		std::vector<DescriptorSetLayoutBinding> bindings;
	};

	// One binding number, one descriptor. OpenGL would tolerate a repeat, because there an image and a
	// buffer land in separate namespaces, but Vulkan cannot express it inside a set and no shader or
	// layout in this engine asks for it -- every one keeps its numbers distinct and puts images and
	// buffers in separate sets.
	inline bool descriptorLayoutHasDuplicateBinding(const DescriptorSetLayoutDesc& desc) {
		for (size_t i = 0; i < desc.bindings.size(); ++i) {
			for (size_t j = i + 1; j < desc.bindings.size(); ++j) {
				if (desc.bindings[i].binding == desc.bindings[j].binding) {
					return true;
				}
			}
		}
		return false;
	}

	// The window a backend draws into, as the host sees it now. GLFW is the windowing layer both
	// backends are written against; the host's own window class stays on its side.
	struct RhiSurface {
		GLFWwindow* window = nullptr;   // null: nothing to present to
		bool visible = false;
		int width = 0;                  // window size
		int height = 0;
		int renderWidth = 0;            // resolution frames are rendered at
		int renderHeight = 0;
		int backbufferWidth = 0;        // default framebuffer, in pixels
		int backbufferHeight = 0;
	};

	// Everything the RHI needs from whoever owns it. It used to call Engine::instance() for these
	// things, which meant a backend could not be created without a whole engine standing
	// behind it, and that is what made the RHI untestable on its own. The owner implements this;
	// a test implements it with a stub and no engine at all.
	class RhiHost {
	public:
		virtual ~RhiHost() = default;
		virtual RhiSurface surface() const = 0;
		virtual bool presentToScreen() const = 0;
		// Include-expanded GLSL for a path as given to loadShader; empty when it does not exist.
		virtual std::string loadShaderSource(std::string_view path) const = 0;
		// Where a backend may cache compiled shader binaries. Empty: compile every time.
		virtual std::filesystem::path shaderCacheDir() const { return {}; }
		// Around a shader compile that could not use the cache, which can take a moment on a cold start.
		virtual void onShaderCompile(std::string_view name, bool finished) const { (void)name; (void)finished; }
		// f(0) .. f(count - 1), all done as it returns: side by side where the host has threads to do them on.
		virtual void sideBySide(const size_t count, const std::function<void(size_t)>& f) const { oneByOne(count, f); }
		static void oneByOne(const size_t count, const std::function<void(size_t)>& f) {
			for (size_t i = 0; i < count; ++i) {
				f(i);
			}
		}
	};

	// What one call of the device's own temporal upscaler takes (rhi/Upscale.h).
	struct UpscaleDesc;
	class RhiSwitch;

	class RenderHardwareInterface {
	public:
		RenderHardwareInterface(const RenderHardwareInterface& other) = delete;
		RenderHardwareInterface(RenderHardwareInterface&& other) noexcept = delete;
		RenderHardwareInterface& operator=(const RenderHardwareInterface& other) = delete;
		RenderHardwareInterface& operator=(RenderHardwareInterface&& other) noexcept = delete;

		RenderHardwareInterface() = default;
		virtual ~RenderHardwareInterface() = default;

		// Set before init(). Without a host the RHI runs headless: it presents nothing and reports
		// no window, which is exactly what an offscreen test wants.
		void setHost(RhiHost* host) { m_host = host; }
		RhiHost* host() const { return m_host; }

		// What the textures and buffers created through this RHI take on the device, by their descriptions: the
		// driver's own overhead and the swapchain are not in it. Any thread.
		struct GpuMemory {
			uint64_t targets = 0;  // textures rendered into
			uint64_t depth = 0;    // depth attachments: shadow maps, depth buffers
			uint64_t textures = 0; // only sampled: material textures, lookup tables
			uint64_t meshes = 0;   // vertex and index buffers
			uint64_t buffers = 0;  // every other buffer
			uint64_t host = 0;     // buffers in the computer's own memory, the device's reach into it: not in total
			uint64_t reserved = 0; // what the backend has taken from the driver for all of these, its blocks' free room with it: 0 not known
			uint64_t device = 0;   // what the card has of its own, all in all: 0 not known
			// What the system counts this process has, the driver's own with it: on the card and in the computer's memory; 0 not known.
			uint64_t taken = 0;
			uint64_t takenHost = 0;
			uint64_t total() const { return targets + depth + textures + meshes + buffers; }
		};
		virtual GpuMemory gpuMemory() const {
			const auto read = [this](const MemoryKind kind) { return static_cast<uint64_t>(m_memory[static_cast<size_t>(kind)].load(std::memory_order_relaxed)); };
			return { read(MemoryKind::Targets), read(MemoryKind::Depth), read(MemoryKind::Textures), read(MemoryKind::Meshes), read(MemoryKind::Buffers),
				read(MemoryKind::Host) };
		}
		// The textures of gpuMemory by what they are: one group a name (TextureDesc::debugName) and use, the largest first.
		enum class TextureRole : uint8_t { Target, Depth, Sampled }; // as gpuMemory's targets, depth and textures
		struct TextureGroup {
			std::string name;
			TextureRole role = TextureRole::Sampled;
			uint32_t count = 0;
			uint64_t bytes = 0;
			// What keeps it there: TextureDesc::always, or that it is released when idle (ReleasedWhenIdle); empty where any of
			// them said neither.
			std::string kept;
		};
		virtual std::vector<TextureGroup> textureGroups() const;
		// The same of its buffers, by BufferDesc::debugName and where they lie.
		enum class BufferRole : uint8_t { Mesh, Buffer, Host }; // as gpuMemory's meshes, buffers and host
		struct BufferGroup {
			std::string name;
			BufferRole role = BufferRole::Buffer;
			uint32_t count = 0;
			uint64_t bytes = 0;
			std::string kept; // as TextureGroup::kept
		};
		virtual std::vector<BufferGroup> bufferGroups() const;
		// What the driver has taken by itself, past what was asked of it, by the kind of thing it took it for (a pipeline, a
		// command pool): the largest first. Only where the device tells and the application was started with
		// SFE_ALLOCATION_TRACE=1 in its environment; empty otherwise.
		struct DriverGroup {
			std::string what;
			bool host = false; // in the computer's memory
			uint32_t count = 0;
			uint64_t bytes = 0;
		};
		virtual std::vector<DriverGroup> driverGroups() const { return {}; }

		// Threads. One thread is the device's (bindDeviceThread; init binds the thread it is called on): it records the
		// frame's lists and submits them, presents, reads back and reloads shaders, and every call not named below is its.
		// Any thread may also make, fill and let go of the device's objects -- create*, allocate*, createBuffer and
		// createTexture with their contents, update*, destroy*, free*, updateDescriptorSets -- all at once and while the
		// device's thread records, none of them waiting for the GPU or for that thread: what is made is there for any list
		// begun after the call returns, its contents included, and a write or a release asked for off the device's thread is
		// done by it before the next list it begins (beginFrame, beginCommandList), in the order asked. A write's bytes asked
		// off the device's thread are copied once, by the thread that asks it, into memory the GPU copies from (an upload
		// chunk, D3D11's staging resource): the device's thread records the copy and touches no byte of it (D3D11's buffer
		// that is only uniform alone excepted: its bytes are kept on the CPU, in what a map hands out). A resource is let go
		// of, or written, only by whoever owns it, as on one thread. Every backend alike: OpenGL, whose objects are its
		// context's, makes what another thread asks on the device's thread, from the same upload chunks.
		// The calling thread made the device's (the engine's render thread as it starts, its main one as it stops).
		virtual void bindDeviceThread() { m_deviceThread.store(std::this_thread::get_id(), std::memory_order_release); }
		virtual bool onDeviceThread() const { return m_deviceThread.load(std::memory_order_acquire) == std::this_thread::get_id(); }

		// The device made and ready to draw: false where it could not be (no such GPU, no driver, a step of it failing --
		// the step's fatal message says which), what it did make left for cleanup(), which takes a device made in part.
		[[nodiscard]] virtual bool init() = 0;
		virtual void cleanup() = 0;
		// The device's thread: everything asked for so far done by the GPU.
		virtual void waitIdle() = 0;

		virtual GraphicsBackend backend() const = 0;
		// The texture present() puts on the window. The only presentation state the RHI keeps: streaming
		// or capturing a frame is the host's job, built on readbackTexture and cmdBlit.
		virtual void setPresentBlitSource(TextureHandle texture, SamplerHandle sampler) = 0;
		// The pixel cost view's buffer (Render::PixelCost; BufferUsage::Storage) and its regions: from now on each render
		// pass gives its timed fragment shaders the region of its size (within a texel), one of 0 x 0 if none is, as the
		// storage buffer at kPixelCostSet, binding 0 on Vulkan (each pipeline whose shaders declare it made with that set
		// past its own, bound before its draws as a dynamic storage buffer of the largest region's range: the buffer has
		// room for it from each region's start) and kPixelCostBinding on OpenGL. An empty handle, none.
		virtual void setPixelCost(BufferHandle buffer, const std::vector<PixelCostRegion>& regions) { (void)buffer; (void)regions; }
		// Whether a shader can read the GPU's clock (GL_ARB_shader_clock; on Vulkan VK_KHR_shader_clock, enabled where the
		// device has it): what the pixel cost view times by.
		virtual bool shaderClock() const { return false; }
		// A frame's start, before its first list: what other threads asked of the device done, the frame's slot
		// waited for where the backend keeps frames in flight.
		virtual void beginFrame() = 0;
		// The slot of the frame being recorded, of framesInFlight: what a ring of per-frame resources is indexed by.
		virtual uint32_t frameInFlight() const = 0;
		virtual uint32_t framesInFlight() const = 0;

		virtual PipelineHandle createGraphicsPipeline(const GraphicsPipelineDesc& desc) = 0;
		virtual PipelineHandle createComputePipeline(const ComputePipelineDesc& desc) = 0;
		virtual void destroyGraphicsPipeline(PipelineHandle pipeline) = 0;
		// Whether a pipeline is there to draw or dispatch by. One a backend makes later -- OpenGL's, asked for off the
		// thread its context is on -- is Pending until it is made; one whose shaders do not compile or link on this device
		// Failed (what is recorded by it is dropped), as is a handle no pipeline was made for. A part that cannot do its
		// work without its pipelines asks before it leans on them.
		enum class PipelineMade : uint8_t { Pending, Made, Failed };
		virtual PipelineMade pipelineMade(PipelineHandle pipeline) const { return pipeline ? PipelineMade::Made : PipelineMade::Failed; }
		// Device thread. The shader modules and pipelines `make` asks for on this thread made side by side (RhiHost::sideBySide),
		// all of them there as this returns: a renderer's hundred and fifty, a compile and the driver's work each, one after
		// another were nearly all of its making. Their handles are given at once, live; one used inside `make` already --
		// bound, or let go of what it is made of -- has all asked for till then made first. One that cannot be made is said as
		// ever, its handle's pipeline Failed (pipelineMade) and what is recorded by it dropped. A backend that has no such way
		// makes each as it is asked for.
		virtual void makeTogether(const std::function<void()>& make) { make(); }
		// The worst of a part's pipelines -- Failed over Pending over Made --, and the name given with the first of the
		// worst where one is not made.
		PipelineMade pipelinesMade(std::initializer_list<std::pair<const char*, PipelineHandle>> pipelines, const char** notMade = nullptr) const {
			PipelineMade worst = PipelineMade::Made;
			for (const auto& [name, pipeline] : pipelines) {
				const PipelineMade made = pipelineMade(pipeline);
				const bool worse = made == PipelineMade::Failed ? worst != PipelineMade::Failed : made == PipelineMade::Pending && worst == PipelineMade::Made;
				if (worse) {
					worst = made;
					if (notMade) {
						*notMade = name;
					}
				}
			}
			return worst;
		}
		// desc.mipLevels as madeMipLevels says. `data`: a 2D texture's first level or a volume's slices
		// (takesTexelsAtCreation), the levels past the first built from it where the format allows (buildsMipChain) and
		// zero otherwise. Without texels every level is zero (a block compressed one's are left to the caller's writes).
		virtual TextureHandle createTexture(const TextureDesc& desc, const void* data = nullptr) = 0;
		// A sampled 2D texture with each of its desc.mipLevels levels given, `levels` from the largest: the chain as the
		// caller made it, never one the backend builds. Uploaded in one go where the backend can; createTexture and an
		// updateTexture a level otherwise.
		virtual TextureHandle createTextureLevels(const TextureDesc& desc, const std::vector<const void*>& levels);
		virtual void destroyTexture(TextureHandle texture) = 0;
		// What two sampled textures hold on the device traded, each handle keeping its id: whatever draws with `texture`
		// from the next list on reads what `other` was made with, every descriptor set written with either reading the
		// other's (a list recorded before keeps what it bound), and the reverse. Their descs go with what they hold. Any
		// thread: done where the device is, after what this thread asked of it before (the other made, written). Neither
		// an attachment of a framebuffer. What destroyTexture lets go of after is what the handle holds then: a texture
		// given other levels (TextureStreaming) trades with the one made with them, and that one is let go of, once no
		// frame in flight reads it. Nothing where either is not live.
		virtual void exchangeTextures(TextureHandle texture, TextureHandle other) = 0;

		virtual SamplerHandle createSampler(const SamplerDesc& desc) = 0;
		virtual void destroySampler(SamplerHandle sampler) = 0;

		virtual ShaderModuleHandle createShaderModule(const ShaderModuleDesc& desc) = 0;
		virtual void destroyShaderModule(ShaderModuleHandle handle) = 0;
		// Reads the source through the host and creates a module from it; the same text on both backends.
		ShaderModuleHandle loadShader(ShaderStage stage, std::string_view path);
		// Between frames: every module whose source, read again through the host with its includes, is not the text it
		// was made from is made again, and every pipeline made with it remade as it was, under the same handle -- a
		// shader edited while the engine runs is drawn with at once. One that no longer compiles keeps the old one,
		// and says why. How many modules were remade.
		virtual size_t reloadShaders() = 0;

		virtual FramebufferHandle createFramebuffer(const FramebufferDesc& desc) = 0;
		virtual void destroyFramebuffer(FramebufferHandle framebuffer) = 0;

		// `initialData` is desc.size bytes. Made without it, a buffer reads as zeros until something writes it -- on every
		// backend, never what its memory held before. So a buffer may be read before its first write: a readback ring
		// before the GPU's first pass over it reads a count of none. (OpenGL's glBufferData(nullptr) leaves the store
		// undefined, and a driver once handed the particles' caught ring a freed shader source, read as 1024 drops
		// caught.) A map for writing is of the whole buffer and is all to be written: OpenGL discards what was there.
		virtual BufferHandle createBuffer(const BufferDesc& desc, const void* initialData = nullptr) = 0;
		virtual void destroyBuffer(BufferHandle handle) = 0;
		virtual void updateBuffer(BufferHandle handle, size_t offset = 0, size_t size = 0, const void* data = nullptr) = 0;

		// The device's thread's on every backend (off it, refused: nullptr and an error); another thread writes a buffer by
		// updateBuffer. Mapped for writing (MapMode::Write), the buffer is what was written once it is unmapped, and what was
		// not written is undefined: write all of it.
		virtual void* mapBuffer(BufferHandle handle, MapMode mode) = 0;
		virtual void  unmapBuffer(BufferHandle handle) = 0;

		// See TransientAllocation. Aligned for use as a uniform or storage buffer.
		virtual TransientAllocation allocTransient(size_t size) = 0;
		template<typename T>
		TransientAllocation allocTransient(const T& value) {
			const auto allocation = allocTransient(sizeof(T));
			if (allocation) {
				std::memcpy(allocation.data, &value, sizeof(T));
			}
			return allocation;
		}

		virtual RenderPassHandle createRenderPass(const RenderPassDesc& desc) = 0;
		virtual void destroyRenderPass(RenderPassHandle renderPass) = 0;

		virtual DescriptorSetLayoutHandle createDescriptorSetLayout(const DescriptorSetLayoutDesc& desc) = 0;
		virtual void destroyDescriptorSetLayout(DescriptorSetLayoutHandle layout) = 0;

		virtual DescriptorSetHandle allocateDescriptorSet(DescriptorSetLayoutHandle layout) = 0;
		virtual void freeDescriptorSet(DescriptorSetHandle set) = 0;

		virtual void updateDescriptorSets(const std::vector<WriteDescriptor>& writes) = 0;

		virtual CommandListHandle beginCommandList(CommandListType type) = 0;
		virtual void endCommandList(CommandListHandle cmd) = 0;

		virtual void cmdBeginRenderPass(CommandListHandle cmd, const RenderPassBeginInfo& beginInfo) = 0;
		virtual void cmdEndRenderPass(CommandListHandle cmd) = 0;
		// `count` lists, into `parts`, for parts of the draws of the render pass last begun on `cmd` (begun with `parts`):
		// each recorded on a thread of its own, all at once, from nothing bound but the pass's viewport and scissor, and
		// ended by endPart on that thread before the pass ends. Their draws run where this is called, in the parts' order,
		// after what `cmd` recorded before it and before what `cmd` records after. A part binds, pushes constants, sets
		// dynamic state and draws, nothing else; and while any is open the device's thread makes, writes, uploads and frees
		// nothing (other threads may). False where they cannot be recorded at once -- lists recorded only in order, or a pass not begun with
		// `parts` -- each part then `cmd` itself, to be recorded there one after another, on this thread.
		virtual bool beginParts(CommandListHandle cmd, uint32_t count, CommandListHandle* parts) {
			for (uint32_t part = 0; part < count; ++part) {
				parts[part] = cmd;
			}
			return false;
		}
		virtual void endPart(CommandListHandle part) { (void)part; }

		// Work beside the drawing: a list for dispatches that start once all `cmd` recorded so far is done and run on the
		// device's compute queue while it goes on with what `cmd` records next, until cmdJoin, past which `cmd` has what
		// they wrote. Between render passes, on the device's thread, one at a time, joined before `cmd` ends (endCommandList
		// joins one left open). Either call leaves nothing bound on `cmd`. The forked list takes pipelines, sets, push
		// constants, dispatches, barriers and copies of buffers, nothing else; until the join `cmd` neither reads what it
		// writes nor writes what it reads, and an attachment it touches was made with TextureUsage::Beside. `cmd` itself
		// where there is no such queue, its work then recorded in its place in the frame, in order: the same picture.
		virtual CommandListHandle cmdFork(CommandListHandle cmd) { return cmd; }
		virtual void cmdJoin(CommandListHandle cmd, CommandListHandle forked) { (void)cmd; (void)forked; }
		// Whether the device has such a queue.
		virtual bool worksBeside() const { return false; }

		// What a list has bound, by one rule on every backend. A pipeline handle that is not live is refused with an error,
		// and the draws and dispatches after it are dropped, each with an error, until a live one is bound: none runs with
		// the pipeline bound before it. So is a draw or a dispatch with none bound yet.
		virtual void cmdBindPipeline(CommandListHandle cmd, PipelineHandle pipeline) = 0;

		// `slot` is the vertex binding number (VertexBindingDesc::binding), its stride the bound pipeline's for it. Vertex and
		// index buffers stay bound whatever pipeline is bound before or after them, until bound again.
		virtual void cmdBindVertexBuffer(CommandListHandle cmd, uint32_t slot, BufferHandle handle, uint32_t offset = 0) = 0;
		// `offset` is where index 0 is in bytes, for direct draws: an indexed indirect draw (cmdDrawIndexedIndirect, ...Count)
		// with an index buffer bound at an offset other than 0 is refused with an error on every backend, as OpenGL's
		// indirect draws read indices from the buffer's start (put the offset in the records' firstIndex).
		virtual void cmdBindIndexBuffer(CommandListHandle cmd, BufferHandle handle, IndexType type, uint32_t offset = 0) = 0;
		// The sets at firstSet.., each binding found by its set and binding number (SFE_SET(set, binding)) on every backend:
		// two sets may use the same numbers. `layout` is the pipeline whose layout they are bound with, the one bound last
		// if it is empty; the pipelines drawn with after it take them while their layouts are alike for those sets (the
		// same layouts up to that set and the same push constants, Vulkan's "compatible"). A set handle that is not live
		// refuses the whole bind, with an error. One dynamic offset per *Dynamic binding of the sets, set by set and in
		// ascending binding number.
		virtual void cmdBindDescriptorSets(CommandListHandle cmd, PipelineHandle layout, uint32_t firstSet, const DescriptorSetHandle* sets, uint32_t setCount,
			const uint32_t* dynamicOffsets = nullptr, uint32_t dynamicOffsetCount = 0) = 0;
		virtual void cmdPushConstants(CommandListHandle cmd, PipelineHandle pipeline, ShaderStage stages = ShaderStage::Vertex | ShaderStage::Fragment, const void* data = nullptr, uint32_t size = 0) = 0;

		virtual void cmdDraw(CommandListHandle cmd, uint32_t vertexCount, uint32_t instanceCount = 1, uint32_t firstVertex = 0, uint32_t firstInstance = 0) = 0;
		virtual void cmdDrawIndexed(CommandListHandle cmd, uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0, int32_t  vertexOffset = 0, uint32_t firstInstance = 0) = 0;
		virtual void cmdDrawIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0, uint32_t drawCount = 1, uint32_t stride = 16) = 0;
		virtual void cmdDrawIndexedIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0, uint32_t drawCount = 1, uint32_t stride = 20) = 0;
		// Draws min(uint32 at countOffset in countBuffer, maxDrawCount) records, so a compute pass decides
		// how many draws there are without a readback.
		virtual void cmdDrawIndexedIndirectCount(CommandListHandle cmd, BufferHandle buffer, size_t offset, BufferHandle countBuffer, size_t countOffset, uint32_t maxDrawCount, uint32_t stride = 20) = 0;
		virtual void cmdDispatch(CommandListHandle cmd, uint32_t groupCountX, uint32_t groupCountY = 1, uint32_t groupCountZ = 1) = 0;
		// A dispatch of as many workgroups as the three uint32 at `offset` in `buffer` say along x, y and z, written there by
		// the GPU (BufferUsage::Indirect, a barrier from their writer to IndirectCommandRead between): what an earlier pass
		// found, without a readback. None along any axis dispatches nothing. Its shader does not read gl_NumWorkGroups,
		// which the Direct3D backends hand only to a dispatch whose counts the CPU gives: such a shader's dispatch is dropped
		// there, with an error.
		virtual void cmdDispatchIndirect(CommandListHandle cmd, BufferHandle buffer, size_t offset = 0) = 0;

		// One framebuffer's attachments into another's, outside a render pass, by one rule on every backend:
		// - Color: each colour attachment of src into the one at its index in dst, as many as both have. Depth or Stencil:
		//   the depth attachment into dst's, its stencil with it where it is copied as it is. Each at the level and layer its
		//   framebuffer names (all layers: the first; a volume: the slice at that depth), over the framebuffers' sizes.
		// - Copied as it is where the size, format and samples are the same; a multisampled colour resolved into a
		//   single-sampled one of its size and format; otherwise scaled by `filter` from a single-sampled 2D texture of
		//   neither an integer nor a block compressed format, a depth only into its own format and always by Nearest
		//   (blitKind). Anything else is refused with an error.
		// - dst null: src's first colour attachment becomes what present() puts on the window. A framebuffer handle that is
		//   not live, src or dst, refuses the blit with an error; so does a render pass begun with one, or with none: the
		//   window is never a render pass's target.
		virtual void cmdBlit(CommandListHandle cmd, FramebufferHandle src, FramebufferHandle dst, BlitMask mask = BlitMask::Color, BlitFilter filter = BlitFilter::Nearest) = 0;
		// Scissor is top-left ImGui/display origin. Both backends flip Y: the RT stores
		// OpenGL-convention +Y-up (Vulkan present blit / readback then un-flips).
		virtual void cmdSetScissor(CommandListHandle cmd, int32_t x, int32_t y, uint32_t width, uint32_t height) {
			(void)cmd;
			(void)x;
			(void)y;
			(void)width;
			(void)height;
		}
		// For the bound pipeline made with depthBias: its depth pushed off by `constant` of the depth's least steps and
		// `slope` times the triangle's own steepest change of depth across a pixel, the whole held to `clamp` (depth, 0
		// none).
		virtual void cmdSetDepthBias(CommandListHandle cmd, float constant, float slope, float clamp) {
			(void)cmd;
			(void)constant;
			(void)slope;
			(void)clamp;
		}
		virtual void cmdPipelineBarrier(CommandListHandle cmd, const PipelineBarrier& barrier) = 0;
		// Writes the data at the call, not when the list runs: every draw in the list reads the new
		// contents, including draws recorded before this call. Write a frame's data before the draws that
		// read it, and never reuse one buffer region for two different draws in the same list.
		virtual void cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, size_t offset, size_t size, const void* data) = 0;
		// Copies between two buffers at this point in the list, so the destination takes the source as it
		// stands here rather than after whatever the rest of the frame writes into it.
		virtual void cmdCopyBuffer(CommandListHandle cmd, BufferHandle src, BufferHandle dst, size_t srcOffset, size_t dstOffset, size_t size) = 0;
		// Many regions of one buffer copied into another at this point in the list, as cmdCopyBuffer would each in their
		// order: `count` of them, each `size` bytes from `srcOffset` to `dstOffset`, none writing what another reads. One
		// command where the backend has one (Vulkan's takes them all), a copy each where it has not: a buffer laid again
		// is thousands of pieces, each its own copy cost the device's thread a microsecond.
		struct BufferCopy {
			size_t srcOffset = 0;
			size_t dstOffset = 0;
			size_t size = 0;
		};
		virtual void cmdCopyBufferRegions(CommandListHandle cmd, BufferHandle src, BufferHandle dst, const BufferCopy* regions, size_t count);
		// `count` parts of one texture copied into another at this point in the list, outside a render pass, by the rule
		// every backend keeps (textureCopyFits; a part it refuses is left out): after what the list wrote the source by
		// before (a dispatch, a pass), before what reads the destination after, with no barrier of the caller's.
		virtual void cmdCopyTexture(CommandListHandle cmd, TextureHandle src, TextureHandle dst, const TextureCopy* copies, size_t count) = 0;

		// One list per call. Submit a list before beginning the next one: Vulkan records every list of a
		// frame into the same command buffer, so a second open list overwrites the first.
		virtual void submit(CommandListHandle list) = 0;
		virtual void present() = 0;
		// The GPU's time for the latest frame it finished, by one rule on every backend: from the start of the frame's first
		// list to the end of its last, present() closing a frame -- what the GPU took, the waits between lists among it.
		// Read as the GPU gets past a frame, never waited for, so a frame or a few behind; 0 before the first.
		virtual double lastGpuMs() const { return 0.0; }
		// Whether lastGpuMs and gpuSpans measure anything: false where the device has no timestamps (or the backend none),
		// lastGpuMs then 0 for good rather than a frame that cost nothing.
		virtual bool timesGpu() const { return false; }
		// GPU timestamps through a frame, each the end of a span of its work and the start of the next. A mark names the
		// span it ends: a render pass when `endsPass`, nullptr the rest of a pass between what is named; the frame's first
		// mark ends nothing. While gpuShaderMarks is on, a backend also marks each change of pipeline, the span before it
		// named by the pipeline drawn with (pipelineLabel: "animal.vs | g_buffer_animal.fs"). Labels must outlive the
		// program. gpuSpans() has the spans of the latest frame the GPU finished, in order, none where the backend has no
		// timestamps. A forked list's marks (cmdFork) begin with the list and come after the frame's own, `beside` them:
		// time the drawing went on in, none of the frame's. Main thread, as the frame is recorded.
		struct GpuSpan {
			const char* label = nullptr;
			bool endsPass = false;
			double ms = 0.0;
			bool beside = false;
		};
		static constexpr uint32_t kMaxGpuMarks = 512;
		virtual void cmdGpuMark(CommandListHandle cmd, const char* label, bool endsPass);
		// A copy: the device that took them may be another by the time it is read (RhiSwitch).
		virtual std::vector<GpuSpan> gpuSpans() const { return mGpuSpans; }
		// Marks by pipeline cost the GPU a timestamp at each change of one and OpenGL the CPU a read of each; off, a frame
		// has a mark a pass.
		virtual void setGpuShaderMarks(bool on) { m_gpuShaderMarks.store(on, std::memory_order_relaxed); }
		virtual bool gpuShaderMarks() const { return m_gpuShaderMarks.load(std::memory_order_relaxed); }
		// A named stretch of a command list, for a frame capture or a GPU profiler (RenderDoc, Nsight) to tell its work
		// by; each begun ends in the same list. Nothing where the backend has no such names.
		virtual void cmdBeginRegion(CommandListHandle, const char* /*name*/) {}
		virtual void cmdEndRegion(CommandListHandle) {}
		// The GPU this backend picked, as the driver names it. Empty before the device exists.
		virtual const char* deviceName() const = 0;
		// How many pixels each way a texel of a pass's rate image covers (RenderPassDesc::shadingRate); 0 where the device
		// shades every pixel alone, and rate images are then neither made nor read.
		virtual uint32_t shadingRateTexel() const { return 0; }
		// The device's own temporal upscaler where the build has one and the device takes it -- DLSS through NGX on an NVIDIA
		// card under Vulkan (SFE_DLSS_SDK) -- by its name; nullptr where there is none. cmdUpscale records it outside a render
		// pass, the picture at the render's size drawn up into `desc.output` (rhi/Upscale.h); false, nothing recorded.
		virtual const char* upscaler() const { return nullptr; }
		// It holds a good deal of memory, so it is there only while it is used: useUpscaler(true) starts it beside the frames,
		// which takes seconds (nothing where it is started already: asked every frame it is wanted), upscalerReady once it
		// has -- never, and upscaler() names none from then on, where the device turns out not to take it. useUpscaler(false)
		// lets go of it once the frames recorded with it have finished. The device's thread.
		virtual void useUpscaler(bool on) { (void)on; }
		virtual bool upscalerReady() const { return false; }
		virtual bool cmdUpscale(CommandListHandle cmd, const UpscaleDesc& desc) { (void)cmd; (void)desc; return false; }
		// Exact readback of one texture's level 0 -- full resolution, no rescale, converted to RGBA8 by one rule on every
		// backend, so two backends' dumps compare pixel for pixel (texelToRgba8, RhiReadback.h): a normalised format as
		// it is kept (sRGB not made linear, signed held to 0..1), a float one through floatToUnorm8, an integer one each
		// channel's value held to 0..255, depth 16 bits across R and G. Missing channels read G = B = 0, A = 255. Rows in
		// the order `rows` asks (ReadbackRows). `layer` picks the slice of an array texture (shadow cascades), a cube's face
		// or a volume's depth (Tex3D); ignored for plain 2D. A slice past the last, a multisampled or a
		// block compressed texture is refused. The device's thread.
		bool readbackTexture(TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer = 0,
			ReadbackRows rows = ReadbackRows::Image);
		// The texture present() blits to the screen.
		virtual TextureHandle presentSourceTexture() const = 0;

		// Writes one mip level and nothing else: it never builds the rest of the chain, so a caller that wants
		// the same pixels on every backend uploads every level itself.
		// `layer` picks the layer of a texture array; other textures have only 0.
		virtual void updateTexture(TextureHandle tex, uint32_t x, uint32_t y, uint32_t w, uint32_t h, TextureFormat fmt, const void* data, uint32_t mip = 0, uint32_t layer = 0) = 0;
		virtual void updateCubeFace(TextureHandle tex, uint32_t face, uint32_t mip, const void* data) = 0;
		virtual void updateCubeMip(TextureHandle tex, uint32_t mip, const void* packed6Faces, size_t faceBytes);
		virtual uint64_t getNativeTextureId(TextureHandle tex) const = 0;

		// helpers
		template<typename T>
		void cmdPushConstants(CommandListHandle cmd, PipelineHandle pipeline, const T& data, ShaderStage stages = ShaderStage::Vertex | ShaderStage::Fragment) {
			static_assert(std::is_trivially_copyable_v<T>);
			cmdPushConstants(cmd, pipeline, stages, static_cast<const void*>(&data), static_cast<uint32_t>(sizeof(T)));
		}

		template<typename T>
		void updateBuffer(BufferHandle handle, const T& data, size_t offset = 0) {
			static_assert(std::is_trivially_copyable_v<T>);
			updateBuffer(handle, offset, sizeof(T), static_cast<const void*>(&data));
		}

		template<typename T>
		void cmdUpdateBuffer(CommandListHandle cmd, BufferHandle handle, const T& data, size_t offset = 0) {
			static_assert(std::is_trivially_copyable_v<T>);
			cmdUpdateBuffer(cmd, handle, offset, sizeof(T), static_cast<const void*>(&data));
		}
	protected:
		// A backend's readback, as readbackTexture says, its rows as the texture holds them (row 0 first).
		virtual bool readTexture(TextureHandle tex, std::vector<uint8_t>& rgba, int& width, int& height, uint32_t layer) = 0;

		// The front a device sits behind as it moves to another backend (RhiSwitch) reaches its host and thread.
		friend class RhiSwitch;
		RhiSurface hostSurface() const { return m_host ? m_host->surface() : RhiSurface{}; }
		bool hostPresentsToScreen() const { return m_host && m_host->presentToScreen(); }
		// A backend's own mark: a timestamp, its label kept with it until the frame's times are read (cmdGpuMark).
		virtual void writeGpuMark(CommandListHandle, const char* /*label*/, bool /*endsPass*/) {}
		// A backend calls it as a pipeline is bound, with the pipeline's label.
		void pipelineBound(CommandListHandle cmd, const char* label);
		// What a pipeline is called in the GPU's spans: its shaders' names without their folders, kept for good.
		static const char* pipelineLabel(std::string_view first, std::string_view second = {});
		// What a backend keeps of a mark until the frame's timestamps are read back.
		struct GpuMarkLabel {
			const char* label = nullptr;
			bool endsPass = false;
		};
		// Past this many a frame no more marks by pipeline, so the passes' own marks still fit.
		static constexpr uint32_t kGpuShaderMarks = kMaxGpuMarks - 64;
		// The marks a frame's forked lists have between them, the one each begins with among them.
		static constexpr uint32_t kMaxBesideMarks = 64;
		// The spans of a frame the GPU finished, from its marks' labels and their times in ms; then those of its forked
		// lists, added to them, a mark with no label the start of a list.
		void publishGpuSpans(const GpuMarkLabel* labels, const double* atMs, uint32_t count);
		void publishBesideSpans(const GpuMarkLabel* labels, const double* atMs, uint32_t count);
		// SFE_GPU_SERIAL set: each pass waits for the one before it to end, so its span is its own work alone.
		static bool gpuSerial();
		// SFE_NO_COMPUTE_QUEUE: every backend works on the drawing's queue alone (worksBeside false).
		static bool computeQueueRefused();
		// Backends call these where a texture or buffer is created and where it is finally released. A texture's with the
		// description it keeps: created, its debugName is pointed at the RHI's own copy of the text, which lasts for good.
		void trackTextureMemory(TextureDesc& desc, bool created);
		// A buffer's the same way, `onDevice` false where it lies in the computer's own memory: told alike both times.
		void trackBufferMemory(BufferDesc& desc, bool created, bool onDevice = true);

	private:
		enum class MemoryKind : uint8_t { Targets, Depth, Textures, Meshes, Buffers, Host, Count };
		void track(const MemoryKind kind, const int64_t bytes, const bool created) {
			m_memory[static_cast<size_t>(kind)].fetch_add(created ? bytes : -bytes, std::memory_order_relaxed);
		}
		std::atomic<int64_t> m_memory[static_cast<size_t>(MemoryKind::Count)]{};
		// textureGroups', by the kept name's text and the role.
		struct Tally {
			uint32_t count = 0;
			uint64_t bytes = 0;
			const char* kept = nullptr; // the last one's
			bool unsaid = false;        // one of them said nothing
		};
		mutable std::mutex m_groupsMutex;
		std::map<std::pair<const char*, TextureRole>, Tally> m_textureGroups;
		std::map<std::pair<const char*, BufferRole>, Tally> m_bufferGroups; // bufferGroups'

	private:
		RhiHost* m_host = nullptr;
		std::atomic<std::thread::id> m_deviceThread{};
		std::vector<GpuSpan> mGpuSpans;
		// Marks by pipeline (setGpuShaderMarks).
		std::atomic<bool> m_gpuShaderMarks{ false };
		const char* mMarkedShader = nullptr; // the pipeline drawn with since the last mark, marked by pipeline
		CommandListHandle mMarkedList{};     // the list the marks go in: pipelines bound in others are not marked

	};
}

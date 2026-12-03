#pragma once
#ifdef _WIN32

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include <dxgiformat.h>

#include "rhi/RenderHardwareInterface.h"
#include "rhi/RhiReadback.h"

// What the Direct3D 11 and 12 backends share: their handle pools, the formats as DXGI has them, and the texels each
// format is uploaded and read back as. Direct3D's own enums for blending, comparing and addressing have the same
// numbers in 11 and 12, so each backend casts what these return to its own.
namespace SFE::Render::D3DCommon {
	// Handle pools as the other backends keep them: a slot in the low bits and its generation in the high bits, a slot
	// whose generation has run out never handed out again. T has `generation` and `live`.
	template <typename T>
	uint32_t store(std::vector<T>& pool, std::vector<uint32_t>& freeList, T value) {
		if (!freeList.empty()) {
			const uint32_t slot = freeList.back();
			freeList.pop_back();
			value.generation = pool[slot].generation;
			value.live = true;
			pool[slot] = std::move(value);
			return slot | (pool[slot].generation << kHandleSlotBits);
		}
		if (pool.size() >= kHandleSlotMask) {
			return UINT32_MAX;
		}
		value.generation = 0;
		value.live = true;
		pool.push_back(std::move(value));
		return static_cast<uint32_t>(pool.size() - 1);
	}

	template <typename T>
	T* live(std::vector<T>& pool, const uint32_t id) {
		const uint32_t slot = handleSlot(id);
		if (id == UINT32_MAX || slot >= pool.size() || !pool[slot].live || pool[slot].generation != handleGeneration(id)) {
			return nullptr;
		}
		return &pool[slot];
	}

	template <typename T>
	const T* live(const std::vector<T>& pool, const uint32_t id) {
		const uint32_t slot = handleSlot(id);
		if (id == UINT32_MAX || slot >= pool.size() || !pool[slot].live || pool[slot].generation != handleGeneration(id)) {
			return nullptr;
		}
		return &pool[slot];
	}

	template <typename T>
	bool recycle(std::vector<T>& pool, std::vector<uint32_t>& freeList, const uint32_t id) {
		if (!live(pool, id)) {
			return false;
		}
		const uint32_t slot = handleSlot(id);
		const uint32_t generation = pool[slot].generation;
		pool[slot] = T{};
		pool[slot].generation = generation + 1;
		pool[slot].live = false;
		if (generation + 1 < kHandleGenerationMask) {
			freeList.push_back(slot);
		}
		return true;
	}

	// How a format's texels are handed to the RHI and how Direct3D keeps them. DXGI has no three-channel formats but
	// 32-bit float and int ones that cannot be rendered to; those are kept as four, the fourth one (alpha 1) added as
	// they are uploaded.
	struct FormatInfo {
		DXGI_FORMAT resource = DXGI_FORMAT_UNKNOWN; // the texture's own: typeless for depth, so it can also be sampled
		DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;     // sampled, written by compute, rendered to (colour)
		DXGI_FORMAT depthView = DXGI_FORMAT_UNKNOWN;// rendered to (depth)
		uint32_t channelBytes = 1;                  // of one channel as given
		uint32_t givenChannels = 4;                 // as given: 3 for the RGB formats kept as RGBA
		uint32_t keptChannels = 4;
		uint64_t one = 0;                           // the alpha added to a three-channel texel, in its channel's bits
		bool depth = false;
		bool stencil = false;
		bool integer = false;
		bool known = true;                          // false: Direct3D has none, made RGBA8 and named aloud
	};

	inline FormatInfo formatInfo(const TextureFormat format) {
		FormatInfo f;
		const auto colour = [&](DXGI_FORMAT dxgi, uint32_t channelBytes, uint32_t channels) {
			f.resource = dxgi;
			f.view = dxgi;
			f.channelBytes = channelBytes;
			f.givenChannels = channels;
			f.keptChannels = channels;
		};
		const auto rgb = [&](DXGI_FORMAT dxgi, uint32_t channelBytes, uint64_t one) {
			colour(dxgi, channelBytes, 4);
			f.givenChannels = 3;
			f.one = one;
		};
		const auto depth = [&](DXGI_FORMAT resource, DXGI_FORMAT view, DXGI_FORMAT dsv, bool stencil) {
			f.resource = resource;
			f.view = view;
			f.depthView = dsv;
			f.depth = true;
			f.stencil = stencil;
			f.channelBytes = 4;
			f.givenChannels = 1;
			f.keptChannels = 1;
		};
		switch (format) {
		case TextureFormat::R8: colour(DXGI_FORMAT_R8_UNORM, 1, 1); break;
		case TextureFormat::R8_SNORM: colour(DXGI_FORMAT_R8_SNORM, 1, 1); break;
		case TextureFormat::R16: colour(DXGI_FORMAT_R16_UNORM, 2, 1); break;
		case TextureFormat::R16_SNORM: colour(DXGI_FORMAT_R16_SNORM, 2, 1); break;
		case TextureFormat::RG8: colour(DXGI_FORMAT_R8G8_UNORM, 1, 2); break;
		case TextureFormat::RG8_SNORM: colour(DXGI_FORMAT_R8G8_SNORM, 1, 2); break;
		case TextureFormat::RG16: colour(DXGI_FORMAT_R16G16_UNORM, 2, 2); break;
		case TextureFormat::RG16_SNORM: colour(DXGI_FORMAT_R16G16_SNORM, 2, 2); break;
		case TextureFormat::RGB8: rgb(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 0xFF); break;
		case TextureFormat::RGB8_SNORM: rgb(DXGI_FORMAT_R8G8B8A8_SNORM, 1, 0x7F); break;
		case TextureFormat::RGB16_SNORM: rgb(DXGI_FORMAT_R16G16B16A16_SNORM, 2, 0x7FFF); break;
		case TextureFormat::RGBA8: colour(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4); break;
		case TextureFormat::RGBA8_SNORM: colour(DXGI_FORMAT_R8G8B8A8_SNORM, 1, 4); break;
		case TextureFormat::RGB10_A2: colour(DXGI_FORMAT_R10G10B10A2_UNORM, 4, 1); break;
		case TextureFormat::RGB10_A2UI: colour(DXGI_FORMAT_R10G10B10A2_UINT, 4, 1); f.integer = true; break;
		case TextureFormat::RGBA16: colour(DXGI_FORMAT_R16G16B16A16_UNORM, 2, 4); break;
		case TextureFormat::SRGB8: rgb(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, 0xFF); break;
		case TextureFormat::SRGB8_ALPHA8: colour(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 1, 4); break;
		case TextureFormat::R16F: colour(DXGI_FORMAT_R16_FLOAT, 2, 1); break;
		case TextureFormat::RG16F: colour(DXGI_FORMAT_R16G16_FLOAT, 2, 2); break;
		case TextureFormat::RGB16F: rgb(DXGI_FORMAT_R16G16B16A16_FLOAT, 2, 0x3C00); break;
		case TextureFormat::RGBA16F: colour(DXGI_FORMAT_R16G16B16A16_FLOAT, 2, 4); break;
		case TextureFormat::R32F: colour(DXGI_FORMAT_R32_FLOAT, 4, 1); break;
		case TextureFormat::RG32F: colour(DXGI_FORMAT_R32G32_FLOAT, 4, 2); break;
		case TextureFormat::RGB32F: rgb(DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 0x3F800000u); break;
		case TextureFormat::RGBA32F: colour(DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 4); break;
		case TextureFormat::R11F_G11F_B10F: colour(DXGI_FORMAT_R11G11B10_FLOAT, 4, 1); break;
		case TextureFormat::RGB9_E5: colour(DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4, 1); break;
		case TextureFormat::R8I: colour(DXGI_FORMAT_R8_SINT, 1, 1); f.integer = true; break;
		case TextureFormat::R8UI: colour(DXGI_FORMAT_R8_UINT, 1, 1); f.integer = true; break;
		case TextureFormat::R16I: colour(DXGI_FORMAT_R16_SINT, 2, 1); f.integer = true; break;
		case TextureFormat::R16UI: colour(DXGI_FORMAT_R16_UINT, 2, 1); f.integer = true; break;
		case TextureFormat::R32I: colour(DXGI_FORMAT_R32_SINT, 4, 1); f.integer = true; break;
		case TextureFormat::R32UI: colour(DXGI_FORMAT_R32_UINT, 4, 1); f.integer = true; break;
		case TextureFormat::RG8I: colour(DXGI_FORMAT_R8G8_SINT, 1, 2); f.integer = true; break;
		case TextureFormat::RG8UI: colour(DXGI_FORMAT_R8G8_UINT, 1, 2); f.integer = true; break;
		case TextureFormat::RG16I: colour(DXGI_FORMAT_R16G16_SINT, 2, 2); f.integer = true; break;
		case TextureFormat::RG16UI: colour(DXGI_FORMAT_R16G16_UINT, 2, 2); f.integer = true; break;
		case TextureFormat::RG32I: colour(DXGI_FORMAT_R32G32_SINT, 4, 2); f.integer = true; break;
		case TextureFormat::RG32UI: colour(DXGI_FORMAT_R32G32_UINT, 4, 2); f.integer = true; break;
		case TextureFormat::RGB8I: rgb(DXGI_FORMAT_R8G8B8A8_SINT, 1, 1); f.integer = true; break;
		case TextureFormat::RGB8UI: rgb(DXGI_FORMAT_R8G8B8A8_UINT, 1, 1); f.integer = true; break;
		case TextureFormat::RGB16I: rgb(DXGI_FORMAT_R16G16B16A16_SINT, 2, 1); f.integer = true; break;
		case TextureFormat::RGB16UI: rgb(DXGI_FORMAT_R16G16B16A16_UINT, 2, 1); f.integer = true; break;
		case TextureFormat::RGB32I: rgb(DXGI_FORMAT_R32G32B32A32_SINT, 4, 1); f.integer = true; break;
		case TextureFormat::RGB32UI: rgb(DXGI_FORMAT_R32G32B32A32_UINT, 4, 1); f.integer = true; break;
		case TextureFormat::RGBA8I: colour(DXGI_FORMAT_R8G8B8A8_SINT, 1, 4); f.integer = true; break;
		case TextureFormat::RGBA8UI: colour(DXGI_FORMAT_R8G8B8A8_UINT, 1, 4); f.integer = true; break;
		case TextureFormat::RGBA16I: colour(DXGI_FORMAT_R16G16B16A16_SINT, 2, 4); f.integer = true; break;
		case TextureFormat::RGBA16UI: colour(DXGI_FORMAT_R16G16B16A16_UINT, 2, 4); f.integer = true; break;
		case TextureFormat::RGBA32I: colour(DXGI_FORMAT_R32G32B32A32_SINT, 4, 4); f.integer = true; break;
		case TextureFormat::RGBA32UI: colour(DXGI_FORMAT_R32G32B32A32_UINT, 4, 4); f.integer = true; break;
		// The 24- and 32-bit depths are a 32-bit float, as on Vulkan.
		case TextureFormat::DEPTH_COMPONENT16: depth(DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_D16_UNORM, false); f.channelBytes = 2; break;
		case TextureFormat::DEPTH_COMPONENT24:
		case TextureFormat::DEPTH_COMPONENT32:
		case TextureFormat::DEPTH_COMPONENT32F: depth(DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_D32_FLOAT, false); break;
		case TextureFormat::DEPTH24_STENCIL8: depth(DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, true); break;
		case TextureFormat::DEPTH32F_STENCIL8: depth(DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, true); f.channelBytes = 8; break;
		case TextureFormat::BC4_UNORM: colour(DXGI_FORMAT_BC4_UNORM, 1, 1); break;
		case TextureFormat::BC7_UNORM: colour(DXGI_FORMAT_BC7_UNORM, 1, 4); break;
		default:
			// R3_G3_B2, RGB4, RGB5, RGB10, RGB12, RGBA2, RGBA4, RGB5_A1, RGBA12: none in DXGI with these channels.
			colour(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4);
			f.known = false;
			break;
		}
		return f;
	}

	// Bytes of one texel as stored.
	inline uint32_t keptTexelBytes(const FormatInfo& f) {
		return f.channelBytes * f.keptChannels;
	}
	inline uint32_t givenTexelBytes(const FormatInfo& f) {
		return f.channelBytes * f.givenChannels;
	}

	// Rows of a w x h image as stored, from the texels as given: the same bytes, or three channels made four.
	// `rowPitch` the destination's bytes a row; a block compressed format is copied a row of blocks at a time.
	inline void copyTexels(const FormatInfo& f, const TextureFormat format, const void* src, uint8_t* dst, const uint32_t w, const uint32_t h,
		const size_t rowPitch)
	{
		if (isBlockCompressed(format)) {
			const size_t blockRow = static_cast<size_t>((w + 3u) / 4u) * (format == TextureFormat::BC4_UNORM ? 8u : 16u);
			const uint32_t rows = (h + 3u) / 4u;
			for (uint32_t y = 0; y < rows; ++y) {
				std::memcpy(dst + y * rowPitch, static_cast<const uint8_t*>(src) + y * blockRow, blockRow);
			}
			return;
		}
		const size_t givenRow = static_cast<size_t>(w) * givenTexelBytes(f);
		if (f.givenChannels == f.keptChannels) {
			for (uint32_t y = 0; y < h; ++y) {
				std::memcpy(dst + y * rowPitch, static_cast<const uint8_t*>(src) + y * givenRow, givenRow);
			}
			return;
		}
		const uint32_t c = f.channelBytes;
		for (uint32_t y = 0; y < h; ++y) {
			const uint8_t* in = static_cast<const uint8_t*>(src) + y * givenRow;
			uint8_t* out = dst + y * rowPitch;
			for (uint32_t x = 0; x < w; ++x) {
				std::memcpy(out, in, 3u * c);
				std::memcpy(out + 3u * c, &f.one, c);
				in += 3u * c;
				out += 4u * c;
			}
		}
	}

	// A grey texture's texels (TextureSwizzle::Grey) where a view cannot swizzle (Direct3D 11): red into red, green and
	// blue, alpha one. R8 and BC4 only, the formats loaded as grey; BC4 is decoded.
	inline void decodeBc4Block(const uint8_t* block, uint8_t out[16]) {
		const uint8_t r0 = block[0];
		const uint8_t r1 = block[1];
		uint8_t palette[8];
		palette[0] = r0;
		palette[1] = r1;
		if (r0 > r1) {
			for (int i = 1; i < 7; ++i) {
				palette[i + 1] = static_cast<uint8_t>(((7 - i) * r0 + i * r1 + 3) / 7);
			}
		}
		else {
			for (int i = 1; i < 5; ++i) {
				palette[i + 1] = static_cast<uint8_t>(((5 - i) * r0 + i * r1 + 2) / 5);
			}
			palette[6] = 0;
			palette[7] = 255;
		}
		uint64_t bits = 0;
		for (int i = 0; i < 6; ++i) {
			bits |= static_cast<uint64_t>(block[2 + i]) << (8 * i);
		}
		for (int i = 0; i < 16; ++i) {
			out[i] = palette[(bits >> (3 * i)) & 7u];
		}
	}

	inline void greyToRgba8(const TextureFormat format, const void* src, uint8_t* dst, const uint32_t w, const uint32_t h, const size_t rowPitch) {
		if (format == TextureFormat::BC4_UNORM) {
			const uint32_t bw = (w + 3u) / 4u;
			const uint32_t bh = (h + 3u) / 4u;
			const auto* blocks = static_cast<const uint8_t*>(src);
			for (uint32_t by = 0; by < bh; ++by) {
				for (uint32_t bx = 0; bx < bw; ++bx) {
					uint8_t texels[16];
					decodeBc4Block(blocks + (static_cast<size_t>(by) * bw + bx) * 8u, texels);
					for (uint32_t ty = 0; ty < 4; ++ty) {
						const uint32_t y = by * 4u + ty;
						if (y >= h) {
							break;
						}
						for (uint32_t tx = 0; tx < 4; ++tx) {
							const uint32_t x = bx * 4u + tx;
							if (x >= w) {
								break;
							}
							uint8_t* out = dst + y * rowPitch + x * 4u;
							const uint8_t v = texels[ty * 4u + tx];
							out[0] = v;
							out[1] = v;
							out[2] = v;
							out[3] = 255;
						}
					}
				}
			}
			return;
		}
		const auto* in = static_cast<const uint8_t*>(src);
		for (uint32_t y = 0; y < h; ++y) {
			for (uint32_t x = 0; x < w; ++x) {
				uint8_t* out = dst + y * rowPitch + x * 4u;
				const uint8_t v = in[static_cast<size_t>(y) * w + x];
				out[0] = v;
				out[1] = v;
				out[2] = v;
				out[3] = 255;
			}
		}
	}

	inline float unpackFloat11(const uint32_t bits, const int mantissaBits) {
		const uint32_t exponent = (bits >> mantissaBits) & 0x1Fu;
		const uint32_t mantissa = bits & ((1u << mantissaBits) - 1u);
		if (exponent == 0) {
			return std::ldexp(static_cast<float>(mantissa), -14 - mantissaBits);
		}
		if (exponent == 31) {
			return mantissa ? NAN : INFINITY;
		}
		return std::ldexp(1.f + static_cast<float>(mantissa) / static_cast<float>(1u << mantissaBits), static_cast<int>(exponent) - 15);
	}

	inline uint8_t unorm8(const float v) {
		return static_cast<uint8_t>(std::clamp(v, 0.f, 1.f) * 255.f + 0.5f);
	}

	// One texel of a mapped readback as RGBA8, by the rule every backend reads back by: depth as 16 bits over red and
	// green (red the high byte) and a grey in blue; float formats through floatToUnorm8, missing channels 0, 0, 1; the rest
	// as their values, normalized, would be blitted into RGBA8.
	inline void texelToRgba8(const TextureFormat format, const FormatInfo& f, const uint8_t* texel, uint8_t out[4]) {
		if (f.depth) {
			float d = 0.f;
			if (format == TextureFormat::DEPTH_COMPONENT16) {
				uint16_t v;
				std::memcpy(&v, texel, 2);
				d = v / 65535.f;
			}
			else if (format == TextureFormat::DEPTH24_STENCIL8) {
				uint32_t v;
				std::memcpy(&v, texel, 4);
				d = (v & 0xFFFFFFu) / 16777215.f;
			}
			else {
				std::memcpy(&d, texel, 4);
			}
			const auto q = static_cast<uint32_t>(std::clamp(d, 0.f, 1.f) * 65535.f + 0.5f);
			out[0] = static_cast<uint8_t>(q >> 8);
			out[1] = static_cast<uint8_t>(q & 0xFF);
			out[2] = static_cast<uint8_t>(q >> 8);
			out[3] = 255;
			return;
		}
		float v[4] = { 0.f, 0.f, 0.f, 1.f };
		const uint32_t channels = f.keptChannels;
		bool asFloat = false;
		switch (f.view) {
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			for (uint32_t c = 0; c < channels; ++c) {
				uint16_t h;
				std::memcpy(&h, texel + c * 2, 2);
				v[c] = halfToFloat(h);
			}
			asFloat = true;
			break;
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
			for (uint32_t c = 0; c < channels; ++c) {
				std::memcpy(&v[c], texel + c * 4, 4);
			}
			asFloat = true;
			break;
		case DXGI_FORMAT_R11G11B10_FLOAT: {
			uint32_t bits;
			std::memcpy(&bits, texel, 4);
			v[0] = unpackFloat11(bits & 0x7FFu, 6);
			v[1] = unpackFloat11((bits >> 11) & 0x7FFu, 6);
			v[2] = unpackFloat11((bits >> 22) & 0x3FFu, 5);
			break;
		}
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UINT: {
			uint32_t bits;
			std::memcpy(&bits, texel, 4);
			v[0] = (bits & 0x3FFu) / 1023.f;
			v[1] = ((bits >> 10) & 0x3FFu) / 1023.f;
			v[2] = ((bits >> 20) & 0x3FFu) / 1023.f;
			v[3] = ((bits >> 30) & 0x3u) / 3.f;
			break;
		}
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
			for (uint32_t c = 0; c < channels; ++c) {
				uint16_t h;
				std::memcpy(&h, texel + c * 2, 2);
				v[c] = h / 65535.f;
			}
			break;
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8B8A8_UINT:
			out[0] = 0;
			out[1] = 0;
			out[2] = 0;
			out[3] = 255;
			for (uint32_t c = 0; c < channels; ++c) {
				out[c] = texel[c];
			}
			return;
		case DXGI_FORMAT_B8G8R8A8_UNORM:
			out[0] = texel[2];
			out[1] = texel[1];
			out[2] = texel[0];
			out[3] = texel[3];
			return;
		default:
			// Signed, integer and the rest: their low byte, as nothing reads them back to compare.
			for (uint32_t c = 0; c < channels && c < 4; ++c) {
				out[c] = texel[c * f.channelBytes];
			}
			for (uint32_t c = channels; c < 4; ++c) {
				out[c] = c == 3 ? 255 : 0;
			}
			return;
		}
		for (int c = 0; c < 4; ++c) {
			out[c] = asFloat ? floatToUnorm8(v[c]) : unorm8(v[c]);
		}
	}

	// A vertex attribute's format, the same in 11 and 12 (every VertexFormat, as Vulkan's and OpenGL's take them).
	inline DXGI_FORMAT vertexFormat(const VertexFormat format) {
		switch (format) {
		case VertexFormat::Float: return DXGI_FORMAT_R32_FLOAT;
		case VertexFormat::Float2: return DXGI_FORMAT_R32G32_FLOAT;
		case VertexFormat::Float3: return DXGI_FORMAT_R32G32B32_FLOAT;
		case VertexFormat::Float4: return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case VertexFormat::Int: return DXGI_FORMAT_R32_SINT;
		case VertexFormat::Int2: return DXGI_FORMAT_R32G32_SINT;
		case VertexFormat::Int3: return DXGI_FORMAT_R32G32B32_SINT;
		case VertexFormat::Int4: return DXGI_FORMAT_R32G32B32A32_SINT;
		case VertexFormat::UInt: return DXGI_FORMAT_R32_UINT;
		case VertexFormat::UInt2: return DXGI_FORMAT_R32G32_UINT;
		case VertexFormat::UInt3: return DXGI_FORMAT_R32G32B32_UINT;
		case VertexFormat::UInt4: return DXGI_FORMAT_R32G32B32A32_UINT;
		case VertexFormat::Short4Norm: return DXGI_FORMAT_R16G16B16A16_SNORM;
		case VertexFormat::UShort4Norm: return DXGI_FORMAT_R16G16B16A16_UNORM;
		case VertexFormat::Short4: return DXGI_FORMAT_R16G16B16A16_SINT;
		}
		return DXGI_FORMAT_R32G32B32A32_FLOAT;
	}

	// Direct3D's numbers for these, the same in 11 and 12.
	inline int blendFactor(const BlendFactor factor) {
		switch (factor) {
		case BlendFactor::One: return 2;              // D3D1x_BLEND_ONE
		case BlendFactor::Zero: return 1;             // ZERO
		case BlendFactor::SrcAlpha: return 5;         // SRC_ALPHA
		case BlendFactor::OneMinusSrcAlpha: return 6; // INV_SRC_ALPHA
		}
		return 2;
	}
	inline int compareFunc(const CompareOp op) {
		switch (op) {
		case CompareOp::Never: return 1;
		case CompareOp::Less: return 2;
		case CompareOp::Equal: return 3;
		case CompareOp::LessEqual: return 4;
		case CompareOp::Greater: return 5;
		case CompareOp::NotEqual: return 6;
		case CompareOp::GreaterEqual: return 7;
		case CompareOp::Always:
		case CompareOp::None:
		default: return 8;
		}
	}
	inline int stencilOp(const StencilOp op) {
		switch (op) {
		case StencilOp::Keep: return 1;
		case StencilOp::Zero: return 2;
		case StencilOp::Replace: return 3;
		}
		return 1;
	}
	inline int addressMode(const AddressMode mode) {
		switch (mode) {
		case AddressMode::Repeat: return 1;            // WRAP
		case AddressMode::MirrorRepeat: return 2;      // MIRROR
		case AddressMode::ClampToEdge: return 3;       // CLAMP
		case AddressMode::ClampToBorder: return 4;     // BORDER
		case AddressMode::MirrorClampToEdge: return 5; // MIRROR_ONCE
		}
		return 3;
	}
	// D3D1x_FILTER from min, mag and mip linear bits (D3D1x_ENCODE_BASIC_FILTER), compare and anisotropy.
	inline int filter(const SamplerDesc& desc, const bool anisotropic) {
		const bool compare = desc.compareOp != CompareOp::None;
		if (anisotropic) {
			return compare ? 0xD5 : 0x55;
		}
		const int min = desc.minFilter == FilterMode::Nearest ? 0 : 1;
		const int mag = desc.magFilter == FilterMode::Nearest ? 0 : 1;
		const int mip = desc.minFilter == FilterMode::LinearMipmapLinear ? 1 : 0;
		return (min << 4) | (mag << 2) | mip | (compare ? 0x80 : 0);
	}

	// HLSL registers kept apart from every set's: the push constants and, below shader model 6.8, the draw's base vertex
	// and instance.
	inline constexpr uint32_t kReservedSpace = 999;
}
#endif

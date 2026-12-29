#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// IEEE 754 binary16 to float, exactly: every half is representable as a float.
	inline float halfToFloat(const uint16_t half) {
		const int sign = (half >> 15) & 1;
		const int exponent = (half >> 10) & 0x1F;
		const int mantissa = half & 0x3FF;
		float value = 0.f;
		if (exponent == 0) {
			value = std::ldexp(static_cast<float>(mantissa), -24);
		}
		else if (exponent == 31) {
			value = mantissa == 0 ? INFINITY : NAN;
		}
		else {
			value = std::ldexp(static_cast<float>(mantissa + 1024), exponent - 25);
		}
		return sign ? -value : value;
	}

	// A float readback converted to RGBA8 on the CPU, one rule for every backend. Letting the driver do it --
	// glReadPixels into bytes on OpenGL, a blit into an RGBA8 image on Vulkan -- rounded some values to
	// neighbouring bytes differently, so identical float targets dumped as different images.
	inline uint8_t floatToUnorm8(const float value) {
		if (!(value > 0.f)) {
			return 0; // negative, zero and NaN
		}
		return static_cast<uint8_t>(std::min(value, 1.f) * 255.f + 0.5f);
	}

	// A depth readback, one rule for every backend: the depth held to 0..1 in 16 bits across R (high byte) and G, B the
	// high byte again as a grey preview, A 255. 8 bits cannot tell a far cascade's depths apart: the whole scene sits in
	// the last fraction of the range.
	inline void depthToRgba8(const float depth, uint8_t out[4]) {
		const float d = depth > 0.f ? std::min(depth, 1.f) : 0.f;
		const auto q = static_cast<uint32_t>(d * 65535.f + 0.5f);
		out[0] = static_cast<uint8_t>(q >> 8);
		out[1] = static_cast<uint8_t>(q & 0xFF);
		out[2] = static_cast<uint8_t>(q >> 8);
		out[3] = 255;
	}

	// An integer format as its texels are stored: how many channels, the bytes of each, signed or not. channels 0: not
	// an integer format. RGB10_A2UI is the one packed (channelBytes 0).
	struct IntegerFormat {
		int channels = 0;
		int channelBytes = 0;
		bool isSigned = false;
	};
	inline IntegerFormat integerFormat(const TextureFormat format) {
		switch (format) {
		case TextureFormat::R8I: return { 1, 1, true };
		case TextureFormat::R8UI: return { 1, 1, false };
		case TextureFormat::R16I: return { 1, 2, true };
		case TextureFormat::R16UI: return { 1, 2, false };
		case TextureFormat::R32I: return { 1, 4, true };
		case TextureFormat::R32UI: return { 1, 4, false };
		case TextureFormat::RG8I: return { 2, 1, true };
		case TextureFormat::RG8UI: return { 2, 1, false };
		case TextureFormat::RG16I: return { 2, 2, true };
		case TextureFormat::RG16UI: return { 2, 2, false };
		case TextureFormat::RG32I: return { 2, 4, true };
		case TextureFormat::RG32UI: return { 2, 4, false };
		case TextureFormat::RGB8I: return { 3, 1, true };
		case TextureFormat::RGB8UI: return { 3, 1, false };
		case TextureFormat::RGB16I: return { 3, 2, true };
		case TextureFormat::RGB16UI: return { 3, 2, false };
		case TextureFormat::RGB32I: return { 3, 4, true };
		case TextureFormat::RGB32UI: return { 3, 4, false };
		case TextureFormat::RGBA8I: return { 4, 1, true };
		case TextureFormat::RGBA8UI: return { 4, 1, false };
		case TextureFormat::RGBA16I: return { 4, 2, true };
		case TextureFormat::RGBA16UI: return { 4, 2, false };
		case TextureFormat::RGBA32I: return { 4, 4, true };
		case TextureFormat::RGBA32UI: return { 4, 4, false };
		case TextureFormat::RGB10_A2UI: return { 4, 0, false };
		default: return {};
		}
	}

	// An integer readback, one rule for every backend: each channel's value held to 0..255 (a negative one reads 0, one
	// past 255 reads 255); the channels the format has not, G = B = 0, A = 255. `values` holds the format's channels.
	inline void integerToRgba8(const int64_t* values, const int channels, uint8_t out[4]) {
		for (int c = 0; c < 4; ++c) {
			out[c] = c < channels ? static_cast<uint8_t>(std::clamp<int64_t>(values[c], 0, 255)) : (c == 3 ? 255 : 0);
		}
	}

	// One texel as stored, the format's channels first (a backend may store one more after them, an RGB one as RGBA): read
	// as integerToRgba8 says.
	inline void integerTexelToRgba8(const IntegerFormat& format, const uint8_t* texel, uint8_t out[4]) {
		int64_t values[4]{};
		if (format.channelBytes == 0) {
			uint32_t bits = 0;
			std::memcpy(&bits, texel, 4);
			values[0] = bits & 0x3FFu;
			values[1] = (bits >> 10) & 0x3FFu;
			values[2] = (bits >> 20) & 0x3FFu;
			values[3] = (bits >> 30) & 0x3u;
		}
		else {
			for (int c = 0; c < format.channels; ++c) {
				const uint8_t* bytes = texel + static_cast<size_t>(c) * static_cast<size_t>(format.channelBytes);
				if (format.channelBytes == 1) {
					values[c] = format.isSigned ? static_cast<int64_t>(static_cast<int8_t>(bytes[0])) : bytes[0];
				}
				else if (format.channelBytes == 2) {
					uint16_t v = 0;
					std::memcpy(&v, bytes, 2);
					values[c] = format.isSigned ? static_cast<int64_t>(static_cast<int16_t>(v)) : v;
				}
				else {
					uint32_t v = 0;
					std::memcpy(&v, bytes, 4);
					values[c] = format.isSigned ? static_cast<int64_t>(static_cast<int32_t>(v)) : v;
				}
			}
		}
		integerToRgba8(values, format.channels, out);
	}

	// A float of the packed formats: 5 exponent bits under `mantissaBits` of mantissa, no sign (R11F_G11F_B10F).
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

	// One texel as the texture holds it -- its channels at bytesPerPixel's layout, first; a backend that keeps three
	// channels as four has the same first three -- as RGBA8, the one rule of readbackTexture on every backend:
	// normalised channels as read (sRGB ones too, not made linear; signed ones held to 0..1), float ones through
	// floatToUnorm8, integer ones integerTexelToRgba8, depth depthToRgba8; the channels a format has not G = B = 0,
	// A = 255. OpenGL's old formats are kept as RGBA8 where a backend lacks them and read as it. false: a block
	// compressed format, read in no texels.
	inline bool texelToRgba8(const TextureFormat format, const uint8_t* texel, uint8_t out[4]) {
		const IntegerFormat integer = integerFormat(format);
		if (integer.channels > 0) {
			integerTexelToRgba8(integer, texel, out);
			return true;
		}
		float v[4] = { 0.f, 0.f, 0.f, 1.f };
		const auto unorm = [&](const int channels, const int bytes) {
			for (int c = 0; c < channels; ++c) {
				if (bytes == 1) {
					v[c] = texel[c] / 255.f;
				}
				else {
					uint16_t value = 0;
					std::memcpy(&value, texel + c * 2, 2);
					v[c] = value / 65535.f;
				}
			}
		};
		const auto snorm = [&](const int channels, const int bytes) {
			for (int c = 0; c < channels; ++c) {
				if (bytes == 1) {
					v[c] = (std::max)(static_cast<int8_t>(texel[c]) / 127.f, -1.f);
				}
				else {
					int16_t value = 0;
					std::memcpy(&value, texel + c * 2, 2);
					v[c] = (std::max)(value / 32767.f, -1.f);
				}
			}
		};
		const auto floats = [&](const int channels, const int bytes) {
			for (int c = 0; c < channels; ++c) {
				if (bytes == 2) {
					uint16_t half = 0;
					std::memcpy(&half, texel + c * 2, 2);
					v[c] = halfToFloat(half);
				}
				else {
					std::memcpy(&v[c], texel + c * 4, 4);
				}
			}
		};
		const auto word = [&] {
			uint32_t bits = 0;
			std::memcpy(&bits, texel, 4);
			return bits;
		};
		switch (format) {
		case TextureFormat::R8: unorm(1, 1); break;
		case TextureFormat::RG8: unorm(2, 1); break;
		case TextureFormat::RGB8:
		case TextureFormat::SRGB8: unorm(3, 1); break;
		case TextureFormat::RGBA8:
		case TextureFormat::SRGB8_ALPHA8:
		case TextureFormat::R3_G3_B2:
		case TextureFormat::RGB4:
		case TextureFormat::RGB5:
		case TextureFormat::RGB10:
		case TextureFormat::RGB12:
		case TextureFormat::RGBA2:
		case TextureFormat::RGBA4:
		case TextureFormat::RGB5_A1:
		case TextureFormat::RGBA12: std::memcpy(out, texel, 4); return true;
		case TextureFormat::R16: unorm(1, 2); break;
		case TextureFormat::RG16: unorm(2, 2); break;
		case TextureFormat::RGBA16: unorm(4, 2); break;
		case TextureFormat::R8_SNORM: snorm(1, 1); break;
		case TextureFormat::RG8_SNORM: snorm(2, 1); break;
		case TextureFormat::RGB8_SNORM: snorm(3, 1); break;
		case TextureFormat::RGBA8_SNORM: snorm(4, 1); break;
		case TextureFormat::R16_SNORM: snorm(1, 2); break;
		case TextureFormat::RG16_SNORM: snorm(2, 2); break;
		case TextureFormat::RGB16_SNORM: snorm(3, 2); break;
		case TextureFormat::RGB10_A2: {
			const uint32_t bits = word();
			v[0] = (bits & 0x3FFu) / 1023.f;
			v[1] = ((bits >> 10) & 0x3FFu) / 1023.f;
			v[2] = ((bits >> 20) & 0x3FFu) / 1023.f;
			v[3] = ((bits >> 30) & 0x3u) / 3.f;
			break;
		}
		case TextureFormat::R16F: floats(1, 2); break;
		case TextureFormat::RG16F: floats(2, 2); break;
		case TextureFormat::RGB16F: floats(3, 2); break;
		case TextureFormat::RGBA16F: floats(4, 2); break;
		case TextureFormat::R32F: floats(1, 4); break;
		case TextureFormat::RG32F: floats(2, 4); break;
		case TextureFormat::RGB32F: floats(3, 4); break;
		case TextureFormat::RGBA32F: floats(4, 4); break;
		case TextureFormat::R11F_G11F_B10F: {
			const uint32_t bits = word();
			v[0] = unpackFloat11(bits & 0x7FFu, 6);
			v[1] = unpackFloat11((bits >> 11) & 0x7FFu, 6);
			v[2] = unpackFloat11((bits >> 22) & 0x3FFu, 5);
			break;
		}
		case TextureFormat::RGB9_E5: {
			const uint32_t bits = word();
			const float scale = std::ldexp(1.f, static_cast<int>(bits >> 27) - 15 - 9);
			v[0] = static_cast<float>(bits & 0x1FFu) * scale;
			v[1] = static_cast<float>((bits >> 9) & 0x1FFu) * scale;
			v[2] = static_cast<float>((bits >> 18) & 0x1FFu) * scale;
			break;
		}
		case TextureFormat::DEPTH_COMPONENT16: {
			uint16_t value = 0;
			std::memcpy(&value, texel, 2);
			depthToRgba8(value / 65535.f, out);
			return true;
		}
		case TextureFormat::DEPTH24_STENCIL8:
			depthToRgba8((word() & 0xFFFFFFu) / 16777215.f, out);
			return true;
		case TextureFormat::DEPTH_COMPONENT24:
		case TextureFormat::DEPTH_COMPONENT32:
		case TextureFormat::DEPTH_COMPONENT32F:
		case TextureFormat::DEPTH32F_STENCIL8: {
			float depth = 0.f;
			std::memcpy(&depth, texel, 4);
			depthToRgba8(depth, out);
			return true;
		}
		case TextureFormat::BC4_UNORM:
		case TextureFormat::BC7_UNORM:
		case TextureFormat::BC7_SRGB: return false;
		default: return false;
		}
		for (int c = 0; c < 4; ++c) {
			out[c] = floatToUnorm8(v[c]);
		}
		return true;
	}

	// `count` texels `texelBytes` apart, each by texelToRgba8, one after another into `out`; those kept as RGBA8 as they are,
	// at once: a whole frame of them is read back while the game goes on.
	inline void texelsToRgba8(const TextureFormat format, const uint8_t* texels, const size_t texelBytes, const size_t count, uint8_t* out) {
		if (texelBytes == 4 && (format == TextureFormat::RGBA8 || format == TextureFormat::SRGB8_ALPHA8)) {
			std::memcpy(out, texels, count * 4);
			return;
		}
		for (size_t i = 0; i < count; ++i) {
			texelToRgba8(format, texels + i * texelBytes, out + i * 4);
		}
	}
}

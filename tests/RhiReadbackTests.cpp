#include "RhiTestFixture.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <thread>

// readbackTexture's one rule on every backend (texelToRgba8, RhiReadback.h): each format's texels raw from the texture,
// turned into RGBA8 on the CPU the same way -- normalised as kept (sRGB not made linear, signed held to 0..1), floats
// through floatToUnorm8, integers each channel held to 0..255, missing channels G = B = 0, A = 255 -- and rows in the
// order asked (ReadbackRows). Before it each backend had its own: Vulkan blitted through an RGBA8 image (sRGB made
// linear, integer formats refused), Direct3D kept an integer's low byte, OpenGL read through a framebuffer that takes
// no signed or shared-exponent format.
namespace SFE::Render::Tests {
	namespace {
		constexpr uint32_t kSide = 2;
		constexpr uint32_t kTexels = kSide * kSide;

		struct ReadbackCase {
			TextureFormat format;
			const char* name;
			std::vector<uint8_t> texels; // four, as given (bytesPerPixel's layout), the first row first
			Rgba expected[kTexels];
		};

		template <typename T>
		void put(std::vector<uint8_t>& out, const T value) {
			const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
			out.insert(out.end(), bytes, bytes + sizeof(T));
		}
		template <typename T>
		std::vector<uint8_t> words(std::initializer_list<T> values) {
			std::vector<uint8_t> out;
			for (const T value : values) {
				put(out, value);
			}
			return out;
		}
		uint32_t packRgb10A2(const uint32_t r, const uint32_t g, const uint32_t b, const uint32_t a) {
			return r | (g << 10) | (b << 20) | (a << 30);
		}
		// 1.0, 0.5 and 0.25 in the packed float formats: each a power of two, exact in both.
		constexpr uint32_t kR11G11B10 = (15u << 6) | ((14u << 6) << 11) | ((13u << 5) << 22);
		constexpr uint32_t kRgb9E5 = 256u | (128u << 9) | (64u << 18) | (16u << 27); // mantissas over 2^(16-15-9)

		std::vector<ReadbackCase> cases() {
			std::vector<ReadbackCase> out;
			out.push_back({ TextureFormat::R8UI, "R8UI", { 0, 7, 200, 255 },
				{ { 0, 0, 0, 255 }, { 7, 0, 0, 255 }, { 200, 0, 0, 255 }, { 255, 0, 0, 255 } } });
			out.push_back({ TextureFormat::RGBA8UI, "RGBA8UI", { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 250, 251, 252, 253 },
				{ { 1, 2, 3, 4 }, { 5, 6, 7, 8 }, { 9, 10, 11, 12 }, { 250, 251, 252, 253 } } });
			out.push_back({ TextureFormat::R16UI, "R16UI", words<uint16_t>({ 0, 255, 256, 65535 }),
				{ { 0, 0, 0, 255 }, { 255, 0, 0, 255 }, { 255, 0, 0, 255 }, { 255, 0, 0, 255 } } });
			out.push_back({ TextureFormat::R32UI, "R32UI", words<uint32_t>({ 0, 300, 70000, 254 }),
				{ { 0, 0, 0, 255 }, { 255, 0, 0, 255 }, { 255, 0, 0, 255 }, { 254, 0, 0, 255 } } });
			out.push_back({ TextureFormat::R32I, "R32I", words<int32_t>({ -5, 12, 256, INT_MIN }),
				{ { 0, 0, 0, 255 }, { 12, 0, 0, 255 }, { 255, 0, 0, 255 }, { 0, 0, 0, 255 } } });
			out.push_back({ TextureFormat::RG16I, "RG16I", words<int16_t>({ -1, 1, 100, -100, 32767, 0, 0, 255 }),
				{ { 0, 1, 0, 255 }, { 100, 0, 0, 255 }, { 255, 0, 0, 255 }, { 0, 255, 0, 255 } } });
			out.push_back({ TextureFormat::RGBA16UI, "RGBA16UI", words<uint16_t>({ 1, 2, 3, 400, 0, 0, 0, 0, 255, 256, 9, 1, 65535, 7, 8, 9 }),
				{ { 1, 2, 3, 255 }, { 0, 0, 0, 0 }, { 255, 255, 9, 1 }, { 255, 7, 8, 9 } } });
			out.push_back({ TextureFormat::RGB10_A2UI, "RGB10_A2UI",
				words<uint32_t>({ packRgb10A2(5, 300, 1023, 2), 0u, packRgb10A2(255, 256, 1, 3), packRgb10A2(128, 64, 32, 1) }),
				{ { 5, 255, 255, 2 }, { 0, 0, 0, 0 }, { 255, 255, 1, 3 }, { 128, 64, 32, 1 } } });
			// 64 / 127 is 0.504 of the way: 129; -127 and -128 are -1, held to 0.
			out.push_back({ TextureFormat::RGBA8_SNORM, "RGBA8_SNORM", words<int8_t>({ 127, -127, 0, 64, -128, -1, 1, 127, 0, 0, 0, 0, 127, 127, 127, 127 }),
				{ { 255, 0, 0, 129 }, { 0, 0, 2, 255 }, { 0, 0, 0, 0 }, { 255, 255, 255, 255 } } });
			// A multiple of 257 is its byte exactly.
			out.push_back({ TextureFormat::R16, "R16", words<uint16_t>({ 0, 257 * 100, 257 * 200, 65535 }),
				{ { 0, 0, 0, 255 }, { 100, 0, 0, 255 }, { 200, 0, 0, 255 }, { 255, 0, 0, 255 } } });
			out.push_back({ TextureFormat::RGBA16, "RGBA16",
				words<uint16_t>({ 257 * 10, 257 * 20, 257 * 30, 257 * 40, 0, 65535, 0, 65535, 257 * 1, 257 * 2, 257 * 3, 257 * 4, 65535, 65535, 65535, 0 }),
				{ { 10, 20, 30, 40 }, { 0, 255, 0, 255 }, { 1, 2, 3, 4 }, { 255, 255, 255, 0 } } });
			// 341 / 1023 and 1 / 3 are 85 of 255 exactly.
			out.push_back({ TextureFormat::RGB10_A2, "RGB10_A2",
				words<uint32_t>({ packRgb10A2(1023, 0, 341, 1), packRgb10A2(0, 1023, 0, 3), packRgb10A2(341, 341, 341, 0), 0u }),
				{ { 255, 0, 85, 85 }, { 0, 255, 0, 255 }, { 85, 85, 85, 0 }, { 0, 0, 0, 0 } } });
			out.push_back({ TextureFormat::R11F_G11F_B10F, "R11F_G11F_B10F", words<uint32_t>({ kR11G11B10, 0u, kR11G11B10, 0u }),
				{ { 255, 128, 64, 255 }, { 0, 0, 0, 255 }, { 255, 128, 64, 255 }, { 0, 0, 0, 255 } } });
			out.push_back({ TextureFormat::RGB9_E5, "RGB9_E5", words<uint32_t>({ kRgb9E5, 0u, kRgb9E5, 0u }),
				{ { 255, 128, 64, 255 }, { 0, 0, 0, 255 }, { 255, 128, 64, 255 }, { 0, 0, 0, 255 } } });
			// Kept as given, not made linear.
			out.push_back({ TextureFormat::SRGB8_ALPHA8, "SRGB8_ALPHA8", { 10, 128, 250, 77, 0, 1, 2, 3, 255, 254, 253, 252, 64, 64, 64, 64 },
				{ { 10, 128, 250, 77 }, { 0, 1, 2, 3 }, { 255, 254, 253, 252 }, { 64, 64, 64, 64 } } });
			out.push_back({ TextureFormat::R32F, "R32F", words<float>({ 0.5f, -1.f, 2.f, 0.25f }),
				{ { 128, 0, 0, 255 }, { 0, 0, 0, 255 }, { 255, 0, 0, 255 }, { 64, 0, 0, 255 } } });
			return out;
		}

		TextureDesc sampledDesc(const TextureFormat format, const uint32_t width, const uint32_t height) {
			TextureDesc desc;
			desc.width = width;
			desc.height = height;
			desc.depth = 1;
			desc.arrayLayers = 1;
			desc.dimension = TextureDimension::Tex2D;
			desc.format = format;
			desc.usage = TextureUsage::Sampled | TextureUsage::TransferSrc | TextureUsage::TransferDst;
			return desc;
		}

		Rgba texel(const std::vector<uint8_t>& pixels, const size_t index) {
			return { pixels[index * 4u], pixels[index * 4u + 1u], pixels[index * 4u + 2u], pixels[index * 4u + 3u] };
		}
	}

	// Every kind of format -- integer (signed, packed), signed normalised, 16-bit normalised, packed normalised, packed
	// float, sRGB, float -- made with four texels and read back as the texture holds them: each texel the same bytes on
	// every backend.
	TEST_P(RhiBackendTest, EveryKindOfFormatReadsBackByTheOneRule) {
		for (const auto& c : cases()) {
			SCOPED_TRACE(c.name);
			ASSERT_EQ(c.texels.size(), static_cast<size_t>(kTexels) * bytesPerPixel(c.format)) << "the case's own data";
			const auto tex = rhi().createTexture(sampledDesc(c.format, kSide, kSide), c.texels.data());
			ASSERT_TRUE(tex) << "createTexture refused " << c.name;
			std::vector<uint8_t> pixels;
			int w = 0;
			int h = 0;
			ASSERT_TRUE(rhi().readbackTexture(tex, pixels, w, h, 0, ReadbackRows::Texture)) << "readbackTexture refused " << c.name;
			ASSERT_EQ(w, static_cast<int>(kSide));
			ASSERT_EQ(h, static_cast<int>(kSide));
			ASSERT_EQ(pixels.size(), static_cast<size_t>(kTexels) * 4u);
			for (size_t i = 0; i < kTexels; ++i) {
				const Rgba got = texel(pixels, i);
				const Rgba& want = c.expected[i];
				EXPECT_EQ(got, want) << c.name << " texel " << i << " read " << int(got.r) << "," << int(got.g) << "," << int(got.b)
					<< "," << int(got.a) << ", the rule gives " << int(want.r) << "," << int(want.g) << "," << int(want.b) << ","
					<< int(want.a);
			}
			rhi().destroyTexture(tex);
		}
	}

	// ReadbackRows: Texture hands the rows as they were given (the first row first), Image the same rows the other way
	// round, the top of a picture first.
	TEST_P(RhiBackendTest, ReadbackRowsTextureIsTheUploadOrderAndImageItsReverse) {
		constexpr uint32_t kWidth = 2;
		constexpr uint32_t kHeight = 3;
		std::vector<uint8_t> given;
		for (uint32_t row = 0; row < kHeight; ++row) {
			for (uint32_t x = 0; x < kWidth; ++x) {
				given.insert(given.end(), { static_cast<uint8_t>(10 + row), static_cast<uint8_t>(20 + x), 30, 255 });
			}
		}
		const auto tex = rhi().createTexture(sampledDesc(TextureFormat::RGBA8, kWidth, kHeight), given.data());
		ASSERT_TRUE(tex);
		std::vector<uint8_t> asTexture;
		std::vector<uint8_t> asImage;
		int w = 0;
		int h = 0;
		ASSERT_TRUE(rhi().readbackTexture(tex, asTexture, w, h, 0, ReadbackRows::Texture));
		ASSERT_TRUE(rhi().readbackTexture(tex, asImage, w, h, 0, ReadbackRows::Image));
		EXPECT_EQ(asTexture, given) << "Texture rows are not the upload's";
		const size_t rowBytes = static_cast<size_t>(kWidth) * 4u;
		for (uint32_t row = 0; row < kHeight; ++row) {
			EXPECT_TRUE(std::equal(asImage.begin() + row * rowBytes, asImage.begin() + (row + 1) * rowBytes,
				given.begin() + (kHeight - 1 - row) * rowBytes)) << "Image row " << row << " is not the upload's row " << kHeight - 1 - row;
		}
		rhi().destroyTexture(tex);
	}

	// A volume asked for a mip chain is made with one level on every backend (madeMipLevels), says so, and reads back
	// whole; before, OpenGL made the levels and left them empty, the texture then incomplete, and Vulkan kept the asked
	// count on the texture its barriers walked by.
	TEST_P(RhiBackendTest, AVolumeAskedForMipsIsMadeWithOneAndSaysSo) {
		constexpr uint32_t kSideOfVolume = 4;
		constexpr uint32_t kDepth = 2;
		std::vector<uint8_t> given;
		for (uint32_t z = 0; z < kDepth; ++z) {
			for (uint32_t i = 0; i < kSideOfVolume * kSideOfVolume; ++i) {
				given.insert(given.end(), { static_cast<uint8_t>(40 + z), static_cast<uint8_t>(i), 7, 255 });
			}
		}
		TextureDesc desc = sampledDesc(TextureFormat::RGBA8, kSideOfVolume, kSideOfVolume);
		desc.dimension = TextureDimension::Tex3D;
		desc.depth = kDepth;
		desc.mipLevels = 3;
		EXPECT_EQ(madeMipLevels(desc), 1u);
		{
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			capture.messages.clear();
		}
		const auto volume = rhi().createTexture(desc, given.data());
		ASSERT_TRUE(volume);
		{
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			const bool said = std::any_of(capture.messages.begin(), capture.messages.end(), [](const auto& m) {
				return m.second.find("Tex3D texture is made with one mip level") != std::string::npos;
			});
			EXPECT_TRUE(said) << "the volume's levels were cut without a word";
		}
		const size_t sliceBytes = static_cast<size_t>(kSideOfVolume) * kSideOfVolume * 4u;
		for (uint32_t z = 0; z < kDepth; ++z) {
			std::vector<uint8_t> pixels;
			int w = 0;
			int h = 0;
			ASSERT_TRUE(rhi().readbackTexture(volume, pixels, w, h, z, ReadbackRows::Texture)) << "depth " << z;
			EXPECT_TRUE(std::equal(pixels.begin(), pixels.end(), given.begin() + z * sliceBytes)) << "depth " << z << " not as given";
		}
		rhi().destroyTexture(volume);
	}

	// mapBuffer is the device's thread's on every backend (RenderHardwareInterface::mapBuffer): another thread is refused,
	// a buffer mapped for good too, and the device's thread maps it as ever.
	TEST_P(RhiBackendTest, MapBufferOffTheDeviceThreadIsRefused) {
		BufferDesc desc;
		desc.size = 64;
		desc.usage = BufferUsage::Storage;
		desc.cpuAccess = CpuAccess::Write;
		const auto buffer = rhi().createBuffer(desc);
		ASSERT_TRUE(buffer);
		void* offThread = reinterpret_cast<void*>(1);
		std::thread other([&] { offThread = rhi().mapBuffer(buffer, MapMode::Write); });
		other.join();
		EXPECT_EQ(offThread, nullptr) << "a buffer was mapped off the device's thread";
		{
			auto& capture = rhiLogCapture();
			std::lock_guard lock(capture.mutex);
			const bool said = std::any_of(capture.messages.begin(), capture.messages.end(), [](const auto& m) {
				return m.first == RhiLogLevel::Error && m.second.find("mapped off the device's thread") != std::string::npos;
			});
			EXPECT_TRUE(said) << "the refusal said nothing";
		}
		void* onThread = rhi().mapBuffer(buffer, MapMode::Write);
		EXPECT_NE(onThread, nullptr);
		if (onThread) {
			std::memset(onThread, 0x5A, desc.size);
			rhi().unmapBuffer(buffer);
		}
		rhi().destroyBuffer(buffer);
	}
}

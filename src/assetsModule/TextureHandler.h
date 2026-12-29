#pragma once

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Asset.h"
#include "containersModule/Singleton.h"
#include "rhi/RenderHardwareInterface.h"

namespace AssetsModule {
	// How a texture read from a file is kept on the device. Compressed takes a quarter of Raw's RGBA8 or less: BC4 of
	// the red when the image is grey and opaque, read as grey in r, g and b, and BC7 otherwise. Encoding is slow, so
	// the levels are kept in the cache, by the file's contents (BinaryCache). Compressed is every level on the device (a
	// pass's atlas, a picture drawn whole); Streamed is compressed as well, made with its tail alone and its finer
	// levels read from the cache as the screen asks for them (TextureStreaming: a model's material texture, whose need
	// the scene measures). A picture whose sides are not whole 4x4 blocks is drawn down to the nearest that are, a texel to
	// three narrower; one under 64 texels a side stays as Raw.
	enum class TextureStorage : uint8_t { Raw, Compressed, Streamed };

	class Texture : public Asset {
	public:
		Texture(const Texture& other) = delete;
		Texture(Texture&& other) noexcept = delete;
		Texture& operator=(const Texture& other) = delete;
		Texture& operator=(Texture&& other) noexcept = delete;

		Texture() = default;
		// Forgotten by TextureHandler, which makes it again with each device; what the device holds stays its owner's.
		~Texture() override;

		bool isValid() const;

		SFE::Render::TextureHandle texture;
		SFE::Render::SamplerHandle sampler;
		bool hasAlpha = false;
		bool hasCutoutAlpha = false;
		float fgMean = 0.f;
		// How it was read from its file, to read it again the same way (TextureHandler::reloadChanged).
		int width = 0;
		int height = 0;
		bool flip = false;
		TextureStorage storage = TextureStorage::Raw;
		// What the device holds it as.
		SFE::Render::TextureFormat format = SFE::Render::TextureFormat::RGBA8;
	};

	class TextureHandler : public SFE::Singleton<TextureHandler> {
		friend Singleton;
	public:
		Texture mDefaultTex;

		// Any thread; the texture is on the device when it returns. One that does not read is mDefaultTex, which is
		// not isValid().
		static Texture* loadTexture(const std::string& path, bool flip = false, TextureStorage storage = TextureStorage::Raw);
		// Image files read ahead, in parallel, for loadTexture (unflipped, Streamed) to upload without reading them
		// again. Whatever it did not take is let go with this.
		class Predecoded {
		public:
			Predecoded() = default;
			Predecoded(Predecoded&&) = default;
			Predecoded& operator=(Predecoded&&) = default; // over an empty one only
			Predecoded(const Predecoded&) = delete;
			Predecoded& operator=(const Predecoded&) = delete;
			~Predecoded();
		private:
			friend TextureHandler;
			std::vector<std::string> mPaths; // the ones read ahead here
		};
		[[nodiscard]] static Predecoded predecode(const std::vector<std::string>& paths);
		// A texture array, one layer per image in order, every image the same size and, compressed, the same format (a
		// grey layer among colour ones is not); unflipped, with mips. Kept under `name`.
		static Texture* loadTextureArray(const std::string& name, const std::vector<std::string>& paths);
		// Layers made ready for an array to hold in place of its own (changeTextureArray); let go of with this if none took them.
		class ArrayMade {
		public:
			ArrayMade() = default;
			ArrayMade(ArrayMade&& other) noexcept { *this = std::move(other); }
			ArrayMade& operator=(ArrayMade&& other) noexcept;
			ArrayMade(const ArrayMade&) = delete;
			ArrayMade& operator=(const ArrayMade&) = delete;
			~ArrayMade();
			explicit operator bool() const { return static_cast<bool>(mTexture); } // whether every image read
		private:
			friend TextureHandler;
			std::vector<std::string> mPaths;
			SFE::Render::TextureDesc mDesc;
			SFE::Render::TextureHandle mTexture;
		};
		// The images of `paths` on the device, as loadTextureArray makes them; none if one does not read. Any thread; `name`
		// is what is said of one that does not.
		[[nodiscard]] static ArrayMade makeTextureArray(const std::string& name, const std::vector<std::string>& paths);
		// `array`, made by loadTextureArray, holds `made` from the next list recorded on, its handle the same: whatever draws
		// with it finds the new layers there. What it held is let go of once no frame in flight reads it. Any thread, one at a
		// time an array.
		static void changeTextureArray(Texture& array, ArrayMade made);
		// A texture made otherwise than by this (texels made in memory, its own handles set by its maker) made with each
		// device the same way: `make` sets its texture and sampler on the device there is, now and as a device is made
		// again (Render::DeviceLife); what it had is let go of with the device. `make` keeps what it reads, the texture
		// lives as long as the process. Any thread; `make` runs on this one now, on the main thread later.
		static void madeBy(Texture& texture, std::function<void(Texture&)> make);
		// An image file's pixels on the CPU: RGBA8, rows from the top, unflipped; empty when it does not read. Any thread.
		static std::vector<unsigned char> readPixels(const std::string& path, int& width, int& height);
		// A square picture's levels made in memory as BC7 blocks: from the cache, by `key`, else of the RGBA8 levels `make`
		// gives -- `side` texels a side, each half the one before down to one --, encoded and kept there. Any thread.
		static std::vector<std::vector<unsigned char>> compressedLevels(uint64_t key, uint32_t side,
			const std::function<std::vector<std::vector<unsigned char>>()>& make);
		// Every texture read from a file that has been written since, read again into the same texture: whatever draws
		// with it shows the new picture. One whose size or format changed is left as it was, and named in `unchanged`.
		// From the device thread, between frames. How many were read again.
		static size_t reloadChanged(std::string& unchanged);
		// Levels 1..n of an RGBA8 image, each a 2x2 box average of the one above it. Built here rather than by
		// the driver: OpenGL and Vulkan produce different chains, and the difference shows up at the horizon,
		// where a pixel on the alpha test threshold then flips from one backend to the other.
		static std::vector<std::vector<unsigned char>> buildMipChain(const unsigned char* rgba, int width, int height);
	};
}
